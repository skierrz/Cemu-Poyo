#include "wiiunet/relay_client.h"

#include "wiiunet/udp_socket.h"
#include "wiiunet/wire_io_ext.h"
#include "wiiunet/crc32.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <poll.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <thread>

namespace wiiunet {
namespace {

using udp::Clock;
using udp::SockLen;
using udp::UdpSock;
using udp::ipv4_be_to_string;
using udp::is_wildcard_bind_host;
using udp::is_wildcard_bind_host6;
using udp::kBadSock;
using udp::kSendNoSigPipeFlags;
using udp::steady_now_us;

inline void ensure_wsa_init() { udp::ensure_wsa(); }
inline void close_udp_sock(UdpSock s) { udp::close_sock(s); }
inline bool make_nonblocking(UdpSock s) { return udp::set_nonblocking(s); }
inline bool resolve_ipv4(const std::string& host, uint16_t port, sockaddr_in& out, std::string& err,
                         uint32_t timeout_ms = 500u) {
    return udp::resolve_ipv4_bounded(host, port, out, err, timeout_ms);
}
inline bool resolve_ipv6(const std::string& host, uint16_t port, sockaddr_in6& out, std::string& err,
                         uint32_t timeout_ms = 500u) {
    return udp::resolve_ipv6_bounded(host, port, out, err, timeout_ms);
}

inline bool midmatch_upgrade_env_disabled() {
    const char* v = std::getenv("SM4SHNET_P2P_MIDMATCH_UPGRADE");
    return v != nullptr && std::strcmp(v, "0") == 0;
}

inline uint32_t relay_frame_crc32(const uint8_t* hdr8, const uint8_t* body, size_t body_len) {
    const uint32_t c0 = wiiunet::crc32(hdr8, 8u, 0u);
    return wiiunet::crc32(body, body_len, c0);
}

#ifdef _WIN32
using PollFd = WSAPOLLFD;
constexpr short kPollReadEvent = POLLRDNORM;
inline int poll_wait_readable(PollFd* fds, size_t nfds, int timeout_ms) {
    return WSAPoll(fds, static_cast<ULONG>(nfds), timeout_ms);
}
#else
using PollFd = pollfd;
constexpr short kPollReadEvent = POLLIN;
inline int poll_wait_readable(PollFd* fds, size_t nfds, int timeout_ms) {
    return ::poll(fds, static_cast<nfds_t>(nfds), timeout_ms);
}
#endif

// Lightweight dynamic cross-OS QoS (Windows qWave Voice DSCP + MediaStreamingMode,
// plus cross-OS IP_TOS / IPV6_TCLASS unmark on Win/Linux/macOS).
// Never links qwave.lib, tracks every direct IPv4/IPv6 peer + active/backup relay
// destination (matching BrawlOnline MatchQoS::Marking::Track), strictly skips loopback,
// and auto-downgrades to BestEffort on BOTH 3s initial silence AND >=500ms mid-match wait (#770).
struct MatchQoS {
    udp::QosSilenceUnmarkTracker tracker{};
    UdpSock marked_sock = kBadSock;
    UdpSock marked_sock6 = kBadSock;
    bool downgraded = false;
    bool bulk = false;

    static constexpr size_t kMaxTrackedFlows = 64u;
    struct TrackedFlow {
        UdpSock sock = kBadSock;
        bool is_ipv6 = false;
        std::array<uint8_t, 16> ip{};
        uint16_t port = 0u;
#ifdef _WIN32
        ULONG flow_id = 0u;
#endif
    };
    std::vector<TrackedFlow> flows;

#ifdef _WIN32
    struct QosVersion {
        USHORT major;
        USHORT minor;
    };
    using QosCreateHandleFn = BOOL(WINAPI*)(const QosVersion*, PHANDLE);
    using QosCloseHandleFn = BOOL(WINAPI*)(HANDLE);
    using QosAddSocketToFlowFn = BOOL(WINAPI*)(HANDLE, SOCKET, PSOCKADDR, UINT32, DWORD, ULONG*);
    using QosRemoveSocketFromFlowFn = BOOL(WINAPI*)(HANDLE, SOCKET, ULONG, DWORD);
    using QosSetFlowFn = BOOL(WINAPI*)(HANDLE, ULONG, UINT32, ULONG, PVOID, DWORD, LPOVERLAPPED);
    using SetMediaStreamingFn = HRESULT(WINAPI*)(BOOL);

    static constexpr UINT32 kQosTrafficTypeBestEffort = 0u;
    // Verified against Windows SDK <Qos2.h>:
    //   0=BestEffort, 1=Background, 2=ExcellentEffort, 3=AudioVideo, 4=Voice, 5=Control.
    // BrawlOnline MatchQoS uses QOSTrafficTypeVoice (4) for DSCP 56 / WMM AC_VO priority.
    static constexpr UINT32 kQosTrafficTypeVoice = 4u;
    static constexpr UINT32 kQosSetTrafficType = 0u;
    static constexpr DWORD kQosNonAdaptiveFlow = 0x00000002u;

    HMODULE qwave_mod = nullptr;
    HMODULE networking_mod = nullptr;
    QosCloseHandleFn fn_close = nullptr;
    QosAddSocketToFlowFn fn_add = nullptr;
    QosRemoveSocketFromFlowFn fn_remove = nullptr;
    QosSetFlowFn fn_set_flow = nullptr;
    SetMediaStreamingFn fn_media_mode = nullptr;

    HANDLE qos_handle = nullptr;
    bool media_mode_enabled = false;
#endif

    static bool env_qos_enabled() noexcept {
        auto is_zero = [](const char* v) noexcept { return v && v[0] == '0' && v[1] == '\0'; };
        if (is_zero(std::getenv("FORGLORY_MATCH_QOS")) || is_zero(std::getenv("SM4SHNET_MATCH_QOS"))) {
            return false;
        }
        return true;
    }

    static bool is_non_unicast_or_loopback_v4(uint32_t ip_be) noexcept {
        const uint32_t host = ntohl(ip_be);
        const uint32_t first_octet = (host >> 24) & 0xFFu;
        return ip_be == 0u || first_octet == 0u || first_octet == 127u || first_octet >= 224u;
    }

    static bool is_non_unicast_or_loopback_v6(const sockaddr_in6& dst) noexcept {
        const auto* b = reinterpret_cast<const uint8_t*>(&dst.sin6_addr);
        bool all_zero = true;
        bool is_lo = true;
        for (size_t i = 0u; i < 16u; ++i) {
            if (b[i] != 0u) all_zero = false;
            if (i < 15u ? (b[i] != 0u) : (b[i] != 1u)) is_lo = false;
        }
        if (all_zero || is_lo) return true;
        if (b[0] == 0xFFu) return true; // IPv6 multicast ff00::/8
        // Link-local fe80::/10 without an explicit scope ID fails QOSAddSocketToFlow.
        if (b[0] == 0xFEu && (b[1] & 0xC0u) == 0x80u && dst.sin6_scope_id == 0u) return true;
        return false;
    }

    void enable_for_wan(UdpSock sock4, UdpSock sock6, uint64_t now_us) {
        cleanup();
        if (!env_qos_enabled()) return;
        if (sock4 == kBadSock && sock6 == kBadSock) return;
        marked_sock = sock4;
        marked_sock6 = sock6;
        downgraded = false;
        bulk = false;
        tracker.arm(now_us);

#ifdef _WIN32
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
        // SetSocketMediaStreamingMode lives in Windows.Networking.dll (Windows 8+), with ws2_32 fallback.
        networking_mod = LoadLibraryExW(L"Windows.Networking.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (networking_mod) {
            fn_media_mode = reinterpret_cast<SetMediaStreamingFn>(
                reinterpret_cast<void*>(GetProcAddress(networking_mod, "SetSocketMediaStreamingMode")));
        }
        if (!fn_media_mode) {
            if (HMODULE ws2 = GetModuleHandleA("ws2_32.dll")) {
                fn_media_mode = reinterpret_cast<SetMediaStreamingFn>(
                    reinterpret_cast<void*>(GetProcAddress(ws2, "SetSocketMediaStreamingMode")));
            }
        }
        if (fn_media_mode && fn_media_mode(TRUE) == S_OK) {
            media_mode_enabled = true;
        }

        qwave_mod = LoadLibraryExA("qwave.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (qwave_mod) {
            auto fn_create = reinterpret_cast<QosCreateHandleFn>(
                reinterpret_cast<void*>(GetProcAddress(qwave_mod, "QOSCreateHandle")));
            fn_close = reinterpret_cast<QosCloseHandleFn>(
                reinterpret_cast<void*>(GetProcAddress(qwave_mod, "QOSCloseHandle")));
            fn_add = reinterpret_cast<QosAddSocketToFlowFn>(
                reinterpret_cast<void*>(GetProcAddress(qwave_mod, "QOSAddSocketToFlow")));
            fn_remove = reinterpret_cast<QosRemoveSocketFromFlowFn>(
                reinterpret_cast<void*>(GetProcAddress(qwave_mod, "QOSRemoveSocketFromFlow")));
            fn_set_flow = reinterpret_cast<QosSetFlowFn>(
                reinterpret_cast<void*>(GetProcAddress(qwave_mod, "QOSSetFlow")));
            if (!fn_create || !fn_close || !fn_add || !fn_remove) {
                FreeLibrary(qwave_mod);
                qwave_mod = nullptr;
                fn_close = nullptr;
                fn_add = nullptr;
                fn_remove = nullptr;
                fn_set_flow = nullptr;
            } else {
                const QosVersion ver{1u, 0u};
                if (!fn_create(&ver, &qos_handle) || !qos_handle) {
                    qos_handle = nullptr;
                    FreeLibrary(qwave_mod);
                    qwave_mod = nullptr;
                    fn_close = nullptr;
                    fn_add = nullptr;
                    fn_remove = nullptr;
                    fn_set_flow = nullptr;
                }
            }
        }
#endif
    }

    void track_dest_v4(const sockaddr_in& dst) {
        if (marked_sock == kBadSock || dst.sin_family != AF_INET) return;
        const uint16_t port = ntohs(dst.sin_port);
        if (port == 0u || is_non_unicast_or_loopback_v4(dst.sin_addr.s_addr)) return;
        std::array<uint8_t, 16> key{};
        std::memcpy(key.data(), &dst.sin_addr.s_addr, 4u);
        for (const auto& f : flows) {
            if (!f.is_ipv6 && f.port == port && std::memcmp(f.ip.data(), key.data(), 4u) == 0) {
                return;
            }
        }
        if (flows.size() >= kMaxTrackedFlows) return;
        TrackedFlow tf{};
        tf.sock = marked_sock;
        tf.is_ipv6 = false;
        tf.ip = key;
        tf.port = port;
#ifdef _WIN32
        if (!downgraded && qos_handle && fn_add && marked_sock != INVALID_SOCKET) {
            ULONG fid = 0;
            sockaddr_storage copy{};
            std::memcpy(&copy, &dst, sizeof(dst));
            const UINT32 traffic_type = bulk ? kQosTrafficTypeBestEffort : kQosTrafficTypeVoice;
            if (fn_add(qos_handle, marked_sock, reinterpret_cast<PSOCKADDR>(&copy),
                       traffic_type, kQosNonAdaptiveFlow, &fid)) {
                tf.flow_id = fid;
            }
        }
#endif
        flows.push_back(tf);
    }

    void track_dest_v6(const sockaddr_in6& dst) {
        if (marked_sock6 == kBadSock || dst.sin6_family != AF_INET6) return;
        const uint16_t port = ntohs(dst.sin6_port);
        if (port == 0u || is_non_unicast_or_loopback_v6(dst)) return;
        std::array<uint8_t, 16> key{};
        std::memcpy(key.data(), &dst.sin6_addr, 16u);
        for (const auto& f : flows) {
            if (f.is_ipv6 && f.port == port && std::memcmp(f.ip.data(), key.data(), 16u) == 0) {
                return;
            }
        }
        if (flows.size() >= kMaxTrackedFlows) return;
        TrackedFlow tf{};
        tf.sock = marked_sock6;
        tf.is_ipv6 = true;
        tf.ip = key;
        tf.port = port;
#ifdef _WIN32
        if (!downgraded && qos_handle && fn_add && marked_sock6 != INVALID_SOCKET) {
            ULONG fid = 0;
            sockaddr_storage copy{};
            std::memcpy(&copy, &dst, sizeof(dst));
            const UINT32 traffic_type = bulk ? kQosTrafficTypeBestEffort : kQosTrafficTypeVoice;
            if (fn_add(qos_handle, marked_sock6, reinterpret_cast<PSOCKADDR>(&copy),
                       traffic_type, kQosNonAdaptiveFlow, &fid)) {
                tf.flow_id = fid;
            }
        }
#endif
        flows.push_back(tf);
    }

    bool needs_tx_timestamp() const noexcept { return !bulk && !downgraded && tracker.needs_tx_timestamp(); }
    void note_tx(uint64_t now_us) noexcept {
        if (!bulk && !downgraded) {
            tracker.note_tx(now_us);
        }
    }
    void note_rx(uint64_t now_us) noexcept { tracker.note_rx(now_us); }
    bool is_active() const noexcept { return tracker.active && !downgraded && !bulk; }
    bool is_bulk() const noexcept { return bulk; }
    uint32_t tracked_dest_count() const noexcept { return static_cast<uint32_t>(flows.size()); }
    uint32_t qwave_flow_count() const noexcept {
#ifdef _WIN32
        uint32_t n = 0u;
        for (const auto& f : flows) {
            if (f.flow_id != 0u) ++n;
        }
        return n;
#else
        return 0u;
#endif
    }

    // BrawlOnline MatchQoS::Marking::SetBulk(bool) parity: temporarily drops Voice DSCP /
    // qWAVE / macOS SO_NET_SERVICE_TYPE to BestEffort for bulk data bursts, restoring Voice
    // when bulk ends unless the permanent silence/policing unmark latch already tripped.
    void set_bulk(bool bulk_mode, uint64_t now_us) {
        if (marked_sock == kBadSock && marked_sock6 == kBadSock) return;
        if (downgraded) {
            bulk = bulk_mode;
            return;
        }
        if (bulk == bulk_mode) return;
        bulk = bulk_mode;
#ifdef _WIN32
        if (qos_handle && fn_set_flow) {
            UINT32 traffic_type = bulk ? kQosTrafficTypeBestEffort : kQosTrafficTypeVoice;
            for (auto& f : flows) {
                if (f.flow_id == 0u) continue;
                (void)fn_set_flow(qos_handle, f.flow_id, kQosSetTrafficType,
                                  sizeof(traffic_type), &traffic_type, 0, nullptr);
            }
        }
#endif
        const uint8_t dscp = bulk ? 0u : 46u;
        if (marked_sock != kBadSock) {
            (void)udp::set_dscp_qos(marked_sock, false, dscp);
        }
        if (marked_sock6 != kBadSock) {
            (void)udp::set_dscp_qos(marked_sock6, true, dscp);
        }
        if (!bulk) {
            // Re-arm silence timer cleanly when returning to Voice mode so elapsed bulk time
            // never causes a false immediate 500ms unmark.
            tracker.wait_since_us = 0u;
            if (!tracker.seen_inbound_rx) {
                tracker.marked_us = now_us;
            }
        } else {
            tracker.wait_since_us = 0u;
        }
    }

    bool check_unmark(uint64_t now_us) {
        if (bulk || downgraded) return false;
        const auto trig = tracker.evaluate(now_us);
        if (trig != udp::QosSilenceUnmarkTracker::Trigger::kNone) {
            downgrade_flow();
            return true;
        }
        return false;
    }

    void downgrade_flow() {
        downgraded = true;
#ifdef _WIN32
        if (qos_handle) {
            UINT32 be = kQosTrafficTypeBestEffort;
            for (auto& f : flows) {
                if (f.flow_id == 0u) continue;
                bool updated = false;
                if (fn_set_flow) {
                    updated = fn_set_flow(qos_handle, f.flow_id, kQosSetTrafficType,
                                          sizeof(be), &be, 0, nullptr) != FALSE;
                }
                if (!updated && fn_remove && f.sock != INVALID_SOCKET) {
                    (void)fn_remove(qos_handle, f.sock, f.flow_id, 0);
                    f.flow_id = 0u;
                }
            }
        }
#endif
        if (marked_sock != kBadSock) {
            (void)udp::clear_dscp_qos(marked_sock, false);
        }
        if (marked_sock6 != kBadSock) {
            (void)udp::clear_dscp_qos(marked_sock6, true);
        }
        tracker.active = false;
    }

    void cleanup() {
        if (marked_sock != kBadSock) {
            (void)udp::clear_dscp_qos(marked_sock, false);
        }
        if (marked_sock6 != kBadSock) {
            (void)udp::clear_dscp_qos(marked_sock6, true);
        }
#ifdef _WIN32
        if (qos_handle && fn_remove) {
            for (auto& f : flows) {
                if (f.flow_id != 0u && f.sock != INVALID_SOCKET) {
                    (void)fn_remove(qos_handle, f.sock, f.flow_id, 0);
                    f.flow_id = 0u;
                }
            }
        }
        if (qos_handle && fn_close) {
            fn_close(qos_handle);
        }
        qos_handle = nullptr;
        if (qwave_mod) {
            FreeLibrary(qwave_mod);
            qwave_mod = nullptr;
        }
        fn_close = nullptr;
        fn_add = nullptr;
        fn_remove = nullptr;
        fn_set_flow = nullptr;
        if (media_mode_enabled && fn_media_mode) {
            fn_media_mode(FALSE);
        }
        media_mode_enabled = false;
        fn_media_mode = nullptr;
        if (networking_mod) {
            FreeLibrary(networking_mod);
            networking_mod = nullptr;
        }
#endif
        flows.clear();
        marked_sock = kBadSock;
        marked_sock6 = kBadSock;
        downgraded = false;
        bulk = false;
        tracker.reset();
    }

    ~MatchQoS() { cleanup(); }
};

struct RelayPacketView {
    RelayMsgType type = RelayMsgType::kProbePing;
    uint32_t probe_id = 0;
    uint64_t client_send_us = 0;
    uint8_t load_pct = 0;
    uint32_t match_id = 0;
    uint64_t token = 0;
    uint8_t slot = 0;
    uint8_t dst_slot = 0;
    uint8_t status = 0;
    uint16_t flags = 0;
    uint16_t attempt = 0;
    uint32_t observed_ipv4_be = 0;
    uint16_t observed_port = 0;
    uint64_t challenge = 0;
    const uint8_t* payload_ptr = nullptr;
    size_t payload_len = 0;
};

void finalize_relay_header(uint8_t* out_buf, RelayMsgType type, size_t body_len) {
    wire::write_u32_le(out_buf + 0, kRelayMagic);
    out_buf[4] = kRelayVersion;
    out_buf[5] = static_cast<uint8_t>(type);
    wire::write_u16_le(out_buf + 6, static_cast<uint16_t>(body_len));
    const uint32_t crc = relay_frame_crc32(out_buf, out_buf + kRelayHeaderBytes, body_len);
    wire::write_u32_le(out_buf + 8, crc);
}

bool encode_relay_data_stack(RelayMsgType type, uint32_t match_id, uint64_t token, uint8_t slot, uint8_t dst_slot,
                             const uint8_t* payload, size_t payload_len, uint8_t* out_buf, size_t& out_len) {
    out_len = 0u;
    if (!out_buf) return false;
    if (payload_len > kRelayMaxPayloadBytes) return false;
    if (payload_len > 0u && payload == nullptr) return false;
    const size_t body_len = 16u + payload_len;
    if (kRelayHeaderBytes + body_len > kRelayMaxDatagramBytes) return false;

    wire::WireWriter w(out_buf + kRelayHeaderBytes, kRelayMaxDatagramBytes - kRelayHeaderBytes);
    if (!w.write_u32_le(match_id) || !w.write_u64_le(token) || !w.write_u8(slot) || !w.write_u8(dst_slot) ||
        !w.write_u16_le(0u) || !w.write_bytes(payload, payload_len)) {
        return false;
    }
    finalize_relay_header(out_buf, type, w.pos());
    out_len = kRelayHeaderBytes + w.pos();
    return true;
}

bool encode_relay_packet_stack(const RelayPacket& pkt, uint8_t* out_buf, size_t& out_len) {
    out_len = 0u;
    if (!out_buf || pkt.payload.size() > kRelayMaxPayloadBytes) return false;

    if (pkt.type == RelayMsgType::kRelayData || pkt.type == RelayMsgType::kDirectData) {
        return encode_relay_data_stack(pkt.type, pkt.match_id, pkt.token, pkt.slot, pkt.dst_slot,
                                       pkt.payload.data(), pkt.payload.size(), out_buf, out_len);
    }

    wire::WireWriter w(out_buf + kRelayHeaderBytes, kRelayMaxDatagramBytes - kRelayHeaderBytes);
    bool ok = false;
    switch (pkt.type) {
    case RelayMsgType::kProbePing:
        ok = w.write_u32_le(pkt.probe_id) && w.write_u64_le(pkt.client_send_us) &&
             w.write_zeros(kProbePingBodyBytes - 12u);
        break;
    case RelayMsgType::kProbePong:
        ok = w.write_u32_le(pkt.probe_id) && w.write_u64_le(pkt.client_send_us) &&
             w.write_fixed_str(pkt.region_id, kRegionNameMax) &&
             w.write_u8(pkt.load_pct) && w.write_zeros(3u);
        break;
    case RelayMsgType::kRelayRegister:
        ok = w.write_u32_le(pkt.match_id) && w.write_u64_le(pkt.token) &&
             w.write_u8(pkt.slot) && w.write_u8(pkt.num_players) &&
             w.write_u16_le(pkt.flags) && w.write_u32_le(pkt.relay_expiry_s);
        break;
    case RelayMsgType::kRelayRegisterAck:
        ok = w.write_u32_le(pkt.match_id) && w.write_u8(pkt.slot) && w.write_u8(pkt.status) &&
             w.write_u16_le(pkt.observed_port) && w.write_u32_le(pkt.observed_ipv4_be) &&
             (pkt.challenge == 0u || w.write_u64_le(pkt.challenge));
        break;
    case RelayMsgType::kPunch:
    case RelayMsgType::kPunchAck:
        ok = w.write_u32_le(pkt.match_id) && w.write_u64_le(pkt.token) &&
             w.write_u8(pkt.slot) && w.write_u8(pkt.dst_slot) && w.write_u16_le(pkt.attempt);
        break;
    case RelayMsgType::kKeepalive:
        ok = w.write_u32_le(pkt.match_id) && w.write_u64_le(pkt.token) &&
             w.write_u8(pkt.slot) && w.write_zeros(3u) &&
             (pkt.challenge == 0u || w.write_u64_le(pkt.challenge));
        break;
    case RelayMsgType::kPathProbe:
        ok = w.write_u32_le(pkt.match_id) && w.write_u64_le(pkt.token) &&
             w.write_u8(pkt.slot) && w.write_u8(pkt.dst_slot) && w.write_u16_le(pkt.flags);
        break;
    default:
        return false;
    }

    if (!ok || kRelayHeaderBytes + w.pos() > kRelayMaxDatagramBytes) return false;
    finalize_relay_header(out_buf, pkt.type, w.pos());
    out_len = kRelayHeaderBytes + w.pos();
    return true;
}

bool decode_relay_packet_view(const uint8_t* data, size_t len, RelayPacketView& out) {
    out = RelayPacketView{};
    if (!data || len < kRelayHeaderBytes || len > kRelayMaxDatagramBytes) return false;

    wire::WireReader hdr(data, len);
    uint32_t magic = 0u;
    uint8_t ver = 0u;
    uint8_t raw_type = 0u;
    uint16_t body_len = 0u;
    uint32_t expected_crc = 0u;
    if (!hdr.read_u32_le(magic) || !hdr.read_u8(ver) || !hdr.read_u8(raw_type) ||
        !hdr.read_u16_le(body_len) || !hdr.read_u32_le(expected_crc)) {
        return false;
    }
    if (magic != kRelayMagic || ver != kRelayVersion) return false;
    if (kRelayHeaderBytes + static_cast<size_t>(body_len) != len) return false;
    if (relay_frame_crc32(data, data + kRelayHeaderBytes, body_len) != expected_crc) return false;

    wire::WireReader b(nullptr, 0u);
    if (!hdr.sub_reader(body_len, b)) return false;

    out.type = static_cast<RelayMsgType>(raw_type);
    switch (out.type) {
    case RelayMsgType::kProbePong:
        if (body_len != 12u + kRegionNameMax + 4u) return false;
        return b.read_u32_le(out.probe_id) && b.read_u64_le(out.client_send_us) &&
               b.skip(kRegionNameMax) && b.read_u8(out.load_pct);
    case RelayMsgType::kRelayRegisterAck:
        if (body_len != 12u && body_len != 20u) return false;
        if (!b.read_u32_le(out.match_id) || !b.read_u8(out.slot) || !b.read_u8(out.status) ||
            !b.read_u16_le(out.observed_port) || !b.read_u32_le(out.observed_ipv4_be)) {
            return false;
        }
        return (body_len == 12u) || b.read_u64_le(out.challenge);
    case RelayMsgType::kRelayData:
    case RelayMsgType::kDirectData: {
        if (body_len < 16u || static_cast<size_t>(body_len - 16u) > kRelayMaxPayloadBytes) return false;
        uint16_t pad = 0u;
        if (!b.read_u32_le(out.match_id) || !b.read_u64_le(out.token) ||
            !b.read_u8(out.slot) || !b.read_u8(out.dst_slot) || !b.read_u16_le(pad)) {
            return false;
        }
        out.payload_len = b.remaining();
        return b.read_span(out.payload_len, out.payload_ptr);
    }
    case RelayMsgType::kPunch:
    case RelayMsgType::kPunchAck:
        if (body_len != 16u) return false;
        return b.read_u32_le(out.match_id) && b.read_u64_le(out.token) &&
               b.read_u8(out.slot) && b.read_u8(out.dst_slot) && b.read_u16_le(out.attempt);
    case RelayMsgType::kKeepalive:
        if (body_len != 16u && body_len != 24u) return false;
        if (!b.read_u32_le(out.match_id) || !b.read_u64_le(out.token) || !b.read_u8(out.slot) || !b.skip(3u)) {
            return false;
        }
        return (body_len == 16u) || b.read_u64_le(out.challenge);
    case RelayMsgType::kPathProbe:
        if (body_len != 16u) return false;
        return b.read_u32_le(out.match_id) && b.read_u64_le(out.token) &&
               b.read_u8(out.slot) && b.read_u8(out.dst_slot) && b.read_u16_le(out.flags);
    default:
        return false;
    }
}

bool create_bound_udp(const std::string& bind_host, uint16_t port, UdpSock& out_sock, uint16_t& out_port,
                      std::string& err, uint32_t* out_ipv4_be = nullptr, bool apply_dscp = false) {
    UdpSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) {
        err = "failed to create UDP socket";
        return false;
    }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    udp::tune_realtime_udp_socket(s, false, 1024 * 1024, apply_dscp);
    if (!make_nonblocking(s)) {
        close_udp_sock(s);
        err = "failed to set UDP socket non-blocking";
        return false;
    }

    sockaddr_in local{};
    if (!resolve_ipv4(bind_host, port, local, err)) {
        close_udp_sock(s);
        return false;
    }
    if (bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
        close_udp_sock(s);
        err = "failed to bind UDP socket on " + bind_host + ":" + std::to_string(port);
        return false;
    }
    sockaddr_in bound{};
    SockLen blen = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
        close_udp_sock(s);
        err = "getsockname failed on UDP socket";
        return false;
    }
    out_sock = s;
    out_port = ntohs(bound.sin_port);
    if (out_ipv4_be) *out_ipv4_be = bound.sin_addr.s_addr;
    return true;
}

bool is_loopback_sockaddr6(const sockaddr_in6& sa) {
    std::array<uint8_t, 16> bytes{};
    std::memcpy(bytes.data(), &sa.sin6_addr, 16u);
    return is_ipv6_loopback(bytes);
}

bool sockaddr_ipv6_equal(const sockaddr_in6& a, const sockaddr_in6& b) {
    return a.sin6_port == b.sin6_port &&
           std::memcmp(&a.sin6_addr, &b.sin6_addr, sizeof(a.sin6_addr)) == 0;
}

bool create_bound_udp6(const std::string& bind_host6, uint16_t port, UdpSock& out_sock, uint16_t& out_port,
                       std::string& err, bool apply_dscp = false) {
    UdpSock s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) {
        err = "failed to create IPv6 UDP socket";
        return false;
    }
    int one = 1;
    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    udp::tune_realtime_udp_socket(s, true, 1024 * 1024, apply_dscp);
    if (!make_nonblocking(s)) {
        close_udp_sock(s);
        err = "failed to set IPv6 UDP socket non-blocking";
        return false;
    }

    sockaddr_in6 local{};
    if (!resolve_ipv6(bind_host6, port, local, err)) {
        close_udp_sock(s);
        return false;
    }
    if (bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
        close_udp_sock(s);
        err = "failed to bind IPv6 UDP socket on " + bind_host6 + ":" + std::to_string(port);
        return false;
    }
    sockaddr_in6 bound{};
    SockLen blen = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
        close_udp_sock(s);
        err = "getsockname failed on IPv6 UDP socket";
        return false;
    }
    out_sock = s;
    out_port = ntohs(bound.sin6_port);
    return true;
}

constexpr uint32_t kS4ntMagicBe = 0x53344E54u; // "S4NT" big-endian on wire
constexpr uint32_t kS4rpMagicLe = 0x50523453u; // "S4RP" internal end-to-end relayed RTT probe
constexpr uint8_t kS4rpVersion = 1u;
constexpr uint8_t kS4rpKindPing = 1u;
constexpr uint8_t kS4rpKindPong = 2u;
constexpr uint8_t kS4rpKindKeyOffer = 3u;
constexpr uint8_t kS4rpKindKeyAck = 4u;
constexpr size_t kS4rpWireBytes = 16u;

bool is_s4nt_header(const uint8_t* data, size_t len) {
    return data != nullptr && len >= 16u &&
           wire::rd_u32_be(data) == kS4ntMagicBe && data[4] == 1u;
}

bool is_s4nt_unicast_packet(const uint8_t* data, size_t len) {
    if (!is_s4nt_header(data, len)) return false;
    const uint8_t ptype = data[5];
    // kInputAck(2), kPing(5), kPong(6), kHandshake(8), kHandshakeAck(9) are per-peer unicast.
    return ptype == 2u || ptype == 5u || ptype == 6u || ptype == 8u || ptype == 9u;
}

bool is_s4nt_handshake_packet(const uint8_t* data, size_t len) {
    if (!is_s4nt_header(data, len)) return false;
    return data[5] == 8u || data[5] == 9u;
}

bool s4nt_sender_slot_matches(const uint8_t* data, size_t len, uint8_t expected_slot) {
    if (!is_s4nt_header(data, len)) return true;
    return data[6] == expected_slot;
}

bool extract_s4nt_ping_pong_ts(const uint8_t* data, size_t len, uint8_t expected_type, uint64_t& out_ts) {
    out_ts = 0u;
    if (!is_s4nt_header(data, len) || len != 28u) return false;
    if (data[5] != expected_type) return false;
    out_ts = wire::rd_u64_be(data + 16u);
    return true;
}

void encode_s4rp_probe(uint8_t kind, uint64_t token_ts, std::array<uint8_t, kS4rpWireBytes>& out) {
    wire::write_u32_le(out.data() + 0u, kS4rpMagicLe);
    out[4] = kS4rpVersion;
    out[5] = kind;
    out[6] = 0u;
    out[7] = 0u;
    wire::write_u64_le(out.data() + 8u, token_ts);
}

bool decode_s4rp_probe(const uint8_t* data, size_t len, uint8_t& out_kind, uint64_t& out_token_ts) {
    if (!data || len != kS4rpWireBytes) return false;
    if (wire::rd_u32_le(data) != kS4rpMagicLe || data[4] != kS4rpVersion) return false;
    if (data[5] != kS4rpKindPing && data[5] != kS4rpKindPong &&
        data[5] != kS4rpKindKeyOffer && data[5] != kS4rpKindKeyAck) {
        return false;
    }
    out_kind = data[5];
    out_token_ts = wire::rd_u64_le(data + 8u);
    return true;
}

bool extract_s4nt_disconnect_slot(const uint8_t* data, size_t len, uint8_t src_slot, int& out_slot) {
    out_slot = -1;
    if (!is_s4nt_header(data, len) || len < 20u) return false;
    // Verify wire CRC32 and sender_slot binding so spoofed or corrupted relay packets
    // cannot force a peer disconnect (and never act on single-peer unverified kDisconnectClaim).
    if (data[6] != src_slot || src_slot >= kMaxPlayers) return false;
    const uint32_t expected_crc = wire::rd_u32_be(data + len - 4u);
    if (wiiunet::crc32(data, len - 4u) != expected_crc) return false;
    const uint8_t ptype = data[5];
    if (ptype == 7u) { // kDisconnect from the disconnecting peer itself
        out_slot = static_cast<int>(src_slot);
        return true;
    }
    return false;
}

} // namespace

uint32_t wire_crc32(const uint8_t* data, size_t len) {
    if (!data && len > 0u) return 0u;
    return wiiunet::crc32(data, len);
}

uint64_t compute_sm4r_relay_token(std::string_view secret,
                                  uint32_t match_id,
                                  uint8_t slot,
                                  uint8_t num_players,
                                  uint16_t flags,
                                  uint32_t expiry_s) {
    // RFC 2104 HMAC-SHA256 over:
    //   "sm4r-tok/v1|" || le32(match_id) || u8(slot) || u8(num_players) || le16(flags) || le32(expiry_s)
    constexpr size_t kBlockBytes = 64u;
    std::array<uint8_t, kBlockBytes> key_block{};
    if (secret.size() > kBlockBytes) {
        wiiunet::sha256(secret.data(), secret.size(), key_block.data());
    } else if (!secret.empty()) {
        std::memcpy(key_block.data(), secret.data(), secret.size());
    }

    std::array<uint8_t, kBlockBytes> ipad{};
    std::array<uint8_t, kBlockBytes> opad{};
    for (size_t i = 0u; i < kBlockBytes; ++i) {
        ipad[i] = static_cast<uint8_t>(key_block[i] ^ 0x36u);
        opad[i] = static_cast<uint8_t>(key_block[i] ^ 0x5Cu);
    }

    static constexpr char kDomain[] = "sm4r-tok/v1|";
    std::array<uint8_t, 12> payload{};
    wire::WireWriter pw(payload.data(), payload.size());
    pw.write_u32_le(match_id);
    pw.write_u8(slot);
    pw.write_u8(num_players);
    pw.write_u16_le(flags);
    pw.write_u32_le(expiry_s);

    uint8_t inner_hash[32]{};
    {
        wiiunet::Sha256 inner;
        inner.update(ipad.data(), ipad.size());
        inner.update(kDomain, sizeof(kDomain) - 1u);
        inner.update(payload.data(), payload.size());
        inner.finish(inner_hash);
    }

    uint8_t mac[32]{};
    {
        wiiunet::Sha256 outer;
        outer.update(opad.data(), opad.size());
        outer.update(inner_hash, sizeof(inner_hash));
        outer.finish(mac);
    }

    const uint64_t tok = wire::rd_u64_le(mac);
    return tok == 0u ? 1ull : tok;
}

bool verify_sm4r_relay_token(uint64_t presented_token,
                             uint32_t expiry_s,
                             uint32_t now_s,
                             uint32_t match_id,
                             uint8_t slot,
                             uint8_t num_players,
                             uint16_t flags,
                             std::string_view current_secret,
                             std::string_view prev_secret) {
    if (presented_token == 0u || current_secret.empty()) return false;
    if (expiry_s < now_s || (expiry_s - now_s) > kRelayTokenMaxSkewSeconds) return false;

    auto ct_eq_u64 = [](uint64_t a, uint64_t b) -> bool {
        volatile uint64_t diff = a ^ b;
        return diff == 0u;
    };

    const uint64_t expected_cur = compute_sm4r_relay_token(current_secret, match_id, slot, num_players, flags, expiry_s);
    uint8_t matched = ct_eq_u64(presented_token, expected_cur) ? 1u : 0u;
    if (!prev_secret.empty()) {
        const uint64_t expected_prev =
            compute_sm4r_relay_token(prev_secret, match_id, slot, num_players, flags, expiry_s);
        matched |= ct_eq_u64(presented_token, expected_prev) ? 1u : 0u;
    }
    return matched != 0u;
}

bool encode_relay_packet(const RelayPacket& pkt, std::vector<uint8_t>& out) {
    out.clear();
    std::array<uint8_t, kRelayMaxDatagramBytes> stack_buf{};
    size_t wire_len = 0u;
    if (!encode_relay_packet_stack(pkt, stack_buf.data(), wire_len)) return false;
    out.assign(stack_buf.data(), stack_buf.data() + wire_len);
    return true;
}

bool decode_relay_packet(const uint8_t* data, size_t len, RelayPacket& out) {
    out = RelayPacket{};
    if (!data || len < kRelayHeaderBytes || len > kRelayMaxDatagramBytes) return false;

    wire::WireReader hdr(data, len);
    uint32_t magic = 0u;
    uint8_t ver = 0u;
    uint8_t raw_type = 0u;
    uint16_t body_len = 0u;
    uint32_t expected_crc = 0u;
    if (!hdr.read_u32_le(magic) || !hdr.read_u8(ver) || !hdr.read_u8(raw_type) ||
        !hdr.read_u16_le(body_len) || !hdr.read_u32_le(expected_crc)) {
        return false;
    }
    if (magic != kRelayMagic || ver != kRelayVersion) return false;
    if (kRelayHeaderBytes + static_cast<size_t>(body_len) != len) return false;
    if (relay_frame_crc32(data, data + kRelayHeaderBytes, body_len) != expected_crc) return false;

    wire::WireReader b(nullptr, 0u);
    if (!hdr.sub_reader(body_len, b)) return false;

    out.type = static_cast<RelayMsgType>(raw_type);
    switch (out.type) {
    case RelayMsgType::kProbePing:
        if (body_len < kProbePingBodyBytes) return false;
        return b.read_u32_le(out.probe_id) && b.read_u64_le(out.client_send_us);
    case RelayMsgType::kProbePong:
        if (body_len != 12u + kRegionNameMax + 4u) return false;
        return b.read_u32_le(out.probe_id) && b.read_u64_le(out.client_send_us) &&
               b.read_fixed_str(kRegionNameMax, out.region_id) && b.read_u8(out.load_pct);
    case RelayMsgType::kRelayRegister:
        if (body_len != kRelayRegisterBodyBytes) return false;
        return b.read_u32_le(out.match_id) && b.read_u64_le(out.token) &&
               b.read_u8(out.slot) && b.read_u8(out.num_players) &&
               b.read_u16_le(out.flags) && b.read_u32_le(out.relay_expiry_s);
    case RelayMsgType::kRelayRegisterAck:
        if (body_len != 12u && body_len != 20u) return false;
        if (!b.read_u32_le(out.match_id) || !b.read_u8(out.slot) || !b.read_u8(out.status) ||
            !b.read_u16_le(out.observed_port) || !b.read_u32_le(out.observed_ipv4_be)) {
            return false;
        }
        return (body_len == 12u) || b.read_u64_le(out.challenge);
    case RelayMsgType::kRelayData:
    case RelayMsgType::kDirectData: {
        if (body_len < 16u || static_cast<size_t>(body_len - 16u) > kRelayMaxPayloadBytes) return false;
        uint16_t pad = 0u;
        if (!b.read_u32_le(out.match_id) || !b.read_u64_le(out.token) ||
            !b.read_u8(out.slot) || !b.read_u8(out.dst_slot) || !b.read_u16_le(pad)) {
            return false;
        }
        const size_t plen = b.remaining();
        const uint8_t* ptr = nullptr;
        if (!b.read_span(plen, ptr)) return false;
        if (plen > 0u) out.payload.assign(ptr, ptr + plen);
        return true;
    }
    case RelayMsgType::kPunch:
    case RelayMsgType::kPunchAck:
        if (body_len != 16u) return false;
        return b.read_u32_le(out.match_id) && b.read_u64_le(out.token) &&
               b.read_u8(out.slot) && b.read_u8(out.dst_slot) && b.read_u16_le(out.attempt);
    case RelayMsgType::kKeepalive:
        if (body_len != 16u && body_len != 24u) return false;
        if (!b.read_u32_le(out.match_id) || !b.read_u64_le(out.token) || !b.read_u8(out.slot) || !b.skip(3u)) {
            return false;
        }
        return (body_len == 16u) || b.read_u64_le(out.challenge);
    case RelayMsgType::kPathProbe:
        if (body_len != 16u) return false;
        return b.read_u32_le(out.match_id) && b.read_u64_le(out.token) &&
               b.read_u8(out.slot) && b.read_u8(out.dst_slot) && b.read_u16_le(out.flags);
    default:
        return false;
    }
}

// ------------------------------------------------ Multi-Region Probing & Smart Midpoint Selection

uint32_t relay_selection_score(const RegionProbeResult& r) {
    if (!r.reachable) return (std::numeric_limits<uint32_t>::max)();
    const uint32_t base_rtt = (r.smoothed_rtt_ms != 0xFFFFu) ? uint32_t(r.smoothed_rtt_ms) : uint32_t(r.rtt_ms);
    const uint32_t jitter_pen = uint32_t(r.jitter_ms) / 2u;
    const uint32_t load_pen = (r.load_pct >= 80u) ? uint32_t(r.load_pct - 75u) * 2u : 0u;
    uint32_t loss_pen = 0u;
    if (r.probes_sent > r.probes_received) {
        loss_pen = uint32_t(r.probes_sent - r.probes_received) * 20u;
    }
    return base_rtt + jitter_pen + load_pen + loss_pen;
}

bool select_nearest_relay(const std::vector<RegionProbeResult>& results, RegionProbeResult& out) {
    bool found = false;
    uint32_t best_score = (std::numeric_limits<uint32_t>::max)();
    for (const auto& r : results) {
        if (!r.reachable) continue;
        const uint32_t sc = relay_selection_score(r);
        if (!found || sc < best_score || (sc == best_score && r.rtt_ms < out.rtt_ms)) {
            out = r;
            best_score = sc;
            found = true;
        }
    }
    return found;
}

MidpointRelayChoice select_midpoint_relay(const std::vector<std::vector<PeerRegionRtt>>& player_probes) {
    MidpointRelayChoice best{};
    if (player_probes.empty()) return best;

    const size_t n_players = player_probes.size();
    struct RegionAgg {
        std::vector<bool> seen;
        std::vector<uint16_t> rtt_ms;
        std::vector<uint16_t> jitter_ms;
        uint8_t max_load = 0u;
        size_t reachable_count = 0u;
    };
    std::map<std::string, RegionAgg> by_region;

    for (size_t p = 0u; p < n_players; ++p) {
        for (const auto& entry : player_probes[p]) {
            if (!entry.reachable || entry.region_id.empty() || entry.rtt_ms == 0xFFFFu) continue;
            auto& agg = by_region[entry.region_id];
            if (agg.seen.empty()) {
                agg.seen.assign(n_players, false);
                agg.rtt_ms.assign(n_players, 0xFFFFu);
                agg.jitter_ms.assign(n_players, 0u);
            }
            if (!agg.seen[p] || entry.rtt_ms < agg.rtt_ms[p]) {
                if (!agg.seen[p]) ++agg.reachable_count;
                agg.seen[p] = true;
                agg.rtt_ms[p] = entry.rtt_ms;
                agg.jitter_ms[p] = entry.jitter_ms;
                agg.max_load = std::max(agg.max_load, entry.load_pct);
            }
        }
    }

    for (const auto& kv : by_region) {
        const std::string& reg_id = kv.first;
        const RegionAgg& agg = kv.second;
        if (agg.reachable_count != n_players) continue;

        uint16_t min_leg = 0xFFFFu;
        uint16_t max_leg = 0u;
        std::vector<uint32_t> eff(n_players, 0u);
        for (size_t p = 0u; p < n_players; ++p) {
            min_leg = std::min(min_leg, agg.rtt_ms[p]);
            max_leg = std::max(max_leg, agg.rtt_ms[p]);
            eff[p] = uint32_t(agg.rtt_ms[p]) + uint32_t(agg.jitter_ms[p]) / 2u;
        }

        uint32_t worst_pair_rtt = 0u;
        uint32_t worst_raw_pair = 0u;
        if (n_players == 1u) {
            worst_pair_rtt = eff[0];
            worst_raw_pair = agg.rtt_ms[0];
        } else {
            for (size_t i = 0u; i < n_players; ++i) {
                for (size_t j = i + 1u; j < n_players; ++j) {
                    worst_pair_rtt = std::max(worst_pair_rtt, eff[i] + eff[j]);
                    worst_raw_pair = std::max(worst_raw_pair, uint32_t(agg.rtt_ms[i]) + uint32_t(agg.rtt_ms[j]));
                }
            }
        }

        const uint16_t imbalance = static_cast<uint16_t>(max_leg - min_leg);
        const uint32_t load_pen = (agg.max_load >= 80u) ? uint32_t(agg.max_load - 75u) * 2u : 0u;
        // Primary objective: minimize worst-pair end-to-end RTT (RTT_i + RTT_j + jitter/2);
        // secondary tie-breaker: balanced leg midpoint (imbalance / 8) and load avoidance.
        const uint32_t score = worst_pair_rtt * 8u + uint32_t(imbalance) + load_pen * 8u;

        if (!best.found || score < best.composite_score ||
            (score == best.composite_score && worst_raw_pair < best.estimated_pair_rtt_ms) ||
            (score == best.composite_score && worst_raw_pair == best.estimated_pair_rtt_ms &&
             max_leg < best.max_leg_rtt_ms)) {
            best.found = true;
            best.region_id = reg_id;
            best.estimated_pair_rtt_ms = worst_raw_pair;
            best.max_leg_rtt_ms = max_leg;
            best.leg_imbalance_ms = imbalance;
            best.composite_score = score;
        }
    }

    return best;
}

MidpointRelayChoice select_midpoint_relay_2p(const std::vector<RegionProbeResult>& local_probes,
                                             const std::vector<PeerRegionRtt>& peer_probes) {
    std::vector<PeerRegionRtt> local_conv;
    local_conv.reserve(local_probes.size());
    for (const auto& r : local_probes) {
        PeerRegionRtt p{};
        p.region_id = r.region_id;
        p.rtt_ms = (r.smoothed_rtt_ms != 0xFFFFu) ? r.smoothed_rtt_ms : r.rtt_ms;
        p.jitter_ms = r.jitter_ms;
        p.load_pct = r.load_pct;
        p.reachable = r.reachable;
        local_conv.push_back(std::move(p));
    }
    return select_midpoint_relay({local_conv, peer_probes});
}

std::vector<RegionProbeResult> RelayProbeList::probe() const {
    std::vector<RegionProbeResult> results;
    results.reserve(candidates.size());
    if (candidates.empty()) return results;

    ensure_wsa_init();

    const uint32_t total_timeout_ms = std::clamp<uint32_t>(config.timeout_ms, 30u, 5000u);
    const uint8_t samples = std::clamp<uint8_t>(config.samples_per_relay, 1u, 8u);
    const uint32_t dns_ms = std::clamp<uint32_t>(config.dns_timeout_ms, 50u, 1000u);
    // Fit all probe bursts into the first 65% of total_timeout_ms so the final burst has ample reply time.
    const uint32_t max_interval =
        (samples > 1u) ? std::max<uint32_t>(5u, (total_timeout_ms * 65u) / (100u * uint32_t(samples - 1u)))
                       : total_timeout_ms;
    const uint32_t interval_ms = std::min<uint32_t>(std::max<uint32_t>(5u, config.sample_interval_ms), max_interval);

    std::random_device rd;
    const uint32_t salt = (rd() & 0xFFFFu) << 16;

    struct Pending {
        RegionProbeResult res;
        sockaddr_in addr{};
        bool addr_ok = false;
        std::array<uint64_t, 8> send_us{};
        std::array<bool, 8> sample_rx{};
        uint64_t min_rtt_us = (std::numeric_limits<uint64_t>::max)();
        uint64_t srtt_us = 0u;
        uint64_t prev_rtt_us = 0u;
        uint64_t jitter_us = 0u;
        uint8_t rx_count = 0u;
    };
    std::vector<Pending> pending;
    pending.reserve(candidates.size());

    bool any_resolved = false;
    bool all_loopback = true;
    for (size_t i = 0u; i < candidates.size(); ++i) {
        Pending p{};
        p.res.region_id = candidates[i].region_id;
        p.res.host = candidates[i].host;
        p.res.port = candidates[i].port;
        std::string rerr;
        if (!candidates[i].host.empty() && candidates[i].port != 0u) {
            p.addr_ok = resolve_ipv4(candidates[i].host, candidates[i].port, p.addr, rerr, dns_ms);
        }
        if (p.addr_ok) {
            any_resolved = true;
            if (!is_loopback_ipv4_be(p.addr.sin_addr.s_addr)) {
                all_loopback = false;
            }
        }
        pending.push_back(std::move(p));
    }

    UdpSock sock = kBadSock;
    uint16_t bound_port = 0u;
    std::string err;
    const std::string bind_host = (!any_resolved || all_loopback) ? "127.0.0.1" : "0.0.0.0";
    if (!create_bound_udp(bind_host, 0u, sock, bound_port, err)) {
        for (const auto& r : candidates) {
            RegionProbeResult rr{};
            rr.region_id = r.region_id;
            rr.host = r.host;
            rr.port = r.port;
            results.push_back(std::move(rr));
        }
        return results;
    }

    const uint64_t start_us = steady_now_us();
    const uint64_t deadline_us = start_us + uint64_t(total_timeout_ms) * 1000ull;

    std::array<uint8_t, kRelayMaxDatagramBytes> tx_buf{};
    std::array<uint8_t, kRelayMaxDatagramBytes> rx_buf{};

    auto make_probe_id = [&](size_t relay_idx, uint8_t sample_idx) -> uint32_t {
        return salt | (static_cast<uint32_t>(relay_idx & 0x3FFu) << 6) | static_cast<uint32_t>(sample_idx & 0x3Fu);
    };

    auto drain_replies = [&] {
        for (int iter = 0; iter < 128; ++iter) {
            sockaddr_in from{};
            SockLen flen = sizeof(from);
            const int n = static_cast<int>(recvfrom(sock, reinterpret_cast<char*>(rx_buf.data()),
                                                    static_cast<int>(rx_buf.size()), 0,
                                                    reinterpret_cast<sockaddr*>(&from), &flen));
            if (n <= 0) break;
            RelayPacket pong{};
            if (!decode_relay_packet(rx_buf.data(), static_cast<size_t>(n), pong) ||
                pong.type != RelayMsgType::kProbePong) {
                continue;
            }
            if ((pong.probe_id & 0xFFFF0000u) != salt) continue;
            const size_t relay_idx = static_cast<size_t>((pong.probe_id >> 6) & 0x3FFu);
            const uint8_t sidx = static_cast<uint8_t>(pong.probe_id & 0x3Fu);
            if (relay_idx >= pending.size() || sidx >= samples) continue;

            Pending& p = pending[relay_idx];
            if (!p.addr_ok || p.sample_rx[sidx]) continue;
            if (!udp::sockaddr_ipv4_equal(from, p.addr)) continue;
            // Verify echoed timestamp matches our locally recorded send timestamp (anti-RTT-spoofing).
            if (p.send_us[sidx] == 0u || pong.client_send_us != p.send_us[sidx]) continue;

            const uint64_t rx_us = steady_now_us();
            const uint64_t rtt_us = (rx_us >= p.send_us[sidx]) ? (rx_us - p.send_us[sidx]) : 0ull;
            p.sample_rx[sidx] = true;
            ++p.rx_count;
            p.min_rtt_us = std::min(p.min_rtt_us, rtt_us);
            if (p.rx_count == 1u) {
                p.srtt_us = rtt_us;
                p.jitter_us = 0u;
            } else {
                const uint64_t diff = (rtt_us >= p.prev_rtt_us) ? (rtt_us - p.prev_rtt_us) : (p.prev_rtt_us - rtt_us);
                p.srtt_us = (3ull * p.srtt_us + rtt_us + 2ull) / 4ull;
                if (p.rx_count == 2u) {
                    p.jitter_us = diff;
                } else {
                    p.jitter_us = (3ull * p.jitter_us + diff + 2ull) / 4ull;
                }
            }
            p.prev_rtt_us = rtt_us;
            p.res.reachable = true;
            p.res.load_pct = pong.load_pct;
            if (!pong.region_id.empty()) p.res.region_id = pong.region_id;
        }
    };

    auto all_samples_collected = [&]() -> bool {
        for (const auto& p : pending) {
            if (p.addr_ok && p.rx_count < samples) return false;
        }
        return true;
    };

    uint8_t next_burst = 0u;
    uint64_t next_burst_us = start_us;

    for (;;) {
        const uint64_t now_us = steady_now_us();
        if (next_burst < samples && now_us >= next_burst_us) {
            for (size_t i = 0u; i < pending.size(); ++i) {
                Pending& p = pending[i];
                if (!p.addr_ok) continue;
                const uint64_t send_ts = steady_now_us();
                RelayPacket ping{};
                ping.type = RelayMsgType::kProbePing;
                ping.probe_id = make_probe_id(i, next_burst);
                ping.client_send_us = send_ts;
                size_t tx_len = 0u;
                if (encode_relay_packet_stack(ping, tx_buf.data(), tx_len)) {
                    p.send_us[next_burst] = send_ts;
                    ++p.res.probes_sent;
                    sendto(sock, reinterpret_cast<const char*>(tx_buf.data()), static_cast<int>(tx_len),
                           kSendNoSigPipeFlags, reinterpret_cast<const sockaddr*>(&p.addr), sizeof(p.addr));
                }
            }
            ++next_burst;
            next_burst_us = start_us + uint64_t(next_burst) * uint64_t(interval_ms) * 1000ull;
        }

        drain_replies();
        if (next_burst >= samples && all_samples_collected()) break;

        const uint64_t after_us = steady_now_us();
        if (after_us >= deadline_us) break;

        uint64_t wake_target = deadline_us;
        if (next_burst < samples && next_burst_us < wake_target) {
            wake_target = next_burst_us;
        }
        const uint64_t wait_us = (wake_target > after_us) ? (wake_target - after_us) : 0ull;
        const int wait_ms = static_cast<int>(std::clamp<uint64_t>((wait_us + 999ull) / 1000ull, 1ull, 10ull));
        PollFd pfd{};
        pfd.fd = sock;
        pfd.events = kPollReadEvent;
        pfd.revents = 0;
        poll_wait_readable(&pfd, 1u, wait_ms);
    }

    drain_replies();
    close_udp_sock(sock);

    for (auto& p : pending) {
        p.res.probes_received = p.rx_count;
        if (p.res.reachable && p.rx_count > 0u) {
            auto us_to_ms = [](uint64_t us) -> uint16_t {
                return static_cast<uint16_t>(std::min<uint64_t>(65534ull, (us + 500ull) / 1000ull));
            };
            p.res.min_rtt_ms = us_to_ms(p.min_rtt_us);
            p.res.smoothed_rtt_ms = us_to_ms(p.srtt_us);
            p.res.jitter_ms = us_to_ms(p.jitter_us);
            p.res.rtt_ms = p.res.smoothed_rtt_ms;
        }
        results.push_back(std::move(p.res));
    }

    std::stable_sort(results.begin(), results.end(), [](const RegionProbeResult& a, const RegionProbeResult& b) {
        if (a.reachable != b.reachable) return a.reachable > b.reachable;
        const uint32_t sa = relay_selection_score(a);
        const uint32_t sb = relay_selection_score(b);
        if (sa != sb) return sa < sb;
        return a.rtt_ms < b.rtt_ms;
    });
    return results;
}

std::vector<RegionProbeResult> probe_regional_relays(const std::vector<RelayRegionEndpoint>& regions,
                                                     uint32_t timeout_ms) {
    RelayProbeList list{};
    list.candidates = regions;
    list.config.timeout_ms = timeout_ms;
    list.config.samples_per_relay = (timeout_ms >= 200u) ? 4u : 2u;
    list.config.sample_interval_ms = std::clamp<uint32_t>(timeout_ms / 10u, 10u, 35u);
    list.config.dns_timeout_ms = std::min<uint32_t>(timeout_ms, 250u);
    return list.probe();
}

// ------------------------------------------------ RelayClient Implementation

struct RelayClient::Impl {
    mutable std::mutex mutex;
    RelayConfig cfg{};
    bool opened = false;
    std::atomic<bool> running{false};
    std::thread worker;

    UdpSock ext_sock = kBadSock;
    uint16_t ext_port = 0;
    uint32_t ext_ipv4_be = 0;
    UdpSock ext_sock6 = kBadSock;
    uint16_t ext_port6 = 0;
    std::atomic<uint16_t> ext_port_atomic{0u};
    std::atomic<uint32_t> ext_ipv4_be_atomic{0u};
    std::atomic<uint16_t> ext_port6_atomic{0u};
    std::array<std::atomic<uint16_t>, kMaxPlayers> bridge_ports_atomic{};
    NatPortMapper nat_mapper;

    struct RelayEndpointState {
        std::string region_id;
        sockaddr_storage addr{};
        int family = AF_INET;
        uint16_t port = 0;
        bool registered = false;
        bool dead = false;
        bool token_expired = false;
        uint32_t reg_backoff_ms = 100u;
        uint64_t last_reg_tx_us = 0;
        uint64_t last_ka_tx_us = 0;
        uint64_t last_rx_us = 0;
        uint64_t last_auth_rx_us = 0;
        uint64_t last_peer_data_rx_us = 0;
        uint64_t last_peer_data_tx_us = 0;
        uint64_t last_liveness_tx_us = 0;
        uint64_t active_since_us = 0;
        uint32_t probe_id = 0;
        uint64_t probe_send_us = 0;
        uint64_t last_rtt_probe_tx_us = 0;
        uint64_t measured_rtt_us = 0;
        uint16_t measured_rtt_ms = 0xFFFFu;
        uint64_t register_challenge = 0;

        bool is_ipv6() const noexcept { return family == AF_INET6; }
        const sockaddr_in& addr_v4() const noexcept {
            return *reinterpret_cast<const sockaddr_in*>(&addr);
        }
        const sockaddr_in6& addr_v6() const noexcept {
            return *reinterpret_cast<const sockaddr_in6*>(&addr);
        }
    };
    std::vector<RelayEndpointState> relays;
    size_t active_relay_idx = 0;
    uint32_t next_probe_seq = 1u;

    static constexpr uint64_t kDefaultRelayTokenTtlS = 3600ull;
    static constexpr uint64_t kRelayTokenExpiryGraceS = 30ull;

    bool has_relay = false;
    bool relay_registered = false;
    bool menu_load_grace = false;
    uint32_t wall_epoch_s_override = 0u;
    uint64_t relay_token_issued_mono_us = 0u;
    uint64_t relay_token_deadline_mono_us = 0u;
    uint32_t observed_ipv4_be = 0;
    uint16_t observed_port = 0;

    // Grace window for seamless stateless HMAC token rotation mid-match.
    uint64_t prev_relay_token = 0;
    uint64_t prev_token_grace_until_us = 0;

    uint64_t open_us = 0;
    uint64_t last_punch_tx_us = 0;
    uint64_t last_low_port_tx_us = 0;
    uint64_t last_path_probe_tx_us = 0;
    uint16_t punch_attempt = 0;

    // Learned RollbackTransport local port on 127.0.0.1.
    bool transport_addr_known = false;
    sockaddr_in transport_addr{};

    struct PeerBridge {
        bool active = false;
        UdpSock bridge_sock = kBadSock;
        uint16_t bridge_port = 0;

        bool has_ext_candidate = false;
        sockaddr_in ext_candidate{};
        bool has_lan_candidate = false;
        sockaddr_in lan_candidate{};
        bool has_ipv6_candidate = false;
        sockaddr_in6 ipv6_candidate{};

        bool direct_ready = false;
        sockaddr_in direct_addr{};
        bool seen_peer_punch = false;
        bool seen_peer_punch_ack = false;
        uint32_t direct_rx_consec = 0;
        uint64_t last_direct_rx_us = 0;
        uint64_t last_direct_data_rx_us = 0;
        uint64_t last_recip_punch_us = 0;

        bool direct6_ready = false;
        sockaddr_in6 direct6_addr{};
        bool seen_peer_punch6 = false;
        bool seen_peer_punch6_ack = false;
        uint32_t direct6_rx_consec = 0;
        uint64_t last_direct6_rx_us = 0;
        uint64_t last_direct6_data_rx_us = 0;
        uint64_t last_recip_punch6_us = 0;

        uint64_t last_direct_ka_tx_us = 0;
        uint64_t last_unicast_relay_data_rx_us = 0;
        uint64_t last_relay_data_rx_us = 0;
        uint64_t local_pair_nonce = 0;
        uint64_t remote_pair_nonce = 0;
        uint64_t pairwise_direct_token = 0;
        uint64_t last_pair_key_tx_us = 0;
        uint64_t next_bg_punch_us = 0;
        uint32_t bg_punch_interval_ms = 500u;
        bool ever_routed_relay = false;
        bool disconnected = false;
        uint32_t missed_broadcast_batches = 0;

        // Direct & end-to-end relayed RTT telemetry for RTT-aware Relay -> Direct P2P hot-swap.
        std::array<uint64_t, 16> punch_tx_us{};
        std::array<uint16_t, 16> punch_tx_attempt{};
        uint64_t direct_rtt_us = 0;
        uint64_t direct6_rtt_us = 0;
        uint8_t direct_rtt_samples = 0;
        uint8_t direct6_rtt_samples = 0;
        uint64_t relayed_e2e_rtt_us = 0;
        uint8_t relayed_e2e_rtt_samples = 0;
        uint64_t last_relayed_probe_tx_us = 0;
        uint64_t last_relayed_probe_token = 0;
        std::array<uint64_t, 8> relayed_s4nt_ping_wire_ts{};
        std::array<uint64_t, 8> relayed_s4nt_ping_tx_us{};
        uint8_t relayed_s4nt_ping_pos = 0;
        uint64_t last_failover_to_relay_us = 0;

        // Paced hole-punch cursors (max 2 IPv4 packets per peer per tick for train_pass routers).
        size_t low_port_cursor = 0u;
        size_t low_ports_remaining = 0u;
        size_t stride_port_cursor = 0u;
        size_t birthday_port_cursor = 0u;
        int32_t peer_port_stride = 0;
        uint8_t extra_probe_phase = 0u;
        bool ttl2_opener_sent = false;
        uint64_t ttl2_opener_sent_us = 0u;
        uint16_t v4_punch_attempts = 0u;
        uint32_t total_punch_attempts = 0u;
        uint32_t bg_punch_count = 0u;
        bool bg_ttl2_reopen_pending = false;
        bool bg_port_block_pending = false;
        bool peer_port_changed = false;
        bool early_port_block = false;
        PortBlockOpener port_block{};
        uint64_t last_port_block_part_us = 0u;
        bool dslite_hold_active = false;
        bool hold_peer_first_v4 = false;
        bool allow_vpn_lan = false;
        bool peer_uses_unique_token = false;
        bool peer_uses_legacy_token = false;
        bool peer_confirmed_pairwise_token = false;

        DualStackPathState path_state{};
        HappyEyeballsRace happy_eyeballs{};

        RelayRouteKind route = RelayRouteKind::kUnconnected;
        std::deque<std::vector<uint8_t>> early_inbound;
    };
    struct PendingBridgeMsg {
        int slot = -1;
        uint16_t len = 0;
        bool consumed = false;
        std::array<uint8_t, kRelayMaxPayloadBytes> data{};
    };
    std::array<PeerBridge, kMaxPlayers> peers{};
    std::vector<PendingBridgeMsg> bridge_batch;
    uint32_t bridge_batch_seen_mask = 0u;
    uint64_t bridge_batch_deadline_us = 0u;
    MatchQoS qos{};
    RelayStats stats{};
    std::atomic<LoopWatch*> loop_watch{nullptr};
    uint64_t last_loop_watch_poll_us = 0u;
    RelayClient::V4TxHookFn v4_tx_hook;

    static bool should_update_direct_addr(const PeerBridge& pb, const sockaddr_in& from, uint64_t now_us) {
        return should_prefer_ipv4_direct_addr(pb.direct_addr.sin_addr.s_addr, from.sin_addr.s_addr,
                                              pb.last_direct_rx_us, now_us, 1'000'000ull);
    }

    static uint64_t draw_csprng_nonzero_u64(uint64_t mix_a, uint64_t mix_b) {
        uint8_t raw[16]{};
        bool got_os = false;
#ifdef _WIN32
        using BCryptGenRandomFn = long(__stdcall*)(void*, unsigned char*, unsigned long, unsigned long);
        constexpr unsigned long kUseSystemPreferredRng = 0x00000002ul;
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
        static BCryptGenRandomFn fn_gen = []() -> BCryptGenRandomFn {
            HMODULE mod = LoadLibraryExW(L"bcrypt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!mod) return nullptr;
            return reinterpret_cast<BCryptGenRandomFn>(
                reinterpret_cast<void*>(GetProcAddress(mod, "BCryptGenRandom")));
        }();
        if (fn_gen && fn_gen(nullptr, raw, static_cast<unsigned long>(sizeof(raw)), kUseSystemPreferredRng) == 0) {
            got_os = true;
        }
#else
        if (FILE* f = std::fopen("/dev/urandom", "rb")) {
            got_os = (std::fread(raw, 1u, sizeof(raw), f) == sizeof(raw));
            std::fclose(f);
        }
#endif
        if (!got_os) {
            std::random_device rd;
            uint32_t words[4] = {rd(), rd(), rd(), rd()};
            std::memcpy(raw, words, sizeof(raw));
        }
        uint8_t extra[24]{};
        wire::write_u64_le(extra + 0u, mix_a);
        wire::write_u64_le(extra + 8u, mix_b);
        wire::write_u64_le(extra + 16u, steady_now_us());
        wiiunet::Sha256 sha;
        sha.update(raw, sizeof(raw));
        sha.update(extra, sizeof(extra));
        uint8_t digest[32]{};
        sha.finish(digest);
        uint64_t v = wire::rd_u64_le(digest);
        if (v == 0u) v = wire::rd_u64_le(digest + 8u);
        return (v != 0u) ? v : 1ull;
    }

    uint64_t derive_pairwise_token_locked(int remote_slot, uint64_t local_nonce, uint64_t remote_nonce) const {
        const uint8_t lo = static_cast<uint8_t>(std::min(cfg.local_slot, remote_slot));
        const uint8_t hi = static_cast<uint8_t>(std::max(cfg.local_slot, remote_slot));
        const uint64_t n_lo = (cfg.local_slot < remote_slot) ? local_nonce : remote_nonce;
        const uint64_t n_hi = (cfg.local_slot < remote_slot) ? remote_nonce : local_nonce;
        static constexpr char kTag[] = "S4RP-PAIR-DIRECT-V1";
        uint8_t buf[30]{};
        wire::write_u32_le(buf + 0u, cfg.match_id);
        wire::write_u64_le(buf + 4u, cfg.connect_token);
        buf[12] = lo;
        buf[13] = hi;
        wire::write_u64_le(buf + 14u, n_lo);
        wire::write_u64_le(buf + 22u, n_hi);
        wiiunet::Sha256 sha;
        sha.update(reinterpret_cast<const uint8_t*>(kTag), sizeof(kTag) - 1u);
        sha.update(buf, sizeof(buf));
        uint8_t digest[32]{};
        sha.finish(digest);
        uint64_t tok = wire::rd_u64_le(digest);
        if (tok == 0u) tok = wire::rd_u64_le(digest + 8u);
        return (tok != 0u) ? tok : 1ull;
    }

    bool has_unique_peer_token_locked(int remote_slot) const {
        if (remote_slot < 0 || remote_slot >= kMaxPlayers) return false;
        if (peers[static_cast<size_t>(remote_slot)].pairwise_direct_token != 0u) return true;
        const uint64_t tok = cfg.peer_connect_tokens[static_cast<size_t>(remote_slot)];
        if (tok == 0u || tok == cfg.connect_token) return false;
        for (int o = 0; o < cfg.num_players; ++o) {
            if (o == cfg.local_slot || o == remote_slot) continue;
            if (cfg.peer_connect_tokens[static_cast<size_t>(o)] == tok) return false;
        }
        return true;
    }

    uint64_t direct_token_for_slot_locked(int remote_slot) const {
        if (remote_slot >= 0 && remote_slot < kMaxPlayers) {
            const PeerBridge& pb = peers[static_cast<size_t>(remote_slot)];
            if (pb.pairwise_direct_token != 0u) return pb.pairwise_direct_token;
            if (pb.peer_uses_legacy_token && cfg.connect_token != 0u) return cfg.connect_token;
            const uint64_t per_slot = cfg.peer_connect_tokens[static_cast<size_t>(remote_slot)];
            if (per_slot != 0u) return per_slot;
        }
        return cfg.connect_token;
    }

    // Dual-accept direct P2P token verification:
    //   1. Pairwise S4RP token (if negotiated) -> unique.
    //   2. Per-slot derived token (cfg.peer_connect_tokens[slot]) -> unique when distinct.
    //   3. Match-wide cfg.connect_token -> accepted for 0.3.18 backward compatibility before
    //      unique/pairwise lock-in, but NEVER grants 3P/4P unique-slot CGNAT/same-NAT elevation.
    bool direct_token_matches_slot_locked(int remote_slot,
                                          uint64_t tok,
                                          bool& out_is_unique_tok,
                                          bool& out_is_legacy_tok) const {
        out_is_unique_tok = false;
        out_is_legacy_tok = false;
        if (remote_slot < 0 || remote_slot >= kMaxPlayers || tok == 0u) return false;
        const PeerBridge& pb = peers[static_cast<size_t>(remote_slot)];
        if (pb.pairwise_direct_token != 0u) {
            if (tok == pb.pairwise_direct_token) {
                out_is_unique_tok = true;
                return true;
            }
            // Once the remote peer has proven cutover to pairwise_direct_token, strictly reject
            // older tokens; during the 1-RTT KeyOffer/KeyAck window, accept in-flight per-slot or
            // legacy tokens without elevating CGNAT/same-NAT privileges so live direct traffic
            // in 3P/4P never drops.
            if (pb.peer_confirmed_pairwise_token) {
                return false;
            }
        }
        const uint64_t per_slot = cfg.peer_connect_tokens[static_cast<size_t>(remote_slot)];
        if (per_slot != 0u && tok == per_slot) {
            // During the unconfirmed pairwise_direct_token grace window, keep out_is_unique_tok=false
            // so fallback tokens require a known candidate IP until pairwise cutover completes.
            out_is_unique_tok = (pb.pairwise_direct_token == 0u) && has_unique_peer_token_locked(remote_slot);
            return true;
        }
        if (cfg.connect_token != 0u && tok == cfg.connect_token && !pb.peer_uses_unique_token) {
            out_is_legacy_tok = (per_slot != 0u && per_slot != cfg.connect_token);
            return true;
        }
        return false;
    }

    void note_peer_token_mode_locked(int remote_slot, bool is_unique_tok, bool is_legacy_tok, uint64_t matched_tok = 0u) {
        if (remote_slot < 0 || remote_slot >= kMaxPlayers) return;
        PeerBridge& pb = peers[static_cast<size_t>(remote_slot)];
        if (pb.pairwise_direct_token != 0u && matched_tok == pb.pairwise_direct_token) {
            pb.peer_confirmed_pairwise_token = true;
        }
        if (is_unique_tok) {
            pb.peer_uses_unique_token = true;
            pb.peer_uses_legacy_token = false;
        } else if (is_legacy_tok && !pb.peer_uses_unique_token) {
            pb.peer_uses_legacy_token = true;
        }
    }

    bool sender_matches_slot_v4_locked(int claimed_slot,
                                       const sockaddr_in& from,
                                       bool is_data,
                                       uint64_t now_us,
                                       bool used_unique_token,
                                       bool* out_cgnat_ip_change = nullptr) const {
        if (out_cgnat_ip_change) *out_cgnat_ip_change = false;
        if (claimed_slot < 0 || claimed_slot >= cfg.num_players || claimed_slot == cfg.local_slot) {
            return false;
        }
        const PeerBridge& pb = peers[static_cast<size_t>(claimed_slot)];
        if (!pb.active) return false;

        // Block exact (ip, port) collisions against any other slot's active endpoint or candidates.
        bool ip_shared_with_other_slot = false;
        for (int o = 0; o < cfg.num_players; ++o) {
            if (o == cfg.local_slot || o == claimed_slot) continue;
            const PeerBridge& ob = peers[static_cast<size_t>(o)];
            if (!ob.active) continue;
            if (ob.last_direct_rx_us != 0u) {
                if (udp::sockaddr_ipv4_equal(from, ob.direct_addr)) return false;
                if (from.sin_addr.s_addr == ob.direct_addr.sin_addr.s_addr) ip_shared_with_other_slot = true;
            }
            if (ob.has_ext_candidate) {
                if (udp::sockaddr_ipv4_equal(from, ob.ext_candidate)) return false;
                if (from.sin_addr.s_addr == ob.ext_candidate.sin_addr.s_addr) ip_shared_with_other_slot = true;
            }
            if (ob.has_lan_candidate) {
                if (udp::sockaddr_ipv4_equal(from, ob.lan_candidate)) return false;
                if (from.sin_addr.s_addr == ob.lan_candidate.sin_addr.s_addr) ip_shared_with_other_slot = true;
            }
        }

        const bool has_cands = pb.has_ext_candidate || pb.has_lan_candidate;
        const bool ip_matches_known =
            (pb.has_ext_candidate && from.sin_addr.s_addr == pb.ext_candidate.sin_addr.s_addr) ||
            (pb.has_lan_candidate && from.sin_addr.s_addr == pb.lan_candidate.sin_addr.s_addr) ||
            (pb.last_direct_rx_us != 0u && from.sin_addr.s_addr == pb.direct_addr.sin_addr.s_addr);

        if (has_cands && !ip_matches_known) {
            // Multi-IP CGNAT acceptance (BrawlOnline #109): accept an unmatched WAN IPv4
            // ONLY when caller already authenticated the 64-bit ConnectToken, source is a
            // valid non-loopback unicast IPv4 not shared with another slot, the slot token
            // is unique (2P match or unique per-slot token), and no fresh active direct route
            // (<= 500 ms) is being hijacked mid-match.
            const uint64_t expected_tok = direct_token_for_slot_locked(claimed_slot);
            const bool valid_wan_src =
                is_valid_unicast_ipv4_addr(from.sin_addr.s_addr) &&
                !is_loopback_ipv4_addr(from.sin_addr.s_addr);
            const bool slot_tok_unique = (cfg.num_players == 2) || used_unique_token;
            const bool route_idle_or_new =
                !pb.direct_ready || pb.last_direct_rx_us == 0u ||
                (now_us >= pb.last_direct_rx_us && (now_us - pb.last_direct_rx_us) > 500'000ull);
            if (expected_tok == 0u || !valid_wan_src || ip_shared_with_other_slot ||
                !slot_tok_unique || !route_idle_or_new) {
                return false;
            }
            if (out_cgnat_ip_change) *out_cgnat_ip_change = true;
            return true;
        }
        if (!has_cands && ip_shared_with_other_slot && !is_loopback_ipv4_addr(from.sin_addr.s_addr)) {
            return false;
        }

        // On loopback, once a slot's direct endpoint is established, reject spoofed ports.
        if (is_loopback_ipv4_addr(from.sin_addr.s_addr) && pb.direct_ready && pb.last_direct_rx_us != 0u) {
            const bool exact_match =
                udp::sockaddr_ipv4_equal(from, pb.direct_addr) ||
                (pb.has_ext_candidate && udp::sockaddr_ipv4_equal(from, pb.ext_candidate)) ||
                (pb.has_lan_candidate && udp::sockaddr_ipv4_equal(from, pb.lan_candidate));
            if (!exact_match) return false;
        }

        // In 3P-8P matches where multiple peers share an IP without a pairwise direct token,
        // enforce exact (ip, port) match for ALL packet types (including kPunch/kPunchAck/kPathProbe)
        // so a same-NAT peer cannot spoof another slot or hijack direct_addr before/after direct_ready.
        (void)is_data;
        if (cfg.num_players >= 3 && ip_shared_with_other_slot && !used_unique_token) {
            if (pb.direct_ready && pb.last_direct_rx_us != 0u) {
                if (!udp::sockaddr_ipv4_equal(from, pb.direct_addr)) return false;
            } else if (has_cands) {
                const bool exact_cand =
                    (pb.has_ext_candidate && pb.ext_candidate.sin_port != 0u &&
                     udp::sockaddr_ipv4_equal(from, pb.ext_candidate)) ||
                    (pb.has_lan_candidate && pb.lan_candidate.sin_port != 0u &&
                     udp::sockaddr_ipv4_equal(from, pb.lan_candidate));
                const bool has_port = (pb.has_ext_candidate && pb.ext_candidate.sin_port != 0u) ||
                                      (pb.has_lan_candidate && pb.lan_candidate.sin_port != 0u);
                if (has_port && !exact_cand) return false;
            }
        }
        return true;
    }

    bool sender_matches_slot_v6_locked(int claimed_slot,
                                       const sockaddr_in6& from6,
                                       bool is_data,
                                       uint64_t now_us,
                                       bool used_unique_token) const {
        if (claimed_slot < 0 || claimed_slot >= cfg.num_players || claimed_slot == cfg.local_slot) {
            return false;
        }
        const PeerBridge& pb = peers[static_cast<size_t>(claimed_slot)];
        if (!pb.active) return false;

        bool ip_shared_with_other_slot = false;
        for (int o = 0; o < cfg.num_players; ++o) {
            if (o == cfg.local_slot || o == claimed_slot) continue;
            const PeerBridge& ob = peers[static_cast<size_t>(o)];
            if (!ob.active) continue;
            if (ob.last_direct6_rx_us != 0u) {
                if (sockaddr_ipv6_equal(from6, ob.direct6_addr)) return false;
                if (std::memcmp(&from6.sin6_addr, &ob.direct6_addr.sin6_addr, 16u) == 0) {
                    ip_shared_with_other_slot = true;
                }
            }
            if (ob.has_ipv6_candidate) {
                if (sockaddr_ipv6_equal(from6, ob.ipv6_candidate)) return false;
                if (std::memcmp(&from6.sin6_addr, &ob.ipv6_candidate.sin6_addr, 16u) == 0) {
                    ip_shared_with_other_slot = true;
                }
            }
        }

        const bool ip_matches_known =
            (pb.has_ipv6_candidate &&
             std::memcmp(&from6.sin6_addr, &pb.ipv6_candidate.sin6_addr, 16u) == 0) ||
            (pb.last_direct6_rx_us != 0u &&
             std::memcmp(&from6.sin6_addr, &pb.direct6_addr.sin6_addr, 16u) == 0);
        if (pb.has_ipv6_candidate && !ip_matches_known) {
            // RFC 4941 IPv6 temporary-address rotation / multi-IID acceptance: allow a different
            // lower 64-bit IID within the SAME global-unicast /64 prefix ONLY when the caller
            // already authenticated the ConnectToken, slot token is unique (2P or per-slot token),
            // source is valid global unicast not shared with another slot, and no fresh active
            // direct IPv6 route (<= 500 ms) is being hijacked mid-match.
            const auto* src_b = reinterpret_cast<const uint8_t*>(&from6.sin6_addr);
            const auto* cand_b = reinterpret_cast<const uint8_t*>(&pb.ipv6_candidate.sin6_addr);
            const bool same_slash64 = (std::memcmp(src_b, cand_b, 8u) == 0);
            const bool valid_global_v6 = !is_loopback_sockaddr6(from6) &&
                                         (src_b[0] & 0xE0u) == 0x20u; // 2000::/3 global unicast
            const uint64_t expected_tok = direct_token_for_slot_locked(claimed_slot);
            const bool slot_tok_unique = (cfg.num_players == 2) || used_unique_token;
            const bool route_idle_or_new =
                !pb.direct6_ready || pb.last_direct6_rx_us == 0u ||
                (now_us >= pb.last_direct6_rx_us && (now_us - pb.last_direct6_rx_us) > 500'000ull);
            if (!same_slash64 || !valid_global_v6 || expected_tok == 0u ||
                ip_shared_with_other_slot || !slot_tok_unique || !route_idle_or_new) {
                return false;
            }
        }
        if (!pb.has_ipv6_candidate && ip_shared_with_other_slot && !is_loopback_sockaddr6(from6)) {
            return false;
        }
        if (is_loopback_sockaddr6(from6) && pb.direct6_ready && pb.last_direct6_rx_us != 0u) {
            const bool exact_match =
                sockaddr_ipv6_equal(from6, pb.direct6_addr) ||
                (pb.has_ipv6_candidate && sockaddr_ipv6_equal(from6, pb.ipv6_candidate));
            if (!exact_match) return false;
        }
        (void)is_data;
        if (cfg.num_players >= 3 && ip_shared_with_other_slot && !used_unique_token) {
            if (pb.direct6_ready && pb.last_direct6_rx_us != 0u) {
                if (!sockaddr_ipv6_equal(from6, pb.direct6_addr)) return false;
            } else if (pb.has_ipv6_candidate && pb.ipv6_candidate.sin6_port != 0u) {
                if (!sockaddr_ipv6_equal(from6, pb.ipv6_candidate)) return false;
            }
        }
        return true;
    }

    static void record_relayed_e2e_rtt(PeerBridge& pb, uint64_t sample_us) {
        const uint64_t clamped = std::clamp<uint64_t>(sample_us, 1ull, 5'000'000ull);
        if (pb.relayed_e2e_rtt_samples == 0u || pb.relayed_e2e_rtt_us == 0u) {
            pb.relayed_e2e_rtt_us = clamped;
        } else {
            pb.relayed_e2e_rtt_us = (3ull * pb.relayed_e2e_rtt_us + clamped + 2ull) / 4ull;
        }
        if (pb.relayed_e2e_rtt_samples < 255u) ++pb.relayed_e2e_rtt_samples;
    }

    void send_relayed_e2e_probe_locked(int dst_slot, uint8_t kind, uint64_t token_ts, uint64_t now_us) {
        if (!has_relay || active_relay_idx >= relays.size() || !relay_registered ||
            cfg.policy == RelayPolicy::kDirectOnly) {
            return;
        }
        std::array<uint8_t, kS4rpWireBytes> probe_payload{};
        encode_s4rp_probe(kind, token_ts, probe_payload);
        std::array<uint8_t, kRelayMaxDatagramBytes> wire{};
        size_t wire_len = 0u;
        if (encode_relay_data_stack(RelayMsgType::kRelayData, cfg.match_id, cfg.relay_token,
                                    static_cast<uint8_t>(cfg.local_slot), static_cast<uint8_t>(dst_slot),
                                    probe_payload.data(), probe_payload.size(), wire.data(), wire_len)) {
            send_to_relay_raw_locked(active_relay_idx, wire.data(), wire_len, true, now_us);
            relays[active_relay_idx].last_peer_data_tx_us = now_us;
        }
    }

    bool has_active_relayed_peer_locked() const {
        for (int s = 0; s < cfg.num_players; ++s) {
            if (s == cfg.local_slot) continue;
            const PeerBridge& pb = peers[static_cast<size_t>(s)];
            if (pb.active && !pb.disconnected && pb.route == RelayRouteKind::kRegionalRelay) {
                return true;
            }
        }
        return false;
    }

    bool has_v6_relay_locked() const {
        for (const auto& rs : relays) {
            if (rs.is_ipv6()) return true;
        }
        return false;
    }

    int find_relay_index_locked(const sockaddr_in& from) const {
        for (size_t i = 0u; i < relays.size(); ++i) {
            if (!relays[i].is_ipv6() && udp::sockaddr_ipv4_equal(from, relays[i].addr_v4())) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    int find_relay_index_v6_locked(const sockaddr_in6& from6) const {
        for (size_t i = 0u; i < relays.size(); ++i) {
            if (relays[i].is_ipv6() && sockaddr_ipv6_equal(from6, relays[i].addr_v6())) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    uint32_t wall_epoch_s_now_locked() const noexcept {
        if (wall_epoch_s_override != 0u) return wall_epoch_s_override;
        const std::time_t t = std::time(nullptr);
        return (t > 0) ? static_cast<uint32_t>(t) : 0u;
    }

    void arm_relay_token_expiry_locked(uint64_t issued_mono_us, uint32_t expiry_s) noexcept {
        relay_token_issued_mono_us = issued_mono_us;
        if (expiry_s == 0u) {
            relay_token_deadline_mono_us = 0u;
            return;
        }
        const uint32_t ingest_wall_s = wall_epoch_s_now_locked();
        uint64_t ttl_s = kDefaultRelayTokenTtlS;
        if (ingest_wall_s != 0u && uint64_t(expiry_s) > uint64_t(ingest_wall_s)) {
            const uint64_t delta_s = uint64_t(expiry_s) - uint64_t(ingest_wall_s);
            ttl_s = std::clamp<uint64_t>(delta_s, 60ull, kDefaultRelayTokenTtlS);
        }
        relay_token_deadline_mono_us = issued_mono_us + (ttl_s + kRelayTokenExpiryGraceS) * 1'000'000ull;
    }

    bool is_relay_token_expired_locked(uint64_t now_us) const noexcept {
        if (cfg.relay_expiry_s == 0u || relay_token_deadline_mono_us == 0u) return false;
        return now_us > relay_token_deadline_mono_us;
    }

    static uint32_t next_reg_backoff_ms(uint32_t cur_ms) noexcept {
        if (cur_ms < 200u) return 200u;
        if (cur_ms < 400u) return 400u;
        if (cur_ms < 800u) return 800u;
        if (cur_ms < 2000u) return 2000u;
        return 5000u;
    }

    void track_relay_qos_locked(const RelayEndpointState& rs) {
        if (rs.is_ipv6()) {
            qos.track_dest_v6(rs.addr_v6());
        } else {
            qos.track_dest_v4(rs.addr_v4());
        }
    }

    void send_to_relay_raw_locked(size_t idx,
                                  const uint8_t* data,
                                  size_t len,
                                  bool is_peer_tx = true,
                                  uint64_t tx_now_us = 0u) {
        if (idx >= relays.size() || !data || len == 0u) return;
        const RelayEndpointState& rs = relays[idx];
        if (rs.is_ipv6()) {
            send_ext6_raw(rs.addr_v6(), data, len, is_peer_tx, tx_now_us);
        } else {
            send_ext_raw(rs.addr_v4(), data, len, is_peer_tx, tx_now_us);
        }
    }

    bool relay_token_valid_locked(uint64_t tok, uint64_t now_us) const {
        if (tok == cfg.relay_token) return true;
        if (prev_relay_token != 0u && tok == prev_relay_token && now_us <= prev_token_grace_until_us) return true;
        return false;
    }

    void send_ext_raw(const sockaddr_in& dst,
                      const uint8_t* data,
                      size_t len,
                      bool is_peer_tx = true,
                      uint64_t tx_now_us = 0u) {
        if (ext_sock == kBadSock || !data || len == 0u) return;
        if (v4_tx_hook) {
            v4_tx_hook(dst.sin_addr.s_addr, ntohs(dst.sin_port), data, len);
        }
        if (is_peer_tx && qos.needs_tx_timestamp()) {
            qos.note_tx(tx_now_us != 0u ? tx_now_us : steady_now_us());
        }
        sendto(ext_sock, reinterpret_cast<const char*>(data), static_cast<int>(len), kSendNoSigPipeFlags,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }

    void send_ext6_raw(const sockaddr_in6& dst,
                       const uint8_t* data,
                       size_t len,
                       bool is_peer_tx = true,
                       uint64_t tx_now_us = 0u) {
        if (ext_sock6 == kBadSock || !data || len == 0u) return;
        if (is_peer_tx && qos.needs_tx_timestamp()) {
            qos.note_tx(tx_now_us != 0u ? tx_now_us : steady_now_us());
        }
        sendto(ext_sock6, reinterpret_cast<const char*>(data), static_cast<int>(len), kSendNoSigPipeFlags,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    }

    void send_register_to_relay_locked(size_t idx, uint64_t now_us) {
        if (idx >= relays.size()) return;
        if (is_relay_token_expired_locked(now_us)) {
            relays[idx].token_expired = true;
            return;
        }
        relays[idx].token_expired = false;
        RelayPacket reg{};
        reg.type = RelayMsgType::kRelayRegister;
        reg.match_id = cfg.match_id;
        reg.token = cfg.relay_token;
        reg.relay_expiry_s = cfg.relay_expiry_s;
        reg.slot = static_cast<uint8_t>(cfg.local_slot);
        reg.num_players = static_cast<uint8_t>(cfg.num_players);
        reg.flags = (cfg.policy == RelayPolicy::kRelayOnly) ? kRelayFlagPrivacyOnly : 0u;
        std::array<uint8_t, kRelayMaxDatagramBytes> tx_wire{};
        size_t tx_len = 0u;
        if (encode_relay_packet_stack(reg, tx_wire.data(), tx_len)) {
            send_to_relay_raw_locked(idx, tx_wire.data(), tx_len, /*is_peer_tx=*/false, now_us);
            ++stats.relay_register_tx_packets;
        }
        relays[idx].last_reg_tx_us = now_us;
    }

    void send_keepalive_to_relay_locked(size_t idx, uint64_t now_us) {
        if (idx >= relays.size()) return;
        RelayPacket ka{};
        ka.type = RelayMsgType::kKeepalive;
        ka.match_id = cfg.match_id;
        ka.token = cfg.relay_token;
        ka.slot = static_cast<uint8_t>(cfg.local_slot);
        ka.challenge = relays[idx].register_challenge;
        std::array<uint8_t, kRelayMaxDatagramBytes> tx_wire{};
        size_t tx_len = 0u;
        if (encode_relay_packet_stack(ka, tx_wire.data(), tx_len)) {
            send_to_relay_raw_locked(idx, tx_wire.data(), tx_len, /*is_peer_tx=*/false, now_us);
        }
        relays[idx].last_ka_tx_us = now_us;
    }

    void send_probe_to_relay_locked(size_t idx, uint64_t now_us) {
        if (idx >= relays.size()) return;
        RelayPacket ping{};
        ping.type = RelayMsgType::kProbePing;
        ping.probe_id = 0x524B0000u | (next_probe_seq++ & 0xFFFFu);
        ping.client_send_us = now_us;
        std::array<uint8_t, kRelayMaxDatagramBytes> tx_wire{};
        size_t tx_len = 0u;
        if (encode_relay_packet_stack(ping, tx_wire.data(), tx_len)) {
            relays[idx].probe_id = ping.probe_id;
            relays[idx].probe_send_us = now_us;
            send_to_relay_raw_locked(idx, tx_wire.data(), tx_len, /*is_peer_tx=*/false, now_us);
        }
    }

    void promote_relay_locked(size_t new_idx, uint64_t now_us, bool keep_peer_data_rx = false) {
        if (new_idx >= relays.size() || new_idx == active_relay_idx) return;
        active_relay_idx = new_idx;
        relays[new_idx].active_since_us = now_us;
        relays[new_idx].reg_backoff_ms = 100u;
        if (relays[new_idx].last_rx_us == 0u || now_us > relays[new_idx].last_rx_us) {
            // Give the promoted relay a fresh liveness grace window while traffic transitions.
            relays[new_idx].last_rx_us = now_us;
        }
        if (!keep_peer_data_rx) {
            relays[new_idx].last_peer_data_rx_us = 0u;
        }
        relays[new_idx].last_peer_data_tx_us = 0u;
        relay_registered = relays[new_idx].registered;
        stats.relay_registered = relay_registered;
        stats.active_relay_index = static_cast<uint32_t>(active_relay_idx);
        ++stats.relay_failovers;
        track_relay_qos_locked(relays[new_idx]);
        if (!relays[new_idx].registered) {
            send_register_to_relay_locked(new_idx, now_us);
        }
    }

    bool failover_to_backup_relay_locked(uint64_t now_us) {
        if (relays.size() < 2u) return false;
        const size_t n = relays.size();
        // Prefer an already-registered, healthy backup relay first (0-RTT seamless switch!).
        for (size_t step = 1u; step < n; ++step) {
            const size_t cand = (active_relay_idx + step) % n;
            if (relays[cand].registered && !relays[cand].dead) {
                promote_relay_locked(cand, now_us);
                return true;
            }
        }
        // Otherwise try the next non-dead backup relay.
        for (size_t step = 1u; step < n; ++step) {
            const size_t cand = (active_relay_idx + step) % n;
            if (!relays[cand].dead) {
                promote_relay_locked(cand, now_us);
                return true;
            }
        }
        // All relays were previously marked dead: clear dead flags and rotate so recovery succeeds.
        for (auto& r : relays) r.dead = false;
        promote_relay_locked((active_relay_idx + 1u) % n, now_us);
        return true;
    }

    size_t collect_poll_fds_locked(std::array<PollFd, 2 + kMaxPlayers>& fds) const {
        size_t n = 0u;
        auto push = [&](UdpSock s) {
            if (s == kBadSock || n >= fds.size()) return;
            fds[n].fd = s;
            fds[n].events = kPollReadEvent;
            fds[n].revents = 0;
            ++n;
        };
        push(ext_sock);
        push(ext_sock6);
        for (int s = 0; s < cfg.num_players; ++s) {
            if (s == cfg.local_slot) continue;
            const PeerBridge& pb = peers[static_cast<size_t>(s)];
            if (pb.active) push(pb.bridge_sock);
        }
        return n;
    }

    size_t collect_missing_bridge_poll_fds_locked(std::array<PollFd, 2 + kMaxPlayers>& fds) const {
        size_t n = 0u;
        auto push = [&](UdpSock s) {
            if (s == kBadSock || n >= fds.size()) return;
            fds[n].fd = s;
            fds[n].events = kPollReadEvent;
            fds[n].revents = 0;
            ++n;
        };
        push(ext_sock);
        push(ext_sock6);
        for (int s = 0; s < cfg.num_players; ++s) {
            if (s == cfg.local_slot) continue;
            const PeerBridge& pb = peers[static_cast<size_t>(s)];
            if (!pb.active || pb.disconnected || pb.missed_broadcast_batches >= 2u) continue;
            if (pb.route != RelayRouteKind::kRegionalRelay) continue;
            if ((bridge_batch_seen_mask & (1u << static_cast<uint32_t>(s))) != 0u) continue;
            push(pb.bridge_sock);
        }
        return n;
    }

    void deliver_to_bridge_locked(int src_slot, const uint8_t* data, size_t len) {
        if (src_slot < 0 || src_slot >= kMaxPlayers) return;
        PeerBridge& pb = peers[static_cast<size_t>(src_slot)];
        if (!pb.active || pb.bridge_sock == kBadSock) return;
        if (!transport_addr_known) {
            if (pb.early_inbound.size() < 16u) {
                pb.early_inbound.emplace_back(data, data + len);
            }
            return;
        }
        const int sent = static_cast<int>(sendto(pb.bridge_sock, reinterpret_cast<const char*>(data),
                                                 static_cast<int>(len), kSendNoSigPipeFlags,
                                                 reinterpret_cast<const sockaddr*>(&transport_addr),
                                                 sizeof(transport_addr)));
        if (sent == static_cast<int>(len)) {
            ++stats.bridge_tx_packets;
        }
    }

    void flush_early_inbound_locked() {
        if (!transport_addr_known) return;
        for (int s = 0; s < kMaxPlayers; ++s) {
            PeerBridge& pb = peers[static_cast<size_t>(s)];
            if (!pb.active || pb.bridge_sock == kBadSock) continue;
            while (!pb.early_inbound.empty()) {
                const auto& msg = pb.early_inbound.front();
                const int sent = static_cast<int>(sendto(pb.bridge_sock, reinterpret_cast<const char*>(msg.data()),
                                                         static_cast<int>(msg.size()), kSendNoSigPipeFlags,
                                                         reinterpret_cast<const sockaddr*>(&transport_addr),
                                                         sizeof(transport_addr)));
                if (sent == static_cast<int>(msg.size())) {
                    ++stats.bridge_tx_packets;
                }
                pb.early_inbound.pop_front();
            }
        }
    }

    bool allow_direct_upgrade_locked(const PeerBridge& pb, bool is_v6, uint64_t now_us) const {
        if (pb.route != RelayRouteKind::kRegionalRelay) return true;
        if (pb.last_failover_to_relay_us != 0u && cfg.direct_reupgrade_cooldown_ms > 0u &&
            now_us >= pb.last_failover_to_relay_us &&
            (now_us - pb.last_failover_to_relay_us) < uint64_t(cfg.direct_reupgrade_cooldown_ms) * 1000ull) {
            return false;
        }
        // Symmetric split-route convergence: if the peer is actively delivering kDirectData on this
        // address family within the last 250ms, upgrade immediately to match the peer's direct route
        // instead of lingering in an asymmetric direct-vs-relay split-route!
        const uint64_t dir_data_rx_us = is_v6 ? pb.last_direct6_data_rx_us : pb.last_direct_data_rx_us;
        if (dir_data_rx_us != 0u && now_us >= dir_data_rx_us && (now_us - dir_data_rx_us) <= 250'000ull) {
            return true;
        }
        if (!has_relay || active_relay_idx >= relays.size()) return true;
        const uint64_t dir_rtt_us = is_v6 ? pb.direct6_rtt_us : pb.direct_rtt_us;
        // Compare true 2-leg end-to-end relayed RTT (A <-> Relay <-> B) against 2-leg
        // direct P2P RTT (A <-> B). Never estimate 2-leg relay RTT as 2 * one_leg_us:
        // asymmetric peer distances to the relay (e.g. 15ms + 90ms) otherwise compute
        // 2 * 15ms = 30ms and trap the closer peer on relay forever!
        // When relayed_e2e_rtt_us == 0, allow direct upgrade immediately, and prefer
        // Direct P2P on ties/near-ties (dir_rtt_us <= relayed_e2e_us + margin).
        return RelayClient::should_prefer_direct_over_relay(
            dir_rtt_us, pb.relayed_e2e_rtt_us, cfg.direct_rtt_hysteresis_ms);
    }

    static void record_punch_tx(PeerBridge& pb, uint16_t attempt, uint64_t now_us) {
        const size_t idx = static_cast<size_t>(attempt & 15u);
        if (pb.punch_tx_attempt[idx] == attempt && pb.punch_tx_us[idx] != 0u) {
            return;
        }
        pb.punch_tx_attempt[idx] = attempt;
        pb.punch_tx_us[idx] = now_us;
    }

    static void record_punch_ack_rtt(PeerBridge& pb, uint16_t attempt, bool is_v6, uint64_t now_us) {
        const size_t idx = static_cast<size_t>(attempt & 15u);
        const uint64_t sent_us = pb.punch_tx_us[idx];
        if (sent_us == 0u || pb.punch_tx_attempt[idx] != attempt || now_us < sent_us) return;
        const uint64_t sample_us = std::clamp<uint64_t>(now_us - sent_us, 1ull, 5'000'000ull);
        uint64_t& smoothed = is_v6 ? pb.direct6_rtt_us : pb.direct_rtt_us;
        uint8_t& count = is_v6 ? pb.direct6_rtt_samples : pb.direct_rtt_samples;
        if (count == 0u || smoothed == 0u) {
            smoothed = sample_us;
        } else if (sample_us < smoothed) {
            // Converge quickly when direct path latency drops so mid-match Relay->Direct hot-swap is snappy.
            smoothed = (smoothed + sample_us + 1ull) / 2ull;
        } else {
            // Smooth upward jitter spikes gently so transient congestion does not distort direct RTT.
            smoothed = (3ull * smoothed + sample_us + 2ull) / 4ull;
        }
        if (count < 255u) ++count;
    }

    void update_routes_locked(uint64_t now_us) {
        const uint32_t eff_failover_quiet_ms =
            menu_load_grace ? std::max<uint32_t>(cfg.direct_failover_quiet_ms, 4000u)
                            : cfg.direct_failover_quiet_ms;
        const uint64_t direct_quiet_failover_us =
            uint64_t(std::max<uint32_t>(200u, eff_failover_quiet_ms)) * 1000ull;
        const uint64_t direct_ka_interval_us =
            std::min<uint64_t>(100'000ull, direct_quiet_failover_us / 3u);
        // Peer-driven unicast-relay failover alignment (#420):
        // A peer intentionally held on relay by RTT hysteresis still sends direct kKeepalive
        // every <= direct_ka_interval_us (100 ms). A peer that actually failed over off direct
        // due to an asymmetric blackhole stops direct kDirectData/kKeepalive and sends unicast
        // kRelayData. Align to relay after ~3.5 missed keepalives instead of waiting a second
        // full direct_failover_quiet_ms window.
        const uint64_t peer_relay_align_quiet_us =
            std::min<uint64_t>(direct_quiet_failover_us,
                               std::max<uint64_t>(250'000ull, direct_ka_interval_us * 3u + 50'000ull));
        const uint32_t post_failover_punch_delay_ms =
            std::max<uint32_t>(std::max<uint32_t>(50u, cfg.upgrade_punch_initial_ms),
                               cfg.direct_reupgrade_cooldown_ms);
        const bool direct_prefer_elapsed =
            (cfg.direct_prefer_ms == 0u) ||
            (now_us >= open_us && (now_us - open_us) >= uint64_t(cfg.direct_prefer_ms) * 1000ull);

        for (int s = 0; s < cfg.num_players; ++s) {
            if (s == cfg.local_slot) continue;
            PeerBridge& pb = peers[static_cast<size_t>(s)];
            if (!pb.active) continue;

            const RelayRouteKind prev_route = pb.route;

            // Give dual-stack IPv4 <-> IPv6 failover (1000 ms) first shot before direct-to-relay failover (1500 ms).
            if (cfg.policy != RelayPolicy::kRelayOnly && ext_sock6 != kBadSock &&
                pb.has_ipv6_candidate && (pb.direct_ready || pb.direct6_ready)) {
                if (pb.path_state.update(now_us, pb.direct6_ready)) {
                    ++stats.ipv6_path_switches;
                }
            }

            // Fail over to warm regional relay if direct path goes silent > direct_failover_quiet_ms,
            // or if the peer already failed over and is streaming unicast kRelayData while every
            // ready direct family has gone silent > peer_relay_align_quiet_us.
            if (cfg.policy == RelayPolicy::kAuto && has_relay && relay_registered) {
                const bool fresh_unicast_relay_rx =
                    pb.last_unicast_relay_data_rx_us != 0u &&
                    now_us >= pb.last_unicast_relay_data_rx_us &&
                    (now_us - pb.last_unicast_relay_data_rx_us) <= peer_relay_align_quiet_us;
                const bool v4_peer_relayed_quiet =
                    fresh_unicast_relay_rx &&
                    pb.last_direct_rx_us != 0u &&
                    pb.last_unicast_relay_data_rx_us > pb.last_direct_rx_us &&
                    now_us > pb.last_direct_rx_us &&
                    (now_us - pb.last_direct_rx_us) > peer_relay_align_quiet_us;
                const bool v6_peer_relayed_quiet =
                    fresh_unicast_relay_rx &&
                    pb.last_direct6_rx_us != 0u &&
                    pb.last_unicast_relay_data_rx_us > pb.last_direct6_rx_us &&
                    now_us > pb.last_direct6_rx_us &&
                    (now_us - pb.last_direct6_rx_us) > peer_relay_align_quiet_us;
                const bool all_ready_direct_peer_relayed_quiet =
                    (!pb.direct_ready || v4_peer_relayed_quiet) &&
                    (!pb.direct6_ready || v6_peer_relayed_quiet);

                const bool v4_blackout_quiet =
                    pb.direct_ready && pb.last_direct_rx_us != 0u && now_us > pb.last_direct_rx_us &&
                    ((now_us - pb.last_direct_rx_us) > direct_quiet_failover_us ||
                     (all_ready_direct_peer_relayed_quiet && v4_peer_relayed_quiet));
                const bool v6_blackout_quiet =
                    pb.direct6_ready && pb.last_direct6_rx_us != 0u && now_us > pb.last_direct6_rx_us &&
                    ((now_us - pb.last_direct6_rx_us) > direct_quiet_failover_us ||
                     (all_ready_direct_peer_relayed_quiet && v6_peer_relayed_quiet));

                if (v4_blackout_quiet) {
                    pb.direct_ready = false;
                    pb.seen_peer_punch_ack = false;
                    pb.direct_rx_consec = 0u;
                    pb.direct_rtt_us = 0u;
                    pb.direct_rtt_samples = 0u;
                    pb.happy_eyeballs.v4_ready = false;
                    pb.bg_ttl2_reopen_pending = true;
                    if (!pb.direct6_ready) {
                        pb.last_failover_to_relay_us = now_us;
                        pb.bg_punch_interval_ms = std::max<uint32_t>(50u, cfg.upgrade_punch_initial_ms);
                        pb.next_bg_punch_us = now_us + uint64_t(post_failover_punch_delay_ms) * 1000ull;
                        // Re-register active relay slot immediately before forwarding begins so an
                        // idle standby session evicted on the relay server recovers cleanly.
                        send_register_to_relay_locked(active_relay_idx, now_us);
                    }
                }
                if (v6_blackout_quiet) {
                    pb.direct6_ready = false;
                    pb.seen_peer_punch6_ack = false;
                    pb.direct6_rx_consec = 0u;
                    pb.direct6_rtt_us = 0u;
                    pb.direct6_rtt_samples = 0u;
                    pb.happy_eyeballs.v6_ready = false;
                    pb.path_state.via6 = false;
                    if (!pb.direct_ready) {
                        pb.last_failover_to_relay_us = now_us;
                        pb.bg_punch_interval_ms = std::max<uint32_t>(50u, cfg.upgrade_punch_initial_ms);
                        pb.next_bg_punch_us = now_us + uint64_t(post_failover_punch_delay_ms) * 1000ull;
                        send_register_to_relay_locked(active_relay_idx, now_us);
                    }
                }
            }

            if (pb.direct_ready) pb.happy_eyeballs.note_v4_ready(now_us);
            if (pb.direct6_ready) pb.happy_eyeballs.note_v6_ready(now_us);

            const bool has_v4_cand = pb.has_ext_candidate || pb.has_lan_candidate;
            const bool has_v6_cand = pb.has_ipv6_candidate && ext_sock6 != kBadSock;
            const bool has_any_direct_cand = has_v4_cand || has_v6_cand;

            const DualStackWinner ds_win = pb.happy_eyeballs.select(now_us, has_v4_cand, pb.path_state.via6);

            if (cfg.policy == RelayPolicy::kRelayOnly) {
                pb.route = relay_registered ? RelayRouteKind::kRegionalRelay : RelayRouteKind::kUnconnected;
            } else if (cfg.policy == RelayPolicy::kPreferRelay) {
                if (relay_registered) pb.route = RelayRouteKind::kRegionalRelay;
                else if (ds_win == DualStackWinner::kIpv4) pb.route = RelayRouteKind::kDirectP2P;
                else if (ds_win == DualStackWinner::kIpv6) pb.route = RelayRouteKind::kDirectIPv6;
                else pb.route = RelayRouteKind::kUnconnected;
            } else if (cfg.policy == RelayPolicy::kDirectOnly) {
                if (ds_win == DualStackWinner::kIpv4) {
                    pb.route = RelayRouteKind::kDirectP2P;
                } else if (ds_win == DualStackWinner::kIpv6) {
                    pb.path_state.via6 = true;
                    pb.route = RelayRouteKind::kDirectIPv6;
                } else {
                    pb.route = RelayRouteKind::kUnconnected;
                }
            } else {
                // kAuto: RFC 8305 Happy Eyeballs within direct_prefer_ms, instant warm Regional Relay
                // fallback if direct punch has not landed, and RTT-aware hysteresis hot-swap to Direct P2P.
                if (ds_win == DualStackWinner::kIpv4 && allow_direct_upgrade_locked(pb, false, now_us)) {
                    pb.route = RelayRouteKind::kDirectP2P;
                } else if (ds_win == DualStackWinner::kIpv6 && allow_direct_upgrade_locked(pb, true, now_us)) {
                    pb.path_state.via6 = true;
                    pb.route = RelayRouteKind::kDirectIPv6;
                } else if (pb.direct6_ready && direct_prefer_elapsed &&
                           allow_direct_upgrade_locked(pb, true, now_us)) {
                    pb.path_state.via6 = true;
                    pb.route = RelayRouteKind::kDirectIPv6;
                } else if (relay_registered && (!has_any_direct_cand || direct_prefer_elapsed || pb.ever_routed_relay)) {
                    pb.route = RelayRouteKind::kRegionalRelay;
                } else {
                    pb.route = RelayRouteKind::kUnconnected;
                }
            }

            if (pb.route == RelayRouteKind::kRegionalRelay) {
                pb.ever_routed_relay = true;
                if (prev_route == RelayRouteKind::kUnconnected) {
                    // Arm one clean TTL=2 + PortBlock reopen on the first mid-match upgrade attempt
                    // when initial direct punching fell back to regional relay.
                    pb.bg_ttl2_reopen_pending = true;
                    if (pb.peer_port_changed) {
                        pb.bg_port_block_pending = true;
                    }
                }
            }
            if (prev_route == RelayRouteKind::kRegionalRelay &&
                (pb.route == RelayRouteKind::kDirectP2P || pb.route == RelayRouteKind::kDirectIPv6)) {
                ++stats.mid_match_direct_upgrades;
            } else if ((prev_route == RelayRouteKind::kDirectP2P || prev_route == RelayRouteKind::kDirectIPv6) &&
                       pb.route == RelayRouteKind::kRegionalRelay) {
                ++stats.direct_failovers_to_relay;
            }
        }
    }

    bool has_relayed_broadcast_subset_locked() const {
        if (!has_relay || !relay_registered || cfg.policy == RelayPolicy::kDirectOnly) return false;
        int relayed = 0;
        for (int s = 0; s < cfg.num_players; ++s) {
            if (s == cfg.local_slot) continue;
            const PeerBridge& pb = peers[static_cast<size_t>(s)];
            if (!pb.active || pb.disconnected) continue;
            if (pb.route == RelayRouteKind::kRegionalRelay) {
                ++relayed;
            }
        }
        return relayed >= 2;
    }

    uint32_t compute_broadcast_expected_mask_locked(int& out_count) const {
        uint32_t mask = 0u;
        int cnt = 0;
        for (int s = 0; s < cfg.num_players; ++s) {
            if (s == cfg.local_slot) continue;
            const PeerBridge& pb = peers[static_cast<size_t>(s)];
            if (!pb.active || pb.disconnected || pb.missed_broadcast_batches >= 2u) continue;
            if (pb.route != RelayRouteKind::kRegionalRelay) continue;
            mask |= (1u << static_cast<uint32_t>(s));
            ++cnt;
        }
        out_count = cnt;
        return mask;
    }

    void send_relay_broadcast_payload_locked(const uint8_t* data, size_t len, uint64_t now_us) {
        if (!has_relay || active_relay_idx >= relays.size() ||
            cfg.policy == RelayPolicy::kDirectOnly || len > kRelayMaxPayloadBytes) {
            return;
        }
        std::array<uint8_t, kRelayMaxDatagramBytes> wire{};
        size_t wire_len = 0u;
        if (encode_relay_data_stack(RelayMsgType::kRelayData, cfg.match_id, cfg.relay_token,
                                    static_cast<uint8_t>(cfg.local_slot), kRelayBroadcastSlot,
                                    data, len, wire.data(), wire_len)) {
            send_to_relay_raw_locked(active_relay_idx, wire.data(), wire_len, true, now_us);
            relays[active_relay_idx].last_peer_data_tx_us = now_us;
            ++stats.relay_tx_packets;
            ++stats.relay_broadcast_tx_packets;
        }
    }

    void send_outbound_payload_locked(int dst_slot, const uint8_t* data, size_t len, uint64_t now_us) {
        if (dst_slot < 0 || dst_slot >= kMaxPlayers || len > kRelayMaxPayloadBytes) return;
        PeerBridge& pb = peers[static_cast<size_t>(dst_slot)];
        if (!pb.active) return;

        std::array<uint8_t, kRelayMaxDatagramBytes> wire{};
        size_t wire_len = 0u;
        const uint64_t direct_tok = direct_token_for_slot_locked(dst_slot);
        if (pb.route == RelayRouteKind::kDirectIPv6 && cfg.policy != RelayPolicy::kRelayOnly &&
            ext_sock6 != kBadSock && pb.direct6_ready) {
            if (encode_relay_data_stack(RelayMsgType::kDirectData, cfg.match_id, direct_tok,
                                        static_cast<uint8_t>(cfg.local_slot), static_cast<uint8_t>(dst_slot),
                                        data, len, wire.data(), wire_len)) {
                send_ext6_raw(pb.direct6_addr, wire.data(), wire_len, true, now_us);
                ++stats.ipv6_direct_tx_packets;
            }
            return;
        }
        if (pb.route == RelayRouteKind::kDirectP2P && cfg.policy != RelayPolicy::kRelayOnly) {
            if (encode_relay_data_stack(RelayMsgType::kDirectData, cfg.match_id, direct_tok,
                                        static_cast<uint8_t>(cfg.local_slot), static_cast<uint8_t>(dst_slot),
                                        data, len, wire.data(), wire_len)) {
                send_ext_raw(pb.direct_addr, wire.data(), wire_len, true, now_us);
                ++stats.direct_tx_packets;
            }
            return;
        }
        if (has_relay && active_relay_idx < relays.size() && cfg.policy != RelayPolicy::kDirectOnly) {
            uint64_t s4nt_ping_ts = 0u;
            if (extract_s4nt_ping_pong_ts(data, len, 5u, s4nt_ping_ts)) {
                const size_t pos = static_cast<size_t>(pb.relayed_s4nt_ping_pos++ & 7u);
                pb.relayed_s4nt_ping_wire_ts[pos] = s4nt_ping_ts;
                pb.relayed_s4nt_ping_tx_us[pos] = now_us;
            }
            if (encode_relay_data_stack(RelayMsgType::kRelayData, cfg.match_id, cfg.relay_token,
                                        static_cast<uint8_t>(cfg.local_slot), static_cast<uint8_t>(dst_slot),
                                        data, len, wire.data(), wire_len)) {
                send_to_relay_raw_locked(active_relay_idx, wire.data(), wire_len, true, now_us);
                relays[active_relay_idx].last_peer_data_tx_us = now_us;
                ++stats.relay_tx_packets;
            }
        }
    }

    void flush_bridge_batch_locked(uint32_t expected_mask, int expected_count, uint64_t now_us) {
        if (bridge_batch.empty()) {
            bridge_batch_seen_mask = 0u;
            bridge_batch_deadline_us = 0u;
            return;
        }
        uint32_t missed_mask = 0u;
        const bool can_broadcast = (expected_count >= 2 && expected_mask != 0u && has_relayed_broadcast_subset_locked());
        for (size_t i = 0u; i < bridge_batch.size(); ++i) {
            if (bridge_batch[i].consumed) continue;
            const PendingBridgeMsg& m = bridge_batch[i];
            if (!can_broadcast) {
                bridge_batch[i].consumed = true;
                send_outbound_payload_locked(m.slot, m.data.data(), m.len, now_us);
                continue;
            }
            std::array<size_t, kMaxPlayers> match_idx{};
            match_idx.fill(SIZE_MAX);
            match_idx[static_cast<size_t>(m.slot)] = i;
            uint32_t matched_mask = (1u << static_cast<uint32_t>(m.slot));
            int matched_count = 1;
            for (size_t j = i + 1u; j < bridge_batch.size() && matched_mask != expected_mask; ++j) {
                if (bridge_batch[j].consumed) continue;
                const PendingBridgeMsg& o = bridge_batch[j];
                if ((matched_mask & (1u << static_cast<uint32_t>(o.slot))) != 0u) continue;
                if (o.len == m.len && (m.len == 0u || std::memcmp(o.data.data(), m.data.data(), m.len) == 0)) {
                    match_idx[static_cast<size_t>(o.slot)] = j;
                    matched_mask |= (1u << static_cast<uint32_t>(o.slot));
                    ++matched_count;
                }
            }
            if ((matched_mask & expected_mask) == expected_mask) {
                for (int s = 0; s < cfg.num_players; ++s) {
                    if (match_idx[static_cast<size_t>(s)] != SIZE_MAX) {
                        bridge_batch[match_idx[static_cast<size_t>(s)]].consumed = true;
                    }
                }
                send_relay_broadcast_payload_locked(m.data.data(), m.len, now_us);
            } else {
                if (matched_count >= 2) {
                    // Identical fanout reached >=2 peers while missing some expected slots:
                    // track silent slots so dropped peers stop triggering coalesce waits.
                    missed_mask |= (expected_mask & ~matched_mask);
                }
                bridge_batch[i].consumed = true;
                send_outbound_payload_locked(m.slot, m.data.data(), m.len, now_us);
            }
        }
        if (missed_mask != 0u) {
            for (int s = 0; s < cfg.num_players; ++s) {
                if ((missed_mask & (1u << static_cast<uint32_t>(s))) != 0u) {
                    PeerBridge& pb = peers[static_cast<size_t>(s)];
                    if (pb.missed_broadcast_batches < 100u) ++pb.missed_broadcast_batches;
                }
            }
        }
        bridge_batch.clear();
        bridge_batch_seen_mask = 0u;
        bridge_batch_deadline_us = 0u;
    }

    bool is_wan_ipv4_peer_locked(const PeerBridge& pb) const {
        if (!pb.has_ext_candidate) return false;
        const uint32_t ext_ip = pb.ext_candidate.sin_addr.s_addr;
        if (!is_valid_unicast_ipv4_addr(ext_ip) || is_loopback_ipv4_addr(ext_ip) ||
            is_rfc1918_lan_ipv4_addr(ext_ip)) {
            return false;
        }
        const uint32_t my_ext = (observed_ipv4_be != 0u) ? observed_ipv4_be : cfg.mm_observed_ipv4_be;
        if (my_ext != 0u && ext_ip == my_ext) {
            return false; // Same-NAT peer does not traverse DS-Lite AFTR to an external peer.
        }
        return true;
    }

    bool should_hold_dslite_v4_locked(const PeerBridge& pb, uint64_t now_us) const {
        if (!pb.hold_peer_first_v4 || cfg.peer_first_wait_ms == 0u) return false;
        if (!is_wan_ipv4_peer_locked(pb)) return false;
        if (pb.last_direct_rx_us != 0u || pb.direct_ready) return false;
        const uint64_t wait_us = uint64_t(cfg.peer_first_wait_ms) * 1000ull;
        return (now_us < open_us) || ((now_us - open_us) < wait_us);
    }

    bool waiting_ttl2_open_lead_locked(const PeerBridge& pb, uint64_t now_us) const {
        if (!pb.ttl2_opener_sent || pb.ttl2_opener_sent_us == 0u || cfg.open_router_lead_ms == 0u) return false;
        if (!pb.has_ext_candidate) return false;
        const uint32_t ext_ip = pb.ext_candidate.sin_addr.s_addr;
        if (is_loopback_ipv4_addr(ext_ip) || is_rfc1918_lan_ipv4_addr(ext_ip)) return false;
        const uint64_t lead_us = uint64_t(cfg.open_router_lead_ms) * 1000ull;
        return (now_us < pb.ttl2_opener_sent_us) || ((now_us - pb.ttl2_opener_sent_us) < lead_us);
    }

    bool waiting_early_port_block_locked(const PeerBridge& pb, uint64_t now_us) const {
        if (!pb.early_port_block || !pb.port_block.active() || pb.port_block.done()) return false;
        if (pb.direct_ready || pb.direct6_ready) return false;
        const uint64_t lead_us =
            uint64_t(std::max<uint32_t>(100u, cfg.open_router_lead_ms)) * 1000ull;
        return (now_us < open_us) || ((now_us - open_us) < lead_us);
    }

    bool pump_port_block_locked(PeerBridge& pb, uint64_t now_us, uint64_t part_spacing_us) {
        if (ext_sock == kBadSock || pb.direct_ready || pb.direct6_ready) return false;
        if (!pb.port_block.active() || pb.port_block.done()) return false;
        if (pb.last_port_block_part_us != 0u && now_us >= pb.last_port_block_part_us &&
            (now_us - pb.last_port_block_part_us) < part_spacing_us) {
            return false;
        }
        bool done = false;
        std::function<void(uint32_t, uint16_t)> obs;
        if (v4_tx_hook) {
            obs = [this](uint32_t dst_ip_be, uint16_t dst_port) {
                const uint8_t zero = 0u;
                v4_tx_hook(dst_ip_be, dst_port, &zero, 1u);
            };
        }
        const uint32_t sent_now = pb.port_block.send_part(static_cast<uintptr_t>(ext_sock), done, obs);
        pb.last_port_block_part_us = now_us;
        stats.port_block_packets += sent_now;
        if (done) {
            ++stats.port_block_runs;
        }
        return sent_now > 0u;
    }

    bool send_punch_to_peer_locked(int s, PeerBridge& pb, bool need_v4, bool need_v6,
                                   bool low_ports_due, bool allow_ttl2, uint64_t now_us, bool& sent_any_low_ports) {
        RelayPacket punch{};
        punch.type = RelayMsgType::kPunch;
        punch.match_id = cfg.match_id;
        punch.token = direct_token_for_slot_locked(s);
        // Backward compatibility with legacy shared-token peers: keep the unique per-slot
        // token on the first 4 punch attempts (0..3) so normal cold-NAT loss of attempt #0
        // NEVER downgrades two modern peers to shared legacy mode (which would disable 3P/4P
        // multi-IP CGNAT acceptance). After 4 unanswered attempts, probe the legacy token
        // once every 4th attempt (attempts 7, 11, 15, ...).
        if (pb.pairwise_direct_token == 0u &&
            !pb.peer_uses_unique_token && !pb.peer_uses_legacy_token &&
            !pb.direct_ready && !pb.direct6_ready &&
            s >= 0 && s < kMaxPlayers &&
            cfg.peer_connect_tokens[static_cast<size_t>(s)] != 0u &&
            cfg.connect_token != 0u &&
            cfg.peer_connect_tokens[static_cast<size_t>(s)] != cfg.connect_token &&
            pb.total_punch_attempts >= 4u &&
            (pb.total_punch_attempts % 4u) == 3u) {
            punch.token = cfg.connect_token;
        }
        punch.slot = static_cast<uint8_t>(cfg.local_slot);
        punch.dst_slot = static_cast<uint8_t>(s);
        punch.attempt = punch_attempt;
        std::array<uint8_t, kRelayMaxDatagramBytes> wire{};
        size_t wire_len = 0u;
        if (!encode_relay_packet_stack(punch, wire.data(), wire_len)) return false;

        bool sent_any = false;
        bool sent_kpunch = false;
        if (need_v4 && pb.direct_ready) {
            // Direct endpoint already proven reachable (e.g., held on relay due to RTT hysteresis):
            // send a single clean RTT probe directly without spraying extra NAT ports.
            record_punch_tx(pb, punch_attempt, now_us);
            send_ext_raw(pb.direct_addr, wire.data(), wire_len, true, now_us);
            ++stats.punch_tx_packets;
            sent_any = true;
            sent_kpunch = true;
            need_v4 = false;
        }
        if (need_v6 && pb.direct6_ready) {
            record_punch_tx(pb, punch_attempt, now_us);
            send_ext6_raw(pb.direct6_addr, wire.data(), wire_len, true, now_us);
            ++stats.punch_tx_packets;
            sent_any = true;
            sent_kpunch = true;
            need_v6 = false;
        }

        // Strict train_pass burst cap: send at most 2 IPv4 datagrams per peer per tick,
        // pacing TTL=2 opener, low-ports (1024..1031), stride-predicted, and birthday probes
        // round-robin across ticks instead of spraying up to 26 datagrams back-to-back.
        constexpr int kMaxIpv4PerTick = 2;
        int v4_sent = 0;

        bool allow_lan_punch = false;
        if (need_v4 && pb.has_lan_candidate && is_valid_unicast_ipv4_addr(pb.lan_candidate.sin_addr.s_addr)) {
            // Gate RFC1918 LAN punching so cross-router peers on different public IPs never
            // spray unrelated devices on our local LAN (BrawlOnline bug #133). Allow loopback,
            // pure-LAN peers without external IP, overlay VPNs (100.64/10 or explicit VPN CIDR),
            // and same-NAT peers.
            const uint32_t lan_ip = pb.lan_candidate.sin_addr.s_addr;
            const uint32_t my_ext = (observed_ipv4_be != 0u) ? observed_ipv4_be : cfg.mm_observed_ipv4_be;
            if (pb.allow_vpn_lan || is_loopback_ipv4_addr(lan_ip) || !pb.has_ext_candidate ||
                is_cgnat_ipv4_addr(lan_ip)) {
                allow_lan_punch = true;
            } else if (is_rfc1918_lan_ipv4_addr(lan_ip)) {
                if (my_ext != 0u) {
                    allow_lan_punch = (pb.ext_candidate.sin_addr.s_addr == my_ext);
                } else if (!has_relay) {
                    allow_lan_punch = true;
                }
            }
        }

        const bool hold_v4_dslite = need_v4 && should_hold_dslite_v4_locked(pb, now_us);
        if (need_v4 && !hold_v4_dslite && pb.has_ext_candidate &&
            is_valid_unicast_ipv4_addr(pb.ext_candidate.sin_addr.s_addr)) {
            const uint32_t ext_ip = pb.ext_candidate.sin_addr.s_addr;
            const bool is_wan_v4 = !is_loopback_ipv4_addr(ext_ip) && !is_rfc1918_lan_ipv4_addr(ext_ip);
            // Disable 1-socket random birthday spraying when a relay is available (0.006% hit
            // rate vs router flood risk); retain PunchLowPorts (1024..1031) and stride probing.
            const bool relay_available = has_relay && cfg.policy != RelayPolicy::kDirectOnly;
            const NatPunchPlan plan = build_nat_punch_plan(
                ext_ip, ntohs(pb.ext_candidate.sin_port), pb.v4_punch_attempts,
                low_ports_due, allow_ttl2 && cfg.enable_low_ttl_opener, cfg.enable_low_port_punch,
                cfg.enable_port_stride_prediction, false, pb.peer_port_stride,
                /*allow_birthday_spray=*/!relay_available);

            const bool want_ttl2 =
                (plan.send_ttl2_opener || (allow_ttl2 && cfg.enable_low_ttl_opener && is_wan_v4 && pb.bg_ttl2_reopen_pending)) &&
                !pb.ttl2_opener_sent;
            if (want_ttl2 && v4_sent < kMaxIpv4PerTick) {
                udp::send_ttl_router_opener(ext_sock, pb.ext_candidate, kRouterOpenerTtl);
                pb.ttl2_opener_sent = true;
                pb.ttl2_opener_sent_us = now_us;
                pb.bg_ttl2_reopen_pending = false;
                ++stats.ttl2_opener_packets;
                ++v4_sent;
                sent_any = true;
            }

            // BrawlOnline #739 / #1095: after sending the IP_TTL=2 router-opener on a WAN IPv4 peer
            // (or while an early retry PortBlockOpener is draining during open_router_lead_ms),
            // hold the first real kPunch and low-port probes so our router opens first.
            const bool wait_open_lead =
                (is_wan_v4 && waiting_ttl2_open_lead_locked(pb, now_us)) ||
                waiting_early_port_block_locked(pb, now_us);
            if (!wait_open_lead) {
                if (plan.send_low_ports && !plan.low_ports.empty()) {
                    pb.low_ports_remaining = plan.low_ports.size();
                    sent_any_low_ports = true;
                }
                if (v4_sent < kMaxIpv4PerTick) {
                    // Multi-IP CGNAT convergence (#109): if we already received an authenticated
                    // peer punch from a learned CGNAT address (pb.direct_addr != pb.ext_candidate)
                    // and bidirectional direct_ready has not completed yet (e.g. initial reciprocal
                    // punch lost), punch the learned direct_addr directly so CGNAT converges cleanly.
                    const bool punch_learned_cgnat =
                        !pb.direct_ready && pb.seen_peer_punch && pb.last_direct_rx_us != 0u &&
                        !udp::sockaddr_ipv4_equal(pb.direct_addr, pb.ext_candidate);
                    const sockaddr_in& primary_dst = punch_learned_cgnat ? pb.direct_addr : pb.ext_candidate;
                    record_punch_tx(pb, punch_attempt, now_us);
                    send_ext_raw(primary_dst, wire.data(), wire_len, true, now_us);
                    ++stats.punch_tx_packets;
                    ++v4_sent;
                    sent_any = true;
                    sent_kpunch = true;
                }

                // If LAN candidate is also eligible, send it on alternating ticks while staying <= 2 pkts/tick.
                if (allow_lan_punch && v4_sent < kMaxIpv4PerTick && ((pb.extra_probe_phase & 1u) == 0u ||
                    (pb.low_ports_remaining == 0u && plan.predicted_ports.empty() && plan.birthday_ports.empty()))) {
                    send_ext_raw(pb.lan_candidate, wire.data(), wire_len, true, now_us);
                    ++stats.punch_tx_packets;
                    ++v4_sent;
                    sent_any = true;
                    sent_kpunch = true;
                    allow_lan_punch = false;
                }

                // Use remaining 1-packet slot for paced extra NAT probes (low-port, stride, or birthday).
                // Pass is_peer_tx=false for blind speculative probes so closed ports never arm QoS silence unmark.
                if (v4_sent < kMaxIpv4PerTick) {
                    const bool have_low = (pb.low_ports_remaining > 0u && cfg.enable_low_port_punch && is_wan_v4);
                    const bool have_pred = !plan.predicted_ports.empty();
                    const bool have_bday = !plan.birthday_ports.empty();

                    if (have_low && (!have_pred || (pb.extra_probe_phase % 3u) == 0u)) {
                        const uint16_t lp = static_cast<uint16_t>(
                            kPunchLowPortFirst + (pb.low_port_cursor % kPunchLowPortCount));
                        pb.low_port_cursor = (pb.low_port_cursor + 1u) % kPunchLowPortCount;
                        --pb.low_ports_remaining;
                        const uint8_t zero = 0u;
                        sockaddr_in low_dst = pb.ext_candidate;
                        low_dst.sin_port = htons(lp);
                        send_ext_raw(low_dst, &zero, 1u, /*is_peer_tx=*/false, now_us);
                        ++stats.low_port_punch_packets;
                        ++v4_sent;
                        sent_any = true;
                    } else if (have_pred && (!have_bday || (pb.extra_probe_phase & 1u) == 0u)) {
                        const uint16_t pred_port = plan.predicted_ports[pb.stride_port_cursor % plan.predicted_ports.size()];
                        ++pb.stride_port_cursor;
                        sockaddr_in pred_dst = pb.ext_candidate;
                        pred_dst.sin_port = htons(pred_port);
                        send_ext_raw(pred_dst, wire.data(), wire_len, /*is_peer_tx=*/false, now_us);
                        ++stats.stride_punch_packets;
                        ++stats.punch_tx_packets;
                        ++v4_sent;
                        sent_any = true;
                    } else if (have_bday) {
                        const uint16_t bday_port = plan.birthday_ports[pb.birthday_port_cursor % plan.birthday_ports.size()];
                        ++pb.birthday_port_cursor;
                        sockaddr_in bday_dst = pb.ext_candidate;
                        bday_dst.sin_port = htons(bday_port);
                        send_ext_raw(bday_dst, wire.data(), wire_len, /*is_peer_tx=*/false, now_us);
                        ++stats.stride_punch_packets;
                        ++stats.punch_tx_packets;
                        ++v4_sent;
                        sent_any = true;
                    } else if (have_low) {
                        const uint16_t lp = static_cast<uint16_t>(
                            kPunchLowPortFirst + (pb.low_port_cursor % kPunchLowPortCount));
                        pb.low_port_cursor = (pb.low_port_cursor + 1u) % kPunchLowPortCount;
                        --pb.low_ports_remaining;
                        const uint8_t zero = 0u;
                        sockaddr_in low_dst = pb.ext_candidate;
                        low_dst.sin_port = htons(lp);
                        send_ext_raw(low_dst, &zero, 1u, /*is_peer_tx=*/false, now_us);
                        ++stats.low_port_punch_packets;
                        ++v4_sent;
                        sent_any = true;
                    }
                }
                ++pb.extra_probe_phase;
                ++pb.v4_punch_attempts;
            }
        }
        if (allow_lan_punch && !hold_v4_dslite && v4_sent < kMaxIpv4PerTick) {
            record_punch_tx(pb, punch_attempt, now_us);
            send_ext_raw(pb.lan_candidate, wire.data(), wire_len, true, now_us);
            ++stats.punch_tx_packets;
            ++v4_sent;
            sent_any = true;
            sent_kpunch = true;
        }
        if (need_v6) {
            // IPv6 bypasses DS-Lite AFTR and IPv4 TTL=2 lead completely; always punch immediately!
            record_punch_tx(pb, punch_attempt, now_us);
            send_ext6_raw(pb.ipv6_candidate, wire.data(), wire_len, true, now_us);
            ++stats.punch_tx_packets;
            sent_any = true;
            sent_kpunch = true;
        }
        if (sent_kpunch) {
            ++pb.total_punch_attempts;
        }
        return sent_any;
    }

    void note_cgnat_ip_change_locked(int slot, const PeerBridge& pb, const sockaddr_in& from) {
        if (pb.last_direct_rx_us != 0u && from.sin_addr.s_addr == pb.direct_addr.sin_addr.s_addr) {
            return;
        }
        ++stats.cgnat_ip_change_accepts;
        const std::string ext_str = pb.has_ext_candidate
                                        ? ipv4_be_to_string(pb.ext_candidate.sin_addr.s_addr)
                                        : std::string("none");
        std::fprintf(stderr,
                     "[relay] slot %d connected from %s:%u (CGNAT IP change from %s; ConnectToken matched)\n",
                     slot, ipv4_be_to_string(from.sin_addr.s_addr).c_str(),
                     static_cast<unsigned>(ntohs(from.sin_port)), ext_str.c_str());
    }

    void handle_relay_probe_pong_locked(int ridx, const RelayPacketView& pkt, uint64_t now_us) {
        if (ridx < 0 || static_cast<size_t>(ridx) >= relays.size()) return;
        RelayEndpointState& rs = relays[static_cast<size_t>(ridx)];
        if (pkt.probe_id == rs.probe_id && rs.probe_send_us != 0u &&
            pkt.client_send_us == rs.probe_send_us) {
            rs.last_rx_us = now_us;
            rs.dead = false;
            const uint64_t rtt_us = (now_us >= rs.probe_send_us) ? (now_us - rs.probe_send_us) : 0ull;
            rs.measured_rtt_us = (rs.measured_rtt_us == 0u)
                                     ? std::max<uint64_t>(1ull, rtt_us)
                                     : ((3ull * rs.measured_rtt_us + rtt_us + 2ull) / 4ull);
            rs.measured_rtt_ms =
                static_cast<uint16_t>(std::min<uint64_t>(65534ull, (rs.measured_rtt_us + 500ull) / 1000ull));
        }
    }

    void handle_relay_register_ack_locked(int ridx, const RelayPacketView& pkt, uint64_t now_us) {
        if (ridx >= 0 && pkt.slot == cfg.local_slot && pkt.status == 0u) {
            RelayEndpointState& rs = relays[static_cast<size_t>(ridx)];
            const bool first_reg = !rs.registered;
            const bool has_challenge = (pkt.challenge != 0u);
            const bool challenge_updated = (has_challenge && pkt.challenge != rs.register_challenge);
            const bool repeat_challenge_due =
                (!first_reg && has_challenge &&
                 (rs.last_ka_tx_us == 0u ||
                  (now_us >= rs.last_ka_tx_us && (now_us - rs.last_ka_tx_us) >= 50'000ull)));
            rs.registered = true;
            rs.dead = false;
            rs.token_expired = false;
            rs.reg_backoff_ms = 100u;
            rs.last_rx_us = now_us;
            rs.last_auth_rx_us = now_us;
            if (has_challenge) {
                rs.register_challenge = pkt.challenge;
            }
            // Emit an immediate authenticated kKeepalive (echoing any return-routability challenge)
            // both on initial registration AND whenever an unsolicited mid-match kRelayRegisterAck
            // rotates the challenge (e.g. after a same-/24 or /64 IP rebind).
            if (first_reg || challenge_updated || repeat_challenge_due || rs.last_ka_tx_us == 0u) {
                send_keepalive_to_relay_locked(static_cast<size_t>(ridx), now_us);
            }
            if (static_cast<size_t>(ridx) == active_relay_idx) {
                relay_registered = true;
                stats.relay_registered = true;
                if (!rs.is_ipv6()) {
                    observed_ipv4_be = pkt.observed_ipv4_be;
                    observed_port = pkt.observed_port;
                    // Record our own router's local port stride strictly for local telemetry;
                    // never feed local router stride into remote peer build_nat_punch_plan().
                    if (cfg.observed_port_stride == 0 && cfg.mm_observed_port != 0u && observed_port != 0u &&
                        observed_port != cfg.mm_observed_port) {
                        const int32_t delta =
                            static_cast<int32_t>(observed_port) - static_cast<int32_t>(cfg.mm_observed_port);
                        if (delta >= -64 && delta <= 64) {
                            cfg.observed_port_stride = delta;
                        }
                    }
                }
                if (rs.last_rtt_probe_tx_us == 0u) {
                    send_probe_to_relay_locked(static_cast<size_t>(ridx), now_us);
                    rs.last_rtt_probe_tx_us = now_us;
                }
            }
        } else if (ridx >= 0 && pkt.slot == cfg.local_slot && pkt.status != 0u) {
            // Explicit rejection from a configured relay (e.g. capacity full / auth mismatch).
            // kRelayRegisterAck carries no secret relay_token on the wire, so ONLY honor a
            // rejection while registration is actually pending for this endpoint and a
            // kRelayRegister was sent within the last 5s (preventing off-path spoofed/stale
            // mid-match teardown of an already-registered relay).
            RelayEndpointState& rs = relays[static_cast<size_t>(ridx)];
            ++stats.dropped_invalid;
            const bool reg_pending_recently =
                !rs.registered &&
                rs.last_reg_tx_us != 0u &&
                now_us >= rs.last_reg_tx_us &&
                (now_us - rs.last_reg_tx_us) <= 5'000'000ull;
            if (reg_pending_recently) {
                rs.dead = true;
                if (static_cast<size_t>(ridx) == active_relay_idx && relays.size() >= 2u) {
                    bool has_non_dead_backup = false;
                    for (size_t i = 0u; i < relays.size(); ++i) {
                        if (i != active_relay_idx && !relays[i].dead) {
                            has_non_dead_backup = true;
                            break;
                        }
                    }
                    if (has_non_dead_backup) {
                        failover_to_backup_relay_locked(now_us);
                    }
                }
            }
        } else {
            ++stats.dropped_invalid;
        }
    }

    void handle_relay_data_locked(int ridx, const RelayPacketView& pkt, uint64_t now_us) {
        if (ridx >= 0 && relay_token_valid_locked(pkt.token, now_us) &&
            (pkt.dst_slot == cfg.local_slot || pkt.dst_slot == kRelayBroadcastSlot) &&
            pkt.slot < cfg.num_players && pkt.slot != cfg.local_slot &&
            peers[static_cast<size_t>(pkt.slot)].active &&
            s4nt_sender_slot_matches(pkt.payload_ptr, pkt.payload_len, pkt.slot)) {
            RelayEndpointState& rs = relays[static_cast<size_t>(ridx)];
            PeerBridge& pb = peers[static_cast<size_t>(pkt.slot)];
            qos.note_rx(now_us);
            rs.last_rx_us = now_us;
            rs.last_auth_rx_us = now_us;
            rs.last_peer_data_rx_us = now_us;
            rs.dead = false;
            pb.last_relay_data_rx_us = now_us;

            // Intercept internal 16-byte S4RP end-to-end relayed RTT probes (not forwarded to bridge).
            uint8_t s4rp_kind = 0u;
            uint64_t s4rp_tok = 0u;
            if (decode_s4rp_probe(pkt.payload_ptr, pkt.payload_len, s4rp_kind, s4rp_tok)) {
                if (s4rp_kind == kS4rpKindPing) {
                    send_relayed_e2e_probe_locked(static_cast<int>(pkt.slot), kS4rpKindPong, s4rp_tok, now_us);
                } else if (s4rp_kind == kS4rpKindPong && pb.last_relayed_probe_token != 0u &&
                           s4rp_tok == pb.last_relayed_probe_token && now_us >= pb.last_relayed_probe_tx_us) {
                    record_relayed_e2e_rtt(pb, now_us - pb.last_relayed_probe_tx_us);
                } else if ((s4rp_kind == kS4rpKindKeyOffer || s4rp_kind == kS4rpKindKeyAck) &&
                           cfg.num_players >= 3 && s4rp_tok != 0u) {
                    if (pb.local_pair_nonce == 0u) {
                        pb.local_pair_nonce = draw_csprng_nonzero_u64(
                            cfg.connect_token ^ static_cast<uint64_t>(cfg.match_id),
                            (static_cast<uint64_t>(cfg.local_slot) << 8) | static_cast<uint64_t>(pkt.slot));
                    }
                    if (pb.remote_pair_nonce == 0u || pb.remote_pair_nonce == s4rp_tok) {
                        pb.remote_pair_nonce = s4rp_tok;
                        pb.pairwise_direct_token = derive_pairwise_token_locked(
                            static_cast<int>(pkt.slot), pb.local_pair_nonce, pb.remote_pair_nonce);
                    }
                    if (s4rp_kind == kS4rpKindKeyOffer) {
                        send_relayed_e2e_probe_locked(static_cast<int>(pkt.slot), kS4rpKindKeyAck,
                                                      pb.local_pair_nonce, now_us);
                    }
                }
                return;
            }

            // Passive S4NT kPong snooping on relayed data refines end-to-end relayed RTT with zero overhead.
            uint64_t s4nt_pong_ts = 0u;
            if (extract_s4nt_ping_pong_ts(pkt.payload_ptr, pkt.payload_len, 6u, s4nt_pong_ts)) {
                for (size_t k = 0u; k < pb.relayed_s4nt_ping_wire_ts.size(); ++k) {
                    if (pb.relayed_s4nt_ping_tx_us[k] != 0u &&
                        pb.relayed_s4nt_ping_wire_ts[k] == s4nt_pong_ts &&
                        now_us >= pb.relayed_s4nt_ping_tx_us[k]) {
                        record_relayed_e2e_rtt(pb, now_us - pb.relayed_s4nt_ping_tx_us[k]);
                        pb.relayed_s4nt_ping_tx_us[k] = 0u;
                        break;
                    }
                }
            }

            ++stats.relay_rx_packets;
            if (pkt.dst_slot == cfg.local_slot) {
                pb.last_unicast_relay_data_rx_us = now_us;
            }
            if (LoopWatch* lw = loop_watch.load(std::memory_order_acquire)) {
                lw->record_net_rx(now_us);
            }
            {
                int disc_slot = -1;
                if (extract_s4nt_disconnect_slot(pkt.payload_ptr, pkt.payload_len, pkt.slot, disc_slot)) {
                    if (disc_slot >= 0 && disc_slot < cfg.num_players && disc_slot != cfg.local_slot) {
                        peers[static_cast<size_t>(disc_slot)].disconnected = true;
                    }
                    if (disc_slot != static_cast<int>(pkt.slot)) {
                        pb.disconnected = false;
                    }
                } else {
                    pb.disconnected = false;
                }
            }

            // In mixed-route 3P-8P matches where a peer already has a healthy fresh direct path,
            // suppress redundant 0xFF broadcast echoes from that peer while keeping instant fallback.
            bool skip_redundant_bcast = false;
            if (pkt.dst_slot == kRelayBroadcastSlot) {
                const bool fresh_v4 = (pb.route == RelayRouteKind::kDirectP2P) && pb.direct_ready &&
                                      pb.last_direct_rx_us != 0u && now_us >= pb.last_direct_rx_us &&
                                      (now_us - pb.last_direct_rx_us) < 250'000ull;
                const bool fresh_v6 = (pb.route == RelayRouteKind::kDirectIPv6) && pb.direct6_ready &&
                                      pb.last_direct6_rx_us != 0u && now_us >= pb.last_direct6_rx_us &&
                                      (now_us - pb.last_direct6_rx_us) < 250'000ull;
                skip_redundant_bcast = fresh_v4 || fresh_v6;
            }
            if (!skip_redundant_bcast) {
                deliver_to_bridge_locked(static_cast<int>(pkt.slot), pkt.payload_ptr, pkt.payload_len);
            }

            // Peer-driven fast failover alignment: track peer data RX separately from
            // relay control acks (kProbePong / kRelayRegisterAck) so an asymmetric
            // partition where Relay 0 still answers our pings cannot block failover!
            if (static_cast<size_t>(ridx) != active_relay_idx && relays.size() >= 2u) {
                const RelayEndpointState& cur = relays[active_relay_idx];
                const uint64_t half_quiet_us =
                    uint64_t(std::max<uint32_t>(250u, cfg.relay_failover_quiet_ms)) * 500ull;
                const uint64_t cur_data_ref_us =
                    (cur.last_peer_data_rx_us != 0u) ? cur.last_peer_data_rx_us : cur.active_since_us;
                const bool cur_data_silent =
                    !cur.registered ||
                    (cur_data_ref_us != 0u && now_us >= cur_data_ref_us &&
                     (now_us - cur_data_ref_us) >= half_quiet_us);
                if (cur_data_silent && rs.registered) {
                    promote_relay_locked(static_cast<size_t>(ridx), now_us, /*keep_peer_data_rx=*/true);
                }
            }
        } else {
            ++stats.dropped_invalid;
        }
    }

    void process_inbound_v4_datagram_locked(const uint8_t* data,
                                            size_t len,
                                            const sockaddr_in& from,
                                            uint64_t now_us,
                                            std::array<uint8_t, kRelayMaxDatagramBytes>& tx_wire,
                                            size_t& tx_len) {
        if (!data || len == 0u) return;

        // Ignore 1-byte router-opener / low-port pinhole packets without counting as invalid spam.
        if (len == 1u && data[0] == 0u) return;

        RelayPacketView pkt{};
        if (!decode_relay_packet_view(data, len, pkt)) {
            ++stats.dropped_invalid;
            return;
        }

        if (pkt.type == RelayMsgType::kProbePong) {
            handle_relay_probe_pong_locked(find_relay_index_locked(from), pkt, now_us);
            return;
        }

        if (pkt.match_id != cfg.match_id) {
            ++stats.dropped_invalid;
            return;
        }

        switch (pkt.type) {
        case RelayMsgType::kRelayRegisterAck: {
            handle_relay_register_ack_locked(find_relay_index_locked(from), pkt, now_us);
            break;
        }

        case RelayMsgType::kPunch: {
            if (cfg.policy == RelayPolicy::kRelayOnly) {
                ++stats.dropped_invalid;
                break;
            }
            bool cgnat_ip_change = false;
            bool used_unique_tok = false;
            bool used_legacy_tok = false;
            if (pkt.dst_slot == cfg.local_slot &&
                pkt.slot < cfg.num_players && pkt.slot != cfg.local_slot &&
                direct_token_matches_slot_locked(static_cast<int>(pkt.slot), pkt.token, used_unique_tok, used_legacy_tok) &&
                sender_matches_slot_v4_locked(static_cast<int>(pkt.slot), from, false, now_us, used_unique_tok, &cgnat_ip_change)) {
                PeerBridge& pb = peers[static_cast<size_t>(pkt.slot)];
                if (pb.active) {
                    note_peer_token_mode_locked(static_cast<int>(pkt.slot), used_unique_tok, used_legacy_tok, pkt.token);
                    const uint64_t slot_tok = direct_token_for_slot_locked(static_cast<int>(pkt.slot));
                    ++stats.punch_rx_packets;
                    pb.seen_peer_punch = true;
                    // One-way kPunch while direct_ready is already true proves only peer->local
                    // reachability (e.g. a peer probing for re-upgrade after local->peer blackholed).
                    // Never let it refresh last_direct_rx_us / path_state / qos and mask a dead reverse
                    // path (#420); always reply kPunchAck so healthy bidirectional peers upgrade.
                    if (should_update_direct_addr(pb, from, now_us)) {
                        if (cgnat_ip_change) note_cgnat_ip_change_locked(static_cast<int>(pkt.slot), pb, from);
                        if (!pb.direct_ready || cgnat_ip_change) {
                            pb.direct_addr = from;
                            qos.track_dest_v4(from);
                        }
                        if (!pb.direct_ready) {
                            pb.last_direct_rx_us = now_us;
                        }
                    }
                    if (!pb.direct_ready) {
                        qos.note_rx(now_us);
                        pb.path_state.on_rx4(now_us);
                        if (pb.seen_peer_punch_ack) pb.direct_ready = true;
                    }
                    RelayPacket ack{};
                    ack.type = RelayMsgType::kPunchAck;
                    ack.match_id = cfg.match_id;
                    ack.token = slot_tok;
                    ack.slot = static_cast<uint8_t>(cfg.local_slot);
                    ack.dst_slot = pkt.slot;
                    ack.attempt = pkt.attempt;
                    if (encode_relay_packet_stack(ack, tx_wire.data(), tx_len)) {
                        send_ext_raw(from, tx_wire.data(), tx_len, true, now_us);
                        ++stats.punch_tx_packets;
                    }
                    // Reciprocal punch completes bidirectional verification in 1 RTT during mid-match upgrades.
                    if (!pb.direct_ready && !pb.seen_peer_punch_ack &&
                        (pb.last_recip_punch_us == 0u ||
                         (now_us >= pb.last_recip_punch_us && (now_us - pb.last_recip_punch_us) >= 50'000ull))) {
                        const uint16_t recip_attempt = punch_attempt++;
                        RelayPacket rp{};
                        rp.type = RelayMsgType::kPunch;
                        rp.match_id = cfg.match_id;
                        rp.token = slot_tok;
                        rp.slot = static_cast<uint8_t>(cfg.local_slot);
                        rp.dst_slot = pkt.slot;
                        rp.attempt = recip_attempt;
                        if (encode_relay_packet_stack(rp, tx_wire.data(), tx_len)) {
                            record_punch_tx(pb, recip_attempt, now_us);
                            send_ext_raw(from, tx_wire.data(), tx_len, true, now_us);
                            ++stats.punch_tx_packets;
                        }
                        pb.last_recip_punch_us = now_us;
                    }
                }
            } else {
                ++stats.dropped_invalid;
            }
            break;
        }

        case RelayMsgType::kPunchAck: {
            if (cfg.policy == RelayPolicy::kRelayOnly) {
                ++stats.dropped_invalid;
                break;
            }
            bool cgnat_ip_change = false;
            bool used_unique_tok = false;
            bool used_legacy_tok = false;
            if (pkt.dst_slot == cfg.local_slot &&
                pkt.slot < cfg.num_players && pkt.slot != cfg.local_slot &&
                direct_token_matches_slot_locked(static_cast<int>(pkt.slot), pkt.token, used_unique_tok, used_legacy_tok) &&
                sender_matches_slot_v4_locked(static_cast<int>(pkt.slot), from, false, now_us, used_unique_tok, &cgnat_ip_change)) {
                PeerBridge& pb = peers[static_cast<size_t>(pkt.slot)];
                if (pb.active) {
                    note_peer_token_mode_locked(static_cast<int>(pkt.slot), used_unique_tok, used_legacy_tok, pkt.token);
                    qos.note_rx(now_us);
                    ++stats.punch_rx_packets;
                    pb.seen_peer_punch_ack = true;
                    record_punch_ack_rtt(pb, pkt.attempt, false, now_us);
                    if (should_update_direct_addr(pb, from, now_us)) {
                        if (cgnat_ip_change) note_cgnat_ip_change_locked(static_cast<int>(pkt.slot), pb, from);
                        pb.direct_addr = from;
                        pb.last_direct_rx_us = now_us;
                        qos.track_dest_v4(from);
                    }
                    pb.direct_ready = true;
                    pb.path_state.on_rx4(now_us);
                }
            } else {
                ++stats.dropped_invalid;
            }
            break;
        }

        case RelayMsgType::kPathProbe: {
            if (cfg.policy == RelayPolicy::kRelayOnly) {
                ++stats.dropped_invalid;
                break;
            }
            bool cgnat_ip_change = false;
            bool used_unique_tok = false;
            bool used_legacy_tok = false;
            if (pkt.dst_slot == cfg.local_slot &&
                pkt.slot < cfg.num_players && pkt.slot != cfg.local_slot &&
                direct_token_matches_slot_locked(static_cast<int>(pkt.slot), pkt.token, used_unique_tok, used_legacy_tok) &&
                sender_matches_slot_v4_locked(static_cast<int>(pkt.slot), from, false, now_us, used_unique_tok, &cgnat_ip_change)) {
                PeerBridge& pb = peers[static_cast<size_t>(pkt.slot)];
                if (pb.active) {
                    note_peer_token_mode_locked(static_cast<int>(pkt.slot), used_unique_tok, used_legacy_tok, pkt.token);
                    qos.note_rx(now_us);
                    if (should_update_direct_addr(pb, from, now_us)) {
                        if (cgnat_ip_change) note_cgnat_ip_change_locked(static_cast<int>(pkt.slot), pb, from);
                        pb.direct_addr = from;
                        pb.last_direct_rx_us = now_us;
                        qos.track_dest_v4(from);
                    }
                    ++pb.direct_rx_consec;
                    if (pb.seen_peer_punch_ack || pb.direct_rx_consec >= 2u || (pkt.flags & 1u) != 0u) {
                        pb.direct_ready = true;
                    }
                    pb.path_state.on_rx4(now_us);
                    pb.path_state.on_path_note((pkt.flags & 1u) != 0u, (pkt.flags & 2u) != 0u, now_us);
                    if (pb.path_state.update(now_us, pb.direct6_ready)) {
                        ++stats.ipv6_path_switches;
                    }
                }
            } else {
                ++stats.dropped_invalid;
            }
            break;
        }

        case RelayMsgType::kDirectData: {
            if (cfg.policy == RelayPolicy::kRelayOnly) {
                ++stats.dropped_invalid;
                break;
            }
            bool cgnat_ip_change = false;
            bool used_unique_tok = false;
            bool used_legacy_tok = false;
            if (pkt.dst_slot == cfg.local_slot &&
                pkt.slot < cfg.num_players && pkt.slot != cfg.local_slot &&
                direct_token_matches_slot_locked(static_cast<int>(pkt.slot), pkt.token, used_unique_tok, used_legacy_tok) &&
                sender_matches_slot_v4_locked(static_cast<int>(pkt.slot), from, true, now_us, used_unique_tok, &cgnat_ip_change) &&
                s4nt_sender_slot_matches(pkt.payload_ptr, pkt.payload_len, pkt.slot)) {
                PeerBridge& pb = peers[static_cast<size_t>(pkt.slot)];
                if (pb.active) {
                    note_peer_token_mode_locked(static_cast<int>(pkt.slot), used_unique_tok, used_legacy_tok, pkt.token);
                    qos.note_rx(now_us);
                    if (should_update_direct_addr(pb, from, now_us)) {
                        if (cgnat_ip_change) note_cgnat_ip_change_locked(static_cast<int>(pkt.slot), pb, from);
                        pb.direct_addr = from; // survive NAT port re-binding without clobbering fresh RFC1918 LAN
                        pb.last_direct_rx_us = now_us;
                        qos.track_dest_v4(from);
                    }
                    pb.last_direct_data_rx_us = now_us;
                    ++pb.direct_rx_consec;
                    if (pb.seen_peer_punch_ack || pb.direct_rx_consec >= 2u) {
                        pb.direct_ready = true;
                    }
                    pb.path_state.on_rx4(now_us);
                    ++stats.direct_rx_packets;
                    if (LoopWatch* lw = loop_watch.load(std::memory_order_acquire)) {
                        lw->record_net_rx(now_us);
                    }
                    {
                        int disc_slot = -1;
                        if (extract_s4nt_disconnect_slot(pkt.payload_ptr, pkt.payload_len, pkt.slot, disc_slot)) {
                            if (disc_slot >= 0 && disc_slot < cfg.num_players && disc_slot != cfg.local_slot) {
                                peers[static_cast<size_t>(disc_slot)].disconnected = true;
                            }
                            if (disc_slot != static_cast<int>(pkt.slot)) pb.disconnected = false;
                        } else {
                            pb.disconnected = false;
                        }
                    }
                    deliver_to_bridge_locked(static_cast<int>(pkt.slot), pkt.payload_ptr, pkt.payload_len);
                }
            } else {
                ++stats.dropped_invalid;
            }
            break;
        }

        case RelayMsgType::kKeepalive: {
            bool cgnat_ip_change = false;
            bool used_unique_tok = false;
            bool used_legacy_tok = false;
            if (cfg.policy != RelayPolicy::kRelayOnly &&
                pkt.slot < cfg.num_players && pkt.slot != cfg.local_slot &&
                direct_token_matches_slot_locked(static_cast<int>(pkt.slot), pkt.token, used_unique_tok, used_legacy_tok) &&
                sender_matches_slot_v4_locked(static_cast<int>(pkt.slot), from, true, now_us, used_unique_tok, &cgnat_ip_change)) {
                PeerBridge& pb = peers[static_cast<size_t>(pkt.slot)];
                if (pb.active && pb.direct_ready) {
                    note_peer_token_mode_locked(static_cast<int>(pkt.slot), used_unique_tok, used_legacy_tok, pkt.token);
                    qos.note_rx(now_us);
                    if (should_update_direct_addr(pb, from, now_us)) {
                        if (cgnat_ip_change) note_cgnat_ip_change_locked(static_cast<int>(pkt.slot), pb, from);
                        pb.direct_addr = from;
                        pb.last_direct_rx_us = now_us;
                        qos.track_dest_v4(from);
                    }
                    pb.path_state.on_rx4(now_us);
                }
            } else {
                ++stats.dropped_invalid;
            }
            break;
        }

        case RelayMsgType::kRelayData: {
            handle_relay_data_locked(find_relay_index_locked(from), pkt, now_us);
            break;
        }

        default:
            break;
        }
    }

    void process_inbound_v6_datagram_locked(const uint8_t* data,
                                            size_t len,
                                            const sockaddr_in6& from6,
                                            uint64_t now_us,
                                            std::array<uint8_t, kRelayMaxDatagramBytes>& tx_wire,
                                            size_t& tx_len) {
        if (!data || len == 0u) return;
        if (len == 1u && data[0] == 0u) return;

        RelayPacketView pkt{};
        if (!decode_relay_packet_view(data, len, pkt)) {
            ++stats.dropped_invalid;
            return;
        }
        if (pkt.type == RelayMsgType::kProbePong) {
            handle_relay_probe_pong_locked(find_relay_index_v6_locked(from6), pkt, now_us);
            return;
        }
        if (pkt.match_id != cfg.match_id) {
            ++stats.dropped_invalid;
            return;
        }
        if (pkt.type == RelayMsgType::kRelayRegisterAck) {
            handle_relay_register_ack_locked(find_relay_index_v6_locked(from6), pkt, now_us);
            return;
        }
        if (pkt.type == RelayMsgType::kRelayData) {
            handle_relay_data_locked(find_relay_index_v6_locked(from6), pkt, now_us);
            return;
        }
        if (cfg.policy == RelayPolicy::kRelayOnly) {
            ++stats.dropped_invalid;
            return;
        }
        if (pkt.type == RelayMsgType::kKeepalive) {
            bool used_unique6 = false;
            bool used_legacy6 = false;
            if (pkt.slot < cfg.num_players && pkt.slot != cfg.local_slot &&
                direct_token_matches_slot_locked(static_cast<int>(pkt.slot), pkt.token, used_unique6, used_legacy6) &&
                sender_matches_slot_v6_locked(static_cast<int>(pkt.slot), from6, true, now_us, used_unique6)) {
                PeerBridge& pb = peers[static_cast<size_t>(pkt.slot)];
                if (pb.active && pb.direct6_ready) {
                    note_peer_token_mode_locked(static_cast<int>(pkt.slot), used_unique6, used_legacy6, pkt.token);
                    qos.note_rx(now_us);
                    pb.direct6_addr = from6;
                    pb.last_direct6_rx_us = now_us;
                    pb.path_state.on_rx6(now_us);
                    qos.track_dest_v6(from6);
                }
            } else {
                ++stats.dropped_invalid;
            }
            return;
        }
        bool used_unique6 = false;
        bool used_legacy6 = false;
        if (pkt.dst_slot != cfg.local_slot ||
            pkt.slot >= cfg.num_players || pkt.slot == cfg.local_slot ||
            !direct_token_matches_slot_locked(static_cast<int>(pkt.slot), pkt.token, used_unique6, used_legacy6) ||
            !sender_matches_slot_v6_locked(static_cast<int>(pkt.slot), from6,
                                           pkt.type == RelayMsgType::kDirectData, now_us, used_unique6)) {
            ++stats.dropped_invalid;
            return;
        }
        PeerBridge& pb = peers[static_cast<size_t>(pkt.slot)];
        if (!pb.active) return;
        note_peer_token_mode_locked(static_cast<int>(pkt.slot), used_unique6, used_legacy6, pkt.token);
        const uint64_t slot_tok6 = direct_token_for_slot_locked(static_cast<int>(pkt.slot));

        switch (pkt.type) {
        case RelayMsgType::kPunch: {
            ++stats.punch_rx_packets;
            pb.seen_peer_punch6 = true;
            if (!pb.direct6_ready) {
                qos.note_rx(now_us);
                pb.direct6_addr = from6;
                pb.last_direct6_rx_us = now_us;
                pb.path_state.on_rx6(now_us);
                qos.track_dest_v6(from6);
                if (pb.seen_peer_punch6_ack) pb.direct6_ready = true;
            }
            RelayPacket ack{};
            ack.type = RelayMsgType::kPunchAck;
            ack.match_id = cfg.match_id;
            ack.token = slot_tok6;
            ack.slot = static_cast<uint8_t>(cfg.local_slot);
            ack.dst_slot = pkt.slot;
            ack.attempt = pkt.attempt;
            if (encode_relay_packet_stack(ack, tx_wire.data(), tx_len)) {
                send_ext6_raw(from6, tx_wire.data(), tx_len, true, now_us);
                ++stats.punch_tx_packets;
            }
            if (!pb.direct6_ready && !pb.seen_peer_punch6_ack &&
                (pb.last_recip_punch6_us == 0u ||
                 (now_us >= pb.last_recip_punch6_us && (now_us - pb.last_recip_punch6_us) >= 50'000ull))) {
                const uint16_t recip_attempt = punch_attempt++;
                RelayPacket rp{};
                rp.type = RelayMsgType::kPunch;
                rp.match_id = cfg.match_id;
                rp.token = slot_tok6;
                rp.slot = static_cast<uint8_t>(cfg.local_slot);
                rp.dst_slot = pkt.slot;
                rp.attempt = recip_attempt;
                if (encode_relay_packet_stack(rp, tx_wire.data(), tx_len)) {
                    record_punch_tx(pb, recip_attempt, now_us);
                    send_ext6_raw(from6, tx_wire.data(), tx_len, true, now_us);
                    ++stats.punch_tx_packets;
                }
                pb.last_recip_punch6_us = now_us;
            }
            break;
        }
        case RelayMsgType::kPunchAck:
            qos.note_rx(now_us);
            ++stats.punch_rx_packets;
            pb.seen_peer_punch6_ack = true;
            record_punch_ack_rtt(pb, pkt.attempt, true, now_us);
            pb.direct6_addr = from6;
            pb.direct6_ready = true;
            pb.last_direct6_rx_us = now_us;
            pb.path_state.on_rx6(now_us);
            qos.track_dest_v6(from6);
            break;
        case RelayMsgType::kPathProbe:
            qos.note_rx(now_us);
            pb.direct6_addr = from6;
            pb.last_direct6_rx_us = now_us;
            qos.track_dest_v6(from6);
            ++pb.direct6_rx_consec;
            if (pb.seen_peer_punch6_ack || pb.direct6_rx_consec >= 2u || (pkt.flags & 2u) != 0u) {
                pb.direct6_ready = true;
            }
            pb.path_state.on_rx6(now_us);
            pb.path_state.on_path_note((pkt.flags & 1u) != 0u, (pkt.flags & 2u) != 0u, now_us);
            if (pb.path_state.update(now_us, pb.direct6_ready)) {
                ++stats.ipv6_path_switches;
            }
            break;
        case RelayMsgType::kDirectData:
            if (!s4nt_sender_slot_matches(pkt.payload_ptr, pkt.payload_len, pkt.slot)) {
                ++stats.dropped_invalid;
                break;
            }
            qos.note_rx(now_us);
            pb.direct6_addr = from6;
            pb.last_direct6_rx_us = now_us;
            pb.last_direct6_data_rx_us = now_us;
            qos.track_dest_v6(from6);
            ++pb.direct6_rx_consec;
            if (pb.seen_peer_punch6_ack || pb.direct6_rx_consec >= 2u) {
                pb.direct6_ready = true;
            }
            pb.path_state.on_rx6(now_us);
            ++stats.ipv6_direct_rx_packets;
            if (LoopWatch* lw = loop_watch.load(std::memory_order_acquire)) {
                lw->record_net_rx(now_us);
            }
            {
                int disc_slot = -1;
                if (extract_s4nt_disconnect_slot(pkt.payload_ptr, pkt.payload_len, pkt.slot, disc_slot)) {
                    if (disc_slot >= 0 && disc_slot < cfg.num_players && disc_slot != cfg.local_slot) {
                        peers[static_cast<size_t>(disc_slot)].disconnected = true;
                    }
                    if (disc_slot != static_cast<int>(pkt.slot)) pb.disconnected = false;
                } else {
                    pb.disconnected = false;
                }
            }
            deliver_to_bridge_locked(static_cast<int>(pkt.slot), pkt.payload_ptr, pkt.payload_len);
            break;
        default:
            ++stats.dropped_invalid;
            break;
        }
    }

    void poll_locked(uint64_t now_us) {
        if (!opened || ext_sock == kBadSock) return;

        // Refresh non-blocking UPnP / PCP / NAT-PMP mapping telemetry, Windows QoS silence guard,
        // and optional LoopWatch OS stall watchdog (polled every 100 ms on the I/O thread).
        stats.nat_port_mapped = nat_mapper.status().mapped;
        qos.check_unmark(now_us);
        if (LoopWatch* lw = loop_watch.load(std::memory_order_acquire)) {
            if (last_loop_watch_poll_us == 0u ||
                (now_us >= last_loop_watch_poll_us && (now_us - last_loop_watch_poll_us) >= 100'000ull)) {
                last_loop_watch_poll_us = now_us;
                LoopStallReport report{};
                if (lw->poll_watchdog(now_us, &report)) {
                    char line[256]{};
                    if (LoopWatch::format_report(report, line, sizeof(line)) > 0u) {
                        std::fprintf(stderr, "%s\n", line);
                    }
                }
            }
        }

        std::array<uint8_t, kRelayMaxDatagramBytes> tx_wire{};
        size_t tx_len = 0u;

        // 1. Regional relay registration, backup pre-warming, and automatic failover.
        if (has_relay && !relays.empty() && cfg.policy != RelayPolicy::kDirectOnly) {
            const uint64_t quiet_us = uint64_t(std::max<uint32_t>(250u, cfg.relay_failover_quiet_ms)) * 1000ull;
            const uint64_t reg_timeout_us =
                uint64_t(std::max<uint32_t>(150u, cfg.relay_register_timeout_ms)) * 1000ull;

            // 1a. Active relay registration or liveness check + backup failover.
            {
                RelayEndpointState& active = relays[active_relay_idx];
                const bool token_expired = is_relay_token_expired_locked(now_us);
                if (token_expired) {
                    active.token_expired = true;
                }
                if (!active.registered) {
                    if (!token_expired) {
                        const uint64_t retry_us = uint64_t(std::clamp<uint32_t>(active.reg_backoff_ms, 100u, 5000u)) * 1000ull;
                        if (active.last_reg_tx_us == 0u ||
                            (now_us >= active.last_reg_tx_us && (now_us - active.last_reg_tx_us) >= retry_us)) {
                            const bool is_retry = (active.last_reg_tx_us != 0u);
                            send_register_to_relay_locked(active_relay_idx, now_us);
                            if (is_retry) {
                                active.reg_backoff_ms = next_reg_backoff_ms(active.reg_backoff_ms);
                            }
                        }
                    }
                    if (!token_expired && relays.size() >= 2u && active.active_since_us != 0u &&
                        now_us >= active.active_since_us &&
                        (now_us - active.active_since_us) >= reg_timeout_us) {
                        active.dead = true;
                        failover_to_backup_relay_locked(now_us);
                    }
                } else {
                    const bool any_relayed_peer = has_active_relayed_peer_locked();
                    // Standby (healthy direct P2P) vs active-relay liveness cadence:
                    // Standby sends lightweight kKeepalive every 15s and kProbePing every 10s,
                    // gating silence rereg at 15s instead of 400ms (eliminates >95% control storm).
                    // Active relay sends kKeepalive every 1s and kProbePing at <= (2/5)*quiet_us
                    // so healthy relays refresh last_rx_us cleanly before silence rereg at (2/3)*quiet_us.
                    const uint64_t ka_iv_us = any_relayed_peer ? 1'000'000ull : 15'000'000ull;
                    const uint64_t probe_iv_us = any_relayed_peer
                                                     ? std::min<uint64_t>(1'000'000ull, std::max<uint64_t>(100'000ull, (quiet_us * 2u) / 5u))
                                                     : 10'000'000ull;
                    if (active.last_ka_tx_us == 0u ||
                        (now_us >= active.last_ka_tx_us && (now_us - active.last_ka_tx_us) >= ka_iv_us)) {
                        send_keepalive_to_relay_locked(active_relay_idx, now_us);
                    }
                    if (active.last_rtt_probe_tx_us == 0u ||
                        (now_us >= active.last_rtt_probe_tx_us &&
                         (now_us - active.last_rtt_probe_tx_us) >= probe_iv_us)) {
                        send_probe_to_relay_locked(active_relay_idx, now_us);
                        active.last_rtt_probe_tx_us = now_us;
                    }
                    for (int s = 0; s < cfg.num_players; ++s) {
                        if (s == cfg.local_slot) continue;
                        PeerBridge& pb = peers[static_cast<size_t>(s)];
                        if (!pb.active || pb.disconnected) continue;
                        if (cfg.num_players >= 3 && !has_unique_peer_token_locked(s) && pb.remote_pair_nonce == 0u) {
                            if (pb.local_pair_nonce == 0u) {
                                pb.local_pair_nonce = draw_csprng_nonzero_u64(
                                    cfg.connect_token ^ static_cast<uint64_t>(cfg.match_id),
                                    (static_cast<uint64_t>(cfg.local_slot) << 8) | static_cast<uint64_t>(s));
                            }
                            if (pb.last_pair_key_tx_us == 0u ||
                                (now_us >= pb.last_pair_key_tx_us && (now_us - pb.last_pair_key_tx_us) >= 100'000ull)) {
                                pb.last_pair_key_tx_us = now_us;
                                send_relayed_e2e_probe_locked(s, kS4rpKindKeyOffer, pb.local_pair_nonce, now_us);
                            }
                        }
                        if (pb.route != RelayRouteKind::kRegionalRelay) continue;
                        const uint64_t e2e_probe_iv_us = (pb.relayed_e2e_rtt_samples < 2u) ? 250'000ull : 1'500'000ull;
                        if (pb.last_relayed_probe_tx_us == 0u ||
                            (now_us >= pb.last_relayed_probe_tx_us &&
                             (now_us - pb.last_relayed_probe_tx_us) >= e2e_probe_iv_us)) {
                            const uint64_t tok = (now_us != 0u) ? now_us : 1ull;
                            pb.last_relayed_probe_tx_us = now_us;
                            pb.last_relayed_probe_token = tok;
                            send_relayed_e2e_probe_locked(s, kS4rpKindPing, tok, now_us);
                        }
                    }
                    bool failed_over = false;
                    const uint64_t liveness_silence_us = any_relayed_peer ? ((quiet_us * 2u) / 3u) : 15'000'000ull;
                    const uint64_t liveness_failover_us = any_relayed_peer ? quiet_us : std::max<uint64_t>(quiet_us, 25'000'000ull);
                    const uint64_t probe_spacing_us = any_relayed_peer
                                                          ? std::max<uint64_t>(80'000ull, quiet_us / 4u)
                                                          : 10'000'000ull;
                    const auto send_liveness_rereg = [&]() {
                        if (active.last_liveness_tx_us == 0u ||
                            (now_us >= active.last_liveness_tx_us &&
                             (now_us - active.last_liveness_tx_us) >= probe_spacing_us)) {
                            if (!token_expired) {
                                send_register_to_relay_locked(active_relay_idx, now_us);
                            }
                            send_probe_to_relay_locked(active_relay_idx, now_us);
                            active.last_liveness_tx_us = now_us;
                        }
                    };

                    // Silence check: runs for BOTH single-relay (re-registers cleanly on prolonged
                    // silence instead of deadlocking) and multi-relay (proactively probes then fails over).
                    if (active.last_rx_us != 0u && now_us > active.last_rx_us) {
                        const uint64_t silence_us = now_us - active.last_rx_us;
                        if (relays.size() >= 2u && silence_us >= liveness_failover_us) {
                            active.dead = true;
                            active.registered = false;
                            failover_to_backup_relay_locked(now_us);
                            failed_over = true;
                        } else if (silence_us >= liveness_silence_us) {
                            send_liveness_rereg();
                        }
                    }

                    // Data-plane darkness check: kProbePong alone MUST NOT mask dead forwarded
                    // peer data (e.g. after same-/24 IP rebind cleared server confirmation), and
                    // stale peer_data timestamps MUST NOT falsely mark a healthy relay dead when
                    // no active peer is routed via relay.
                    if (!failed_over && any_relayed_peer) {
                        const uint64_t data_ref_us =
                            (active.last_peer_data_rx_us != 0u) ? active.last_peer_data_rx_us : active.active_since_us;
                        const bool data_tx_active =
                            (data_ref_us != 0u && active.last_peer_data_tx_us > data_ref_us && now_us > data_ref_us);
                        if (data_tx_active) {
                            const uint64_t data_silence_us = now_us - data_ref_us;
                            const bool sustained_tx = (active.last_peer_data_tx_us - data_ref_us) >= (quiet_us / 2u);
                            if (relays.size() >= 2u && active.last_peer_data_rx_us != 0u &&
                                data_silence_us >= quiet_us && sustained_tx) {
                                // Control plane (kProbePong / kRelayRegisterAck) may still be answering,
                                // but forwarded peer data is dark while we are actively transmitting.
                                active.dead = true;
                                failover_to_backup_relay_locked(now_us);
                            } else if (data_silence_us >= quiet_us / 3u) {
                                // Proactively re-register (for both single- and multi-relay) so an IP
                                // rebind or lost return-routability challenge recovers before quiet_us.
                                send_liveness_rereg();
                            }
                        }
                    }
                }
            }

            // 1b. Pre-warm backup relays so mid-match failover completes in 0 RTT.
            const bool backup_token_expired = is_relay_token_expired_locked(now_us);
            for (size_t i = 0u; i < relays.size(); ++i) {
                if (i == active_relay_idx) continue;
                RelayEndpointState& bk = relays[i];
                if (backup_token_expired) {
                    bk.token_expired = true;
                }
                if (!bk.registered) {
                    if (!backup_token_expired) {
                        const uint64_t retry_us =
                            bk.dead ? 5'000'000ull
                                    : (uint64_t(std::clamp<uint32_t>(bk.reg_backoff_ms, 250u, 5000u)) * 1000ull);
                        if (bk.last_reg_tx_us == 0u ||
                            (now_us >= bk.last_reg_tx_us && (now_us - bk.last_reg_tx_us) >= retry_us)) {
                            const bool is_retry = (bk.last_reg_tx_us != 0u);
                            send_register_to_relay_locked(i, now_us);
                            if (is_retry) {
                                bk.reg_backoff_ms = next_reg_backoff_ms(bk.reg_backoff_ms);
                            }
                        }
                    }
                } else if (bk.last_ka_tx_us == 0u ||
                           (now_us >= bk.last_ka_tx_us && (now_us - bk.last_ka_tx_us) >= 15'000'000ull)) {
                    send_keepalive_to_relay_locked(i, now_us);
                }
            }
        }

        // 2. Simultaneous multi-layer UDP hole-punching (strictly disabled in kRelayOnly IP-privacy mode):
        //    - Aggressive 60ms cadence during [0, punch_timeout_ms] (or always in kDirectOnly).
        //    - Background mid-match direct-upgrade punching (2s -> 10s backoff) for any peer on kRegionalRelay in kAuto.
        if (cfg.policy != RelayPolicy::kRelayOnly) {
            const uint32_t eff_punch_ms = RelayClient::effective_punch_timeout_ms(cfg);
            const uint64_t punch_deadline = open_us + uint64_t(eff_punch_ms) * 1000ull;
            const bool within_window = (cfg.policy == RelayPolicy::kDirectOnly) || (now_us <= punch_deadline);
            if (within_window) {
                bool have_paced_queue = false;
                bool dslite_just_released = false;
                for (int s = 0; s < cfg.num_players; ++s) {
                    if (s == cfg.local_slot) continue;
                    PeerBridge& pb = peers[static_cast<size_t>(s)];
                    if (!pb.active) continue;
                    const bool holding_dslite = should_hold_dslite_v4_locked(pb, now_us);
                    if (pb.dslite_hold_active && !holding_dslite && !pb.direct_ready) {
                        dslite_just_released = true;
                    }
                    pb.dslite_hold_active = holding_dslite;
                    if (!pb.direct_ready && !pb.direct6_ready && pb.port_block.active() && !pb.port_block.done()) {
                        if (pb.early_port_block) {
                            (void)pump_port_block_locked(pb, now_us, 10'000ull);
                            if (!pb.port_block.done()) have_paced_queue = true;
                        } else if (now_us >= open_us + uint64_t(kPortBlockAfterMs) * 1000ull) {
                            (void)pump_port_block_locked(pb, now_us, 25'000ull);
                            if (!pb.port_block.done()) have_paced_queue = true;
                        }
                    }
                    if (!pb.direct_ready && pb.has_ext_candidate &&
                        (pb.low_ports_remaining > 0u ||
                         waiting_ttl2_open_lead_locked(pb, now_us) ||
                         waiting_early_port_block_locked(pb, now_us) ||
                         (pb.v4_punch_attempts >= 2u && cfg.enable_port_stride_prediction &&
                          !is_loopback_ipv4_addr(pb.ext_candidate.sin_addr.s_addr) &&
                          !is_rfc1918_lan_ipv4_addr(pb.ext_candidate.sin_addr.s_addr)))) {
                        have_paced_queue = true;
                    }
                }
                const uint64_t punch_interval_us = have_paced_queue ? 20'000ull : 60'000ull;
                const bool interval_due =
                    (last_punch_tx_us == 0u ||
                     (now_us >= last_punch_tx_us && (now_us - last_punch_tx_us) >= punch_interval_us));
                if (interval_due || dslite_just_released) {
                    const bool low_ports_due =
                        (last_low_port_tx_us == 0u ||
                         (now_us >= last_low_port_tx_us && (now_us - last_low_port_tx_us) >= 1'000'000ull));
                    bool sent_any_low_ports = false;
                    bool sent_any_punch = false;

                    for (int s = 0; s < cfg.num_players; ++s) {
                        if (s == cfg.local_slot) continue;
                        PeerBridge& pb = peers[static_cast<size_t>(s)];
                        if (!pb.active) continue;
                        const bool need_v4 =
                            (!pb.direct_ready || pb.route == RelayRouteKind::kRegionalRelay) &&
                            (pb.has_ext_candidate || pb.has_lan_candidate);
                        const bool need_v6 =
                            interval_due &&
                            (!pb.direct6_ready || pb.route == RelayRouteKind::kRegionalRelay) &&
                            pb.has_ipv6_candidate && ext_sock6 != kBadSock;
                        if (!need_v4 && !need_v6) continue;
                        if (send_punch_to_peer_locked(s, pb, need_v4, need_v6, low_ports_due, true, now_us, sent_any_low_ports)) {
                            sent_any_punch = true;
                        }
                    }
                    if (sent_any_low_ports) last_low_port_tx_us = now_us;
                    if (sent_any_punch) {
                        ++punch_attempt;
                        last_punch_tx_us = now_us;
                    }
                }
            } else if (cfg.policy == RelayPolicy::kAuto && cfg.enable_midmatch_upgrade &&
                       !midmatch_upgrade_env_disabled()) {
                const uint32_t init_ms = std::max<uint32_t>(50u, cfg.upgrade_punch_initial_ms);
                const uint32_t max_ms = std::max<uint32_t>(init_ms, cfg.upgrade_punch_max_ms);
                bool sent_any_bg = false;
                bool sent_any_low_ports = false;
                for (int s = 0; s < cfg.num_players; ++s) {
                    if (s == cfg.local_slot) continue;
                    PeerBridge& pb = peers[static_cast<size_t>(s)];
                    if (!pb.active || pb.route != RelayRouteKind::kRegionalRelay) continue;
                    const bool need_v4 = (pb.has_ext_candidate || pb.has_lan_candidate);
                    const bool need_v6 = pb.has_ipv6_candidate && ext_sock6 != kBadSock;
                    if (!need_v4 && !need_v6) continue;
                    if (pb.next_bg_punch_us == 0u) {
                        pb.bg_punch_interval_ms = init_ms;
                        pb.next_bg_punch_us = now_us + uint64_t(pb.bg_punch_interval_ms) * 1000ull;
                        continue;
                    }
                    if (now_us >= pb.next_bg_punch_us) {
                        const bool draining_port_block = (!pb.direct_ready && !pb.direct6_ready &&
                                                          pb.port_block.active() && !pb.port_block.done());
                        if (draining_port_block) {
                            (void)pump_port_block_locked(pb, now_us, 25'000ull);
                        }
                        const bool cooldown_passed =
                            (pb.last_failover_to_relay_us == 0u) ||
                            (now_us >= pb.last_failover_to_relay_us &&
                             (now_us - pb.last_failover_to_relay_us) >=
                                 uint64_t(cfg.direct_reupgrade_cooldown_ms) * 1000ull);
                        bool bg_low_ports_due = false;
                        bool bg_allow_ttl2 = false;
                        if (pb.bg_ttl2_reopen_pending && cooldown_passed && !draining_port_block) {
                            // Prioritize fresh TTL=2 + PortBlock reopen on the first mid-match
                            // upgrade attempt instead of deferring behind stale initial low-port queues.
                            pb.low_ports_remaining = 0u;
                            pb.ttl2_opener_sent = false;
                            pb.ttl2_opener_sent_us = 0u;
                            bg_allow_ttl2 = true;
                            if (pb.bg_port_block_pending && pb.has_ext_candidate && !cfg.carrier_changed_port_dslite) {
                                pb.bg_port_block_pending = false;
                                pb.port_block.reset(pb.ext_candidate.sin_addr.s_addr,
                                                    ntohs(pb.ext_candidate.sin_port),
                                                    cfg.allow_loopback_port_block_for_test);
                                pb.last_port_block_part_us = 0u;
                                (void)pump_port_block_locked(pb, now_us, 25'000ull);
                            }
                        } else if (pb.low_ports_remaining == 0u && !draining_port_block) {
                            ++pb.bg_punch_count;
                            // Re-trigger PunchLowPorts (1024..1031) every 3rd mid-match upgrade probe
                            // (BrawlOnline #115) so CGNAT/low-port peers can hot-upgrade off SM4R.
                            bg_low_ports_due = ((pb.bg_punch_count % 3u) == 0u);
                        }
                        const bool sent = send_punch_to_peer_locked(
                            s, pb, need_v4, need_v6, bg_low_ports_due, bg_allow_ttl2, now_us, sent_any_low_ports);
                        if (sent) sent_any_bg = true;
                        if (waiting_ttl2_open_lead_locked(pb, now_us)) {
                            // Fire the follow-up real kPunch right after open_router_lead_ms (100 ms).
                            pb.next_bg_punch_us = pb.ttl2_opener_sent_us + uint64_t(cfg.open_router_lead_ms) * 1000ull;
                        } else if (!pb.direct_ready && !pb.direct6_ready && pb.port_block.active() && !pb.port_block.done()) {
                            pb.next_bg_punch_us = now_us + 25'000ull;
                        } else if (pb.low_ports_remaining > 0u) {
                            // Pace the remaining 1024..1031 low-port probes at 20 ms without accelerating backoff.
                            pb.next_bg_punch_us = now_us + 20'000ull;
                        } else {
                            // When direct path is already proven reachable and held on relay solely
                            // by RTT hysteresis, cap probe backoff strictly below direct_failover_quiet_ms
                            // (<= 1s by default) so direct_ready stays warm and transient load spikes
                            // recover to Direct P2P quickly instead of lingering on split-route relay.
                            const uint32_t quiet_cap_ms =
                                std::max<uint32_t>(500u, (std::max<uint32_t>(200u, cfg.direct_failover_quiet_ms) * 2u) / 3u);
                            const uint32_t eff_max_ms =
                                (pb.direct_ready || pb.direct6_ready) ? std::min<uint32_t>(max_ms, quiet_cap_ms) : max_ms;
                            const uint32_t next_ms =
                                (pb.bg_punch_interval_ms >= eff_max_ms / 2u) ? eff_max_ms : (pb.bg_punch_interval_ms * 2u);
                            pb.bg_punch_interval_ms = std::clamp(next_ms, init_ms, eff_max_ms);
                            pb.next_bg_punch_us = now_us + uint64_t(pb.bg_punch_interval_ms) * 1000ull;
                        }
                    }
                }
                if (sent_any_low_ports) last_low_port_tx_us = now_us;
                if (sent_any_bg) {
                    ++punch_attempt;
                    last_punch_tx_us = now_us;
                }
            }
        }

        // 2b. Mid-match dual-stack IPv4 <-> IPv6 liveness notes & failover (BrawlOnline UpdatePaths).
        if (cfg.policy != RelayPolicy::kRelayOnly && ext_sock6 != kBadSock) {
            const bool note_due = (last_path_probe_tx_us == 0u) ||
                                  (now_us >= last_path_probe_tx_us &&
                                   (now_us - last_path_probe_tx_us) >= DualStackPathState::kPathNoteIntervalUs);
            if (note_due) {
                for (int s = 0; s < cfg.num_players; ++s) {
                    if (s == cfg.local_slot) continue;
                    PeerBridge& pb = peers[static_cast<size_t>(s)];
                    if (!pb.active || !pb.has_ipv6_candidate) continue;
                    if (!pb.direct_ready && !pb.direct6_ready) continue;

                    if (pb.path_state.update(now_us, pb.direct6_ready)) {
                        ++stats.ipv6_path_switches;
                    }
                    RelayPacket probe{};
                    probe.type = RelayMsgType::kPathProbe;
                    probe.match_id = cfg.match_id;
                    probe.token = direct_token_for_slot_locked(s);
                    probe.slot = static_cast<uint8_t>(cfg.local_slot);
                    probe.dst_slot = static_cast<uint8_t>(s);
                    probe.flags = pb.path_state.local_hears_mask(now_us);
                    if (encode_relay_packet_stack(probe, tx_wire.data(), tx_len)) {
                        if (pb.direct_ready) {
                            send_ext_raw(pb.direct_addr, tx_wire.data(), tx_len, true, now_us);
                        } else if (pb.has_ext_candidate) {
                            send_ext_raw(pb.ext_candidate, tx_wire.data(), tx_len, true, now_us);
                        }
                        if (pb.direct6_ready) {
                            send_ext6_raw(pb.direct6_addr, tx_wire.data(), tx_len, true, now_us);
                        } else {
                            send_ext6_raw(pb.ipv6_candidate, tx_wire.data(), tx_len, true, now_us);
                        }
                    }
                }
                last_path_probe_tx_us = now_us;
            }
        }

        // 2c. Lightweight direct-path keepalive scaled to direct_failover_quiet_ms / 3 (capped at 100ms)
        //     so idle healthy direct links never trip blackout failover while genuinely dead NAT pinholes
        //     fail over cleanly back to warm regional relay within ~320ms.
        if (cfg.policy == RelayPolicy::kAuto && has_relay && relay_registered) {
            const uint64_t direct_quiet_failover_us =
                uint64_t(std::max<uint32_t>(200u, cfg.direct_failover_quiet_ms)) * 1000ull;
            const uint64_t direct_ka_interval_us =
                std::min<uint64_t>(100'000ull, direct_quiet_failover_us / 3u);
            for (int s = 0; s < cfg.num_players; ++s) {
                if (s == cfg.local_slot) continue;
                PeerBridge& pb = peers[static_cast<size_t>(s)];
                if (!pb.active) continue;
                // Keep direct links alive even while local route is kRegionalRelay (split-route protection)
                // so a peer on kDirectP2P/kDirectIPv6 does not falsely trip direct_failover_quiet_ms!
                const bool on_direct =
                    (pb.route == RelayRouteKind::kDirectP2P || pb.route == RelayRouteKind::kDirectIPv6);
                if (!on_direct && !pb.direct_ready && !pb.direct6_ready) continue;
                if (pb.last_direct_ka_tx_us != 0u && now_us >= pb.last_direct_ka_tx_us &&
                    (now_us - pb.last_direct_ka_tx_us) < direct_ka_interval_us) {
                    continue;
                }
                RelayPacket ka{};
                ka.type = RelayMsgType::kKeepalive;
                ka.match_id = cfg.match_id;
                ka.token = direct_token_for_slot_locked(s);
                ka.slot = static_cast<uint8_t>(cfg.local_slot);
                if (encode_relay_packet_stack(ka, tx_wire.data(), tx_len)) {
                    if (pb.route == RelayRouteKind::kDirectIPv6 && ext_sock6 != kBadSock && pb.direct6_ready) {
                        send_ext6_raw(pb.direct6_addr, tx_wire.data(), tx_len, true, now_us);
                    } else if (pb.route == RelayRouteKind::kDirectP2P && pb.direct_ready) {
                        send_ext_raw(pb.direct_addr, tx_wire.data(), tx_len, true, now_us);
                    } else {
                        if (pb.direct_ready) {
                            send_ext_raw(pb.direct_addr, tx_wire.data(), tx_len, true, now_us);
                        }
                        if (ext_sock6 != kBadSock && pb.direct6_ready) {
                            send_ext6_raw(pb.direct6_addr, tx_wire.data(), tx_len, true, now_us);
                        }
                    }
                }
                pb.last_direct_ka_tx_us = now_us;
            }
        }

        // 4. Drain external IPv4 UDP socket (zero-alloc view decode for relay control, hole-punch, and data).
        std::array<uint8_t, kRelayMaxDatagramBytes> buf{};
        for (int iter = 0; iter < 128; ++iter) {
            sockaddr_in from{};
            SockLen flen = sizeof(from);
            const int n = static_cast<int>(recvfrom(ext_sock, reinterpret_cast<char*>(buf.data()),
                                                    static_cast<int>(buf.size()), 0,
                                                    reinterpret_cast<sockaddr*>(&from), &flen));
            if (n < 0) {
                if (udp::is_connreset_err()) continue;
                break;
            }
            if (n == 0) continue;
            process_inbound_v4_datagram_locked(buf.data(), static_cast<size_t>(n), from, now_us, tx_wire, tx_len);
        }

        // 4b. Drain external IPv6 UDP socket (direct P2P IPv6 AND/OR IPv6 regional relay backup).
        if (ext_sock6 != kBadSock && (cfg.policy != RelayPolicy::kRelayOnly || has_v6_relay_locked())) {
            for (int iter = 0; iter < 128; ++iter) {
                sockaddr_in6 from6{};
                SockLen flen = sizeof(from6);
                const int n = static_cast<int>(recvfrom(ext_sock6, reinterpret_cast<char*>(buf.data()),
                                                        static_cast<int>(buf.size()), 0,
                                                        reinterpret_cast<sockaddr*>(&from6), &flen));
                if (n < 0) {
                    if (udp::is_connreset_err()) continue;
                    break;
                }
                if (n == 0) continue;
                process_inbound_v6_datagram_locked(buf.data(), static_cast<size_t>(n), from6, now_us, tx_wire, tx_len);
            }
        }

        // 4c. Refresh route state on every tick (handles Happy Eyeballs, direct_prefer_ms expiry, upgrades, and failover).
        update_routes_locked(now_us);

        // 5. Drain local per-slot UDP bridge sockets (outbound S4NT packets from RollbackTransport).
        //    In 3P-8P matches with >= 2 relayed peers (even when other peers are Direct P2P),
        //    send direct-peer packets immediately and coalesce identical relayed-peer fanout into
        //    a single dst_slot=0xFF broadcast. Unicast control packets send immediately without batching.
        int expected_count = 0;
        uint32_t expected_mask =
            (cfg.num_players >= 3 && has_relayed_broadcast_subset_locked())
                ? compute_broadcast_expected_mask_locked(expected_count)
                : 0u;

        if (expected_count >= 2 && expected_mask != 0u) {
            for (int s = 0; s < cfg.num_players; ++s) {
                if (s == cfg.local_slot) continue;
                PeerBridge& pb = peers[static_cast<size_t>(s)];
                if (!pb.active || pb.bridge_sock == kBadSock) continue;
                const bool slot_is_relayed = (pb.route == RelayRouteKind::kRegionalRelay);
                for (int iter = 0; iter < 64; ++iter) {
                    sockaddr_in from{};
                    SockLen flen = sizeof(from);
                    const int n = static_cast<int>(recvfrom(pb.bridge_sock, reinterpret_cast<char*>(buf.data()),
                                                            static_cast<int>(buf.size()), 0,
                                                            reinterpret_cast<sockaddr*>(&from), &flen));
                    if (n <= 0) break;
                    if (!transport_addr_known || transport_addr.sin_port != from.sin_port) {
                        transport_addr = from;
                        transport_addr_known = true;
                        flush_early_inbound_locked();
                    }
                    ++stats.bridge_rx_packets;
                    const size_t plen = static_cast<size_t>(n);
                    if (plen > kRelayMaxPayloadBytes) continue;

                    // Direct peers always transmit immediately without waiting for relayed 0xFF coalescing.
                    if (!slot_is_relayed) {
                        send_outbound_payload_locked(s, buf.data(), plen, now_us);
                        continue;
                    }

                    // Observe outbound kDisconnectClaim so dropped peers leave expected_mask immediately.
                    int disc_slot = -1;
                    if (extract_s4nt_disconnect_slot(buf.data(), plen, static_cast<uint8_t>(cfg.local_slot),
                                                     disc_slot) &&
                        disc_slot >= 0 && disc_slot < cfg.num_players && disc_slot != cfg.local_slot) {
                        peers[static_cast<size_t>(disc_slot)].disconnected = true;
                        expected_mask = compute_broadcast_expected_mask_locked(expected_count);
                    }

                    // Per-peer unicast control packets never match across slots: transmit immediately.
                    if (is_s4nt_unicast_packet(buf.data(), plen)) {
                        if (is_s4nt_handshake_packet(buf.data(), plen)) {
                            pb.disconnected = false;
                            pb.missed_broadcast_batches = 0u;
                        }
                        send_outbound_payload_locked(s, buf.data(), plen, now_us);
                        continue;
                    }

                    // Active broadcastable traffic to slot s clears any stale silent/disconnected exclusion.
                    if (pb.disconnected || pb.missed_broadcast_batches != 0u) {
                        pb.disconnected = false;
                        pb.missed_broadcast_batches = 0u;
                        expected_mask = compute_broadcast_expected_mask_locked(expected_count);
                    }

                    if (bridge_batch.size() < 128u) {
                        bridge_batch.emplace_back();
                        PendingBridgeMsg& msg = bridge_batch.back();
                        msg.slot = s;
                        msg.len = static_cast<uint16_t>(plen);
                        msg.consumed = false;
                        std::memcpy(msg.data.data(), buf.data(), plen);
                        bridge_batch_seen_mask |= (1u << static_cast<uint32_t>(s));
                    } else {
                        send_outbound_payload_locked(s, buf.data(), plen, now_us);
                    }
                }
            }

            if (!bridge_batch.empty()) {
                const bool complete =
                    (expected_mask != 0u) && ((bridge_batch_seen_mask & expected_mask) == expected_mask);
                const bool allow_async_coalesce =
                    running.load(std::memory_order_acquire) && expected_count >= 2 && !complete;
                if (complete || !allow_async_coalesce) {
                    flush_bridge_batch_locked(expected_mask, expected_count, now_us);
                } else {
                    if (bridge_batch_deadline_us == 0u) {
                        bridge_batch_deadline_us = now_us + 350ull;
                    }
                    if (now_us >= bridge_batch_deadline_us) {
                        flush_bridge_batch_locked(expected_mask, expected_count, now_us);
                    }
                }
            } else {
                bridge_batch_seen_mask = 0u;
                bridge_batch_deadline_us = 0u;
            }
        } else {
            if (!bridge_batch.empty()) {
                flush_bridge_batch_locked(expected_mask, expected_count, now_us);
            }
            for (int s = 0; s < cfg.num_players; ++s) {
                if (s == cfg.local_slot) continue;
                PeerBridge& pb = peers[static_cast<size_t>(s)];
                if (!pb.active || pb.bridge_sock == kBadSock) continue;
                for (int iter = 0; iter < 64; ++iter) {
                    sockaddr_in from{};
                    SockLen flen = sizeof(from);
                    const int n = static_cast<int>(recvfrom(pb.bridge_sock, reinterpret_cast<char*>(buf.data()),
                                                            static_cast<int>(buf.size()), 0,
                                                            reinterpret_cast<sockaddr*>(&from), &flen));
                    if (n <= 0) break;
                    if (!transport_addr_known || transport_addr.sin_port != from.sin_port) {
                        transport_addr = from;
                        transport_addr_known = true;
                        flush_early_inbound_locked();
                    }
                    ++stats.bridge_rx_packets;
                    send_outbound_payload_locked(s, buf.data(), static_cast<size_t>(n), now_us);
                }
            }
        }
    }

    bool all_routable_locked() const {
        if (!opened) return false;
        for (int s = 0; s < cfg.num_players; ++s) {
            if (s == cfg.local_slot) continue;
            if (!peers[static_cast<size_t>(s)].active) return false;
            if (peers[static_cast<size_t>(s)].route == RelayRouteKind::kUnconnected) return false;
        }
        return true;
    }
};

RelayClient::RelayClient() : impl_(new Impl()) {}

RelayClient::~RelayClient() {
    close();
    delete impl_;
    impl_ = nullptr;
}

bool RelayClient::open(const RelayConfig& cfg, std::string& err) {
    close();
    ensure_wsa_init();

    if (cfg.num_players < 2 || cfg.num_players > kMaxPlayers) {
        err = "invalid num_players for RelayClient";
        return false;
    }
    if (cfg.local_slot < 0 || cfg.local_slot >= cfg.num_players) {
        err = "invalid local_slot for RelayClient";
        return false;
    }
    const bool has_primary_cfg = (!cfg.relay_host.empty() && cfg.relay_port != 0u);
    if (cfg.policy == RelayPolicy::kRelayOnly && !has_primary_cfg && cfg.backup_relays.empty()) {
        err = "kRelayOnly requires a valid relay_host and relay_port";
        return false;
    }

    std::lock_guard lock(impl_->mutex);
    impl_->cfg = cfg;
    impl_->stats = RelayStats{};
    impl_->relays.clear();
    impl_->bridge_batch.clear();
    impl_->bridge_batch_seen_mask = 0u;
    impl_->bridge_batch_deadline_us = 0u;
    impl_->active_relay_idx = 0u;
    impl_->relay_registered = false;
    impl_->menu_load_grace = false;
    impl_->observed_ipv4_be = 0u;
    impl_->observed_port = 0u;
    impl_->prev_relay_token = 0u;
    impl_->prev_token_grace_until_us = 0u;
    impl_->transport_addr_known = false;
    impl_->last_punch_tx_us = 0u;
    impl_->last_low_port_tx_us = 0u;
    impl_->last_path_probe_tx_us = 0u;
    impl_->last_loop_watch_poll_us = 0u;
    impl_->punch_attempt = 0u;

    impl_->has_relay = false;
    size_t target_count = 0u;
    bool all_loopback = true;
    uint32_t first_wan_target_be = 0u;
    size_t ipv6_target_count = 0u;
    bool all_ipv6_loopback = true;

    auto add_relay_candidate = [&](const std::string& host, uint16_t port, const std::string& region,
                                   bool required) -> bool {
        if (host.empty() || port == 0u) return !required;
        const std::string clean_host = udp::strip_ipv6_brackets(host);
        const bool is_v6_literal = (clean_host.find(':') != std::string::npos);
        std::string rerr;
        if (is_v6_literal) {
            sockaddr_in6 addr6{};
            if (!resolve_ipv6(clean_host, port, addr6, rerr)) {
                if (required) {
                    err = rerr;
                    return false;
                }
                return true;
            }
            for (const auto& existing : impl_->relays) {
                if (existing.is_ipv6() && sockaddr_ipv6_equal(existing.addr_v6(), addr6)) return true;
            }
            Impl::RelayEndpointState st{};
            st.region_id = region;
            st.family = AF_INET6;
            std::memcpy(&st.addr, &addr6, sizeof(addr6));
            st.port = port;
            impl_->relays.push_back(std::move(st));
            ++ipv6_target_count;
            if (!is_loopback_sockaddr6(addr6)) all_ipv6_loopback = false;
            return true;
        }
        sockaddr_in addr{};
        if (!resolve_ipv4(host, port, addr, rerr)) {
            if (required) {
                err = rerr;
                return false;
            }
            return true;
        }
        for (const auto& existing : impl_->relays) {
            if (!existing.is_ipv6() && udp::sockaddr_ipv4_equal(existing.addr_v4(), addr)) return true;
        }
        Impl::RelayEndpointState st{};
        st.region_id = region;
        st.family = AF_INET;
        std::memcpy(&st.addr, &addr, sizeof(addr));
        st.port = port;
        impl_->relays.push_back(std::move(st));
        ++target_count;
        if (!is_loopback_ipv4_be(addr.sin_addr.s_addr)) {
            all_loopback = false;
            if (first_wan_target_be == 0u) first_wan_target_be = addr.sin_addr.s_addr;
        }
        return true;
    };

    if (has_primary_cfg) {
        if (!add_relay_candidate(cfg.relay_host, cfg.relay_port, cfg.relay_region, /*required=*/true)) {
            return false;
        }
    }
    for (const auto& bk : cfg.backup_relays) {
        add_relay_candidate(bk.host, bk.port, bk.region_id, /*required=*/false);
    }
    impl_->has_relay = !impl_->relays.empty();
    if (cfg.policy == RelayPolicy::kRelayOnly && !impl_->has_relay) {
        err = "kRelayOnly could not resolve any relay endpoint";
        return false;
    }

    for (auto& pb : impl_->peers) pb = Impl::PeerBridge{};

    // Resolve candidate peer endpoints before binding external UDP socket so loopback-only
    // targets auto-bind 127.0.0.1 / ::1 instead of 0.0.0.0 / :: (avoiding Windows Firewall prompts).
    if (cfg.policy != RelayPolicy::kRelayOnly) {
        for (const auto& target : cfg.peers) {
            if (target.slot < 0 || target.slot >= cfg.num_players || target.slot == cfg.local_slot) continue;
            auto& pb = impl_->peers[static_cast<size_t>(target.slot)];
            pb.peer_port_stride = std::clamp<int32_t>(target.peer_port_stride, -64, 64);
            pb.hold_peer_first_v4 = cfg.carrier_changed_port_dslite || target.hold_peer_first_v4;
            pb.allow_vpn_lan = target.allow_vpn_lan;
            pb.peer_port_changed = target.peer_port_changed;
            pb.early_port_block = target.peer_port_changed && target.early_port_block;
            std::string perr;
            if (!target.external_host.empty() && target.external_port != 0u) {
                pb.has_ext_candidate = resolve_ipv4(target.external_host, target.external_port, pb.ext_candidate, perr);
                if (pb.has_ext_candidate) {
                    ++target_count;
                    if (!is_loopback_ipv4_be(pb.ext_candidate.sin_addr.s_addr)) {
                        all_loopback = false;
                        if (first_wan_target_be == 0u) first_wan_target_be = pb.ext_candidate.sin_addr.s_addr;
                    }
                    // BrawlOnline #1095: arm aligned 1024-port block opener for WAN peers whose
                    // NAT changes ports (strictly skipped on loopback/LAN/same-NAT/DS-Lite/kRelayOnly).
                    const uint32_t ext_ip = pb.ext_candidate.sin_addr.s_addr;
                    const bool same_nat =
                        (cfg.mm_observed_ipv4_be != 0u && ext_ip == cfg.mm_observed_ipv4_be);
                    const bool wan_eligible =
                        cfg.allow_loopback_port_block_for_test ||
                        (!is_loopback_ipv4_addr(ext_ip) && !is_rfc1918_lan_ipv4_addr(ext_ip) && !same_nat);
                    if (pb.peer_port_changed && !cfg.carrier_changed_port_dslite && wan_eligible) {
                        pb.port_block.reset(ext_ip, target.external_port, cfg.allow_loopback_port_block_for_test);
                    } else {
                        pb.peer_port_changed = false;
                        pb.early_port_block = false;
                        pb.port_block.clear();
                    }
                }
            }
            if (!target.lan_host.empty() && target.lan_port != 0u) {
                pb.has_lan_candidate = resolve_ipv4(target.lan_host, target.lan_port, pb.lan_candidate, perr);
                if (pb.has_lan_candidate) {
                    ++target_count;
                    if (!is_loopback_ipv4_be(pb.lan_candidate.sin_addr.s_addr)) {
                        all_loopback = false;
                        if (first_wan_target_be == 0u) first_wan_target_be = pb.lan_candidate.sin_addr.s_addr;
                    }
                }
            }
            if (!target.ipv6_host.empty() && target.ipv6_port != 0u) {
                pb.has_ipv6_candidate = resolve_ipv6(target.ipv6_host, target.ipv6_port, pb.ipv6_candidate, perr);
                if (pb.has_ipv6_candidate) {
                    ++ipv6_target_count;
                    if (!is_loopback_sockaddr6(pb.ipv6_candidate)) all_ipv6_loopback = false;
                }
            }
        }
    }

    std::string effective_bind = cfg.bind_host;
    if (is_wildcard_bind_host(cfg.bind_host) && ((target_count > 0u && all_loopback) ||
                                                 (target_count == 0u && ipv6_target_count > 0u && all_ipv6_loopback))) {
        effective_bind = "127.0.0.1";
    }

    if (!create_bound_udp(effective_bind, cfg.external_port, impl_->ext_sock, impl_->ext_port, err,
                          &impl_->ext_ipv4_be, cfg.enable_qos && !all_loopback)) {
        impl_->has_relay = false;
        impl_->relays.clear();
        for (auto& pb : impl_->peers) pb = Impl::PeerBridge{};
        return false;
    }
    if (cfg.chosen_adapter.has_value() && !all_loopback) {
        (void)apply_chosen_adapter(static_cast<uintptr_t>(impl_->ext_sock), *cfg.chosen_adapter, false);
    }

    // Open optional dual-stack IPv6 socket when IPv6 peer candidates, IPv6 relays, or explicit bind_host6 exist.
    const bool has_v6_relay = impl_->has_v6_relay_locked();
    if ((cfg.policy != RelayPolicy::kRelayOnly && (ipv6_target_count > 0u || !cfg.bind_host6.empty())) ||
        has_v6_relay) {
        std::string bind6 = cfg.bind_host6;
        if (is_wildcard_bind_host6(bind6) && ipv6_target_count > 0u && all_ipv6_loopback) {
            bind6 = "::1";
        }
        std::string err6;
        if (!create_bound_udp6(bind6, cfg.external_port6, impl_->ext_sock6, impl_->ext_port6, err6,
                               cfg.enable_qos && !all_ipv6_loopback)) {
            // IPv6 is best-effort alongside IPv4 unless IPv6 is the only configured transport.
            if (target_count == 0u && ipv6_target_count > 0u) {
                close_udp_sock(impl_->ext_sock);
                impl_->ext_sock = kBadSock;
                impl_->ext_port = 0u;
                impl_->ext_ipv4_be = 0u;
                err = err6;
                return false;
            }
        } else if (cfg.chosen_adapter.has_value() && !all_ipv6_loopback) {
            (void)apply_chosen_adapter(static_cast<uintptr_t>(impl_->ext_sock6), *cfg.chosen_adapter, true);
        }
    }

    // Non-blocking 3-way parallel UPnP IGD / PCP / NAT-PMP mapping (strictly disabled on loopback & kRelayOnly).
    impl_->nat_mapper.set_chosen_adapter(cfg.chosen_adapter);
    if (cfg.enable_upnp_natpmp && !all_loopback && first_wan_target_be != 0u &&
        cfg.policy != RelayPolicy::kRelayOnly) {
        impl_->nat_mapper.map_udp_port_async(impl_->ext_port, first_wan_target_be, false);
    }

    impl_->open_us = steady_now_us();
    impl_->arm_relay_token_expiry_locked(impl_->open_us, cfg.relay_expiry_s);
    const uint64_t v4_headstart_ms = (cfg.policy == RelayPolicy::kDirectOnly)
                                         ? uint64_t(cfg.ipv4_first_ms)
                                         : uint64_t(std::min(cfg.happy_eyeballs_v4_headstart_ms, cfg.ipv4_first_ms));

    const bool has_fresh_pre_opener =
        (cfg.pre_opened_router_us != 0u && impl_->open_us >= cfg.pre_opened_router_us &&
         (impl_->open_us - cfg.pre_opened_router_us) < 2'000'000ull);
    for (int s = 0; s < cfg.num_players; ++s) {
        if (s == cfg.local_slot) continue;
        auto& pb = impl_->peers[static_cast<size_t>(s)];
        pb.active = true;
        pb.happy_eyeballs.reset(impl_->open_us, v4_headstart_ms * 1000ull);
        if (has_fresh_pre_opener && pb.has_ext_candidate && cfg.policy != RelayPolicy::kRelayOnly) {
            const uint32_t ext_ip = pb.ext_candidate.sin_addr.s_addr;
            const bool same_nat = (cfg.mm_observed_ipv4_be != 0u && ext_ip == cfg.mm_observed_ipv4_be);
            if (!is_loopback_ipv4_addr(ext_ip) && !is_rfc1918_lan_ipv4_addr(ext_ip) && !same_nat) {
                pb.ttl2_opener_sent = true;
                pb.ttl2_opener_sent_us = cfg.pre_opened_router_us;
            }
        }
        if (!create_bound_udp("127.0.0.1", 0u, pb.bridge_sock, pb.bridge_port, err)) {
            close_udp_sock(impl_->ext_sock);
            close_udp_sock(impl_->ext_sock6);
            impl_->ext_sock = kBadSock;
            impl_->ext_sock6 = kBadSock;
            impl_->ext_port = 0u;
            impl_->ext_port6 = 0u;
            impl_->ext_ipv4_be = 0u;
            impl_->ext_port_atomic.store(0u, std::memory_order_release);
            impl_->ext_ipv4_be_atomic.store(0u, std::memory_order_release);
            impl_->ext_port6_atomic.store(0u, std::memory_order_release);
            for (auto& bp : impl_->bridge_ports_atomic) bp.store(0u, std::memory_order_release);
            for (auto& other : impl_->peers) {
                close_udp_sock(other.bridge_sock);
                other = Impl::PeerBridge{};
            }
            return false;
        }
        impl_->bridge_ports_atomic[static_cast<size_t>(s)].store(pb.bridge_port, std::memory_order_release);
    }
    impl_->ext_port_atomic.store(impl_->ext_port, std::memory_order_release);
    impl_->ext_ipv4_be_atomic.store(impl_->ext_ipv4_be, std::memory_order_release);
    impl_->ext_port6_atomic.store(impl_->ext_port6, std::memory_order_release);

    if (!impl_->relays.empty()) {
        impl_->relays[0].active_since_us = impl_->open_us;
    }

    impl_->bridge_batch.clear();
    impl_->bridge_batch_seen_mask = 0u;
    impl_->bridge_batch_deadline_us = 0u;
    if (cfg.num_players >= 3) {
        impl_->bridge_batch.reserve(32u);
    }

    // Best-effort cross-OS QoS (Windows qWave Voice DSCP + MediaStreamingMode,
    // plus Win/Linux/macOS IP_TOS / IPV6_TCLASS auto-unmark guard) for WAN sockets only.
    // Tracks EVERY active/backup relay AND direct IPv4/IPv6 peer destination (#770).
    const UdpSock wan_v4_sock = (!all_loopback && impl_->ext_sock != kBadSock) ? impl_->ext_sock : kBadSock;
    const UdpSock wan_v6_sock = (!all_ipv6_loopback && impl_->ext_sock6 != kBadSock) ? impl_->ext_sock6 : kBadSock;
    if (cfg.enable_qos && (wan_v4_sock != kBadSock || wan_v6_sock != kBadSock)) {
        impl_->qos.enable_for_wan(wan_v4_sock, wan_v6_sock, impl_->open_us);
        for (const auto& rs : impl_->relays) {
            impl_->track_relay_qos_locked(rs);
        }
        if (cfg.policy != RelayPolicy::kRelayOnly) {
            for (int s = 0; s < cfg.num_players; ++s) {
                if (s == cfg.local_slot) continue;
                const auto& pb = impl_->peers[static_cast<size_t>(s)];
                if (pb.has_ext_candidate) impl_->qos.track_dest_v4(pb.ext_candidate);
                if (pb.has_lan_candidate) impl_->qos.track_dest_v4(pb.lan_candidate);
                if (pb.has_ipv6_candidate) impl_->qos.track_dest_v6(pb.ipv6_candidate);
            }
        }
    }

    impl_->opened = true;
    return true;
}

bool RelayClient::start(std::string& err) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened) {
        err = "RelayClient::start called before open()";
        return false;
    }
    if (impl_->running.load(std::memory_order_acquire)) return true;
    impl_->running.store(true, std::memory_order_release);
    impl_->worker = std::thread([this] {
        while (impl_->running.load(std::memory_order_acquire)) {
            std::array<PollFd, 2 + kMaxPlayers> fds{};
            size_t nfds = 0u;
            uint64_t batch_deadline_us = 0u;
            {
                std::lock_guard g(impl_->mutex);
                impl_->poll_locked(steady_now_us());
                batch_deadline_us = impl_->bridge_batch_deadline_us;
                if (batch_deadline_us != 0u) {
                    nfds = impl_->collect_missing_bridge_poll_fds_locked(fds);
                } else {
                    nfds = impl_->collect_poll_fds_locked(fds);
                }
            }
            if (!impl_->running.load(std::memory_order_acquire)) break;
            if (batch_deadline_us != 0u) {
                // Coalesce sibling 3P-8P fanout copies OUTSIDE impl_->mutex so concurrent
                // stats()/route/control callers never block behind a 350us wait.
                while (impl_->running.load(std::memory_order_acquire)) {
                    const uint64_t now_us = steady_now_us();
                    if (now_us >= batch_deadline_us) break;
                    if (nfds > 0u && poll_wait_readable(fds.data(), nfds, 0)) break;
                    std::this_thread::yield();
                }
            } else if (nfds > 0u) {
                poll_wait_readable(fds.data(), nfds, 5);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    });
    return true;
}

void RelayClient::close() {
    if (!impl_) return;
    impl_->running.store(false, std::memory_order_release);
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->nat_mapper.unmap_and_stop();
    std::lock_guard lock(impl_->mutex);
    impl_->qos.cleanup();
    close_udp_sock(impl_->ext_sock);
    close_udp_sock(impl_->ext_sock6);
    impl_->ext_sock = kBadSock;
    impl_->ext_sock6 = kBadSock;
    impl_->ext_port = 0u;
    impl_->ext_port6 = 0u;
    impl_->ext_ipv4_be = 0u;
    impl_->ext_port_atomic.store(0u, std::memory_order_release);
    impl_->ext_ipv4_be_atomic.store(0u, std::memory_order_release);
    impl_->ext_port6_atomic.store(0u, std::memory_order_release);
    for (auto& bp : impl_->bridge_ports_atomic) bp.store(0u, std::memory_order_release);
    for (auto& pb : impl_->peers) {
        close_udp_sock(pb.bridge_sock);
        pb = Impl::PeerBridge{};
    }
    impl_->relays.clear();
    impl_->bridge_batch.clear();
    impl_->bridge_batch_seen_mask = 0u;
    impl_->bridge_batch_deadline_us = 0u;
    impl_->active_relay_idx = 0u;
    impl_->opened = false;
    impl_->has_relay = false;
    impl_->relay_registered = false;
    impl_->transport_addr_known = false;
}

void RelayClient::poll_once(uint64_t now_us) {
    std::lock_guard lock(impl_->mutex);
    impl_->poll_locked(now_us);
}

void RelayClient::attach_loop_watch(LoopWatch* watch) {
    impl_->loop_watch.store(watch, std::memory_order_release);
}

void RelayClient::inject_inbound_v4_for_test(const uint8_t* data,
                                             size_t len,
                                             uint32_t src_ipv4_be,
                                             uint16_t src_port,
                                             uint64_t now_us) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened || !data || len == 0u) return;
    sockaddr_in from{};
    from.sin_family = AF_INET;
    from.sin_addr.s_addr = src_ipv4_be;
    from.sin_port = htons(src_port);
    std::array<uint8_t, kRelayMaxDatagramBytes> tx_wire{};
    size_t tx_len = 0u;
    impl_->process_inbound_v4_datagram_locked(data, len, from, now_us, tx_wire, tx_len);
    impl_->update_routes_locked(now_us);
}

void RelayClient::inject_inbound_v6_for_test(const uint8_t* data,
                                             size_t len,
                                             const uint8_t src_ipv6[16],
                                             uint16_t src_port,
                                             uint64_t now_us) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened || !data || len == 0u || !src_ipv6) return;
    sockaddr_in6 from6{};
    from6.sin6_family = AF_INET6;
    std::memcpy(&from6.sin6_addr, src_ipv6, 16u);
    from6.sin6_port = htons(src_port);
    std::array<uint8_t, kRelayMaxDatagramBytes> tx_wire{};
    size_t tx_len = 0u;
    impl_->process_inbound_v6_datagram_locked(data, len, from6, now_us, tx_wire, tx_len);
    impl_->update_routes_locked(now_us);
}

uint64_t RelayClient::opened_at_us() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->open_us;
}

bool RelayClient::wait_ready(uint32_t timeout_ms) {
    const uint64_t deadline = steady_now_us() + uint64_t(timeout_ms) * 1000ull;
    for (;;) {
        {
            std::lock_guard lock(impl_->mutex);
            if (!impl_->opened) return false;
            if (!impl_->running.load(std::memory_order_acquire)) {
                impl_->poll_locked(steady_now_us());
            }
            if (impl_->all_routable_locked()) return true;
        }
        if (steady_now_us() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

bool RelayClient::is_open() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->opened;
}

uint16_t RelayClient::external_bound_port() const {
    return impl_->ext_port_atomic.load(std::memory_order_acquire);
}

uint32_t RelayClient::external_bound_ipv4_be() const {
    return impl_->ext_ipv4_be_atomic.load(std::memory_order_acquire);
}

uint16_t RelayClient::external_bound_port6() const {
    return impl_->ext_port6_atomic.load(std::memory_order_acquire);
}

uint16_t RelayClient::bridge_port(int remote_slot) const {
    if (remote_slot < 0 || remote_slot >= kMaxPlayers) return 0u;
    return impl_->bridge_ports_atomic[static_cast<size_t>(remote_slot)].load(std::memory_order_acquire);
}

std::vector<PeerEndpoint> RelayClient::bridge_endpoints() const {
    std::lock_guard lock(impl_->mutex);
    std::vector<PeerEndpoint> eps;
    for (int s = 0; s < impl_->cfg.num_players; ++s) {
        if (s == impl_->cfg.local_slot) continue;
        const auto& pb = impl_->peers[static_cast<size_t>(s)];
        if (pb.active && pb.bridge_port != 0u) {
            eps.push_back(PeerEndpoint{s, "127.0.0.1", pb.bridge_port});
        }
    }
    return eps;
}

void RelayClient::set_local_transport_port(uint16_t port) {
    std::lock_guard lock(impl_->mutex);
    std::memset(&impl_->transport_addr, 0, sizeof(impl_->transport_addr));
    impl_->transport_addr.sin_family = AF_INET;
    impl_->transport_addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &impl_->transport_addr.sin_addr);
    impl_->transport_addr_known = (port != 0u);
    if (impl_->transport_addr_known) impl_->flush_early_inbound_locked();
}

void RelayClient::detach_local_transport(bool clear_early_inbound) {
    std::lock_guard lock(impl_->mutex);
    impl_->transport_addr_known = false;
    std::memset(&impl_->transport_addr, 0, sizeof(impl_->transport_addr));
    impl_->bridge_batch.clear();
    impl_->bridge_batch_seen_mask = 0u;
    impl_->bridge_batch_deadline_us = 0u;
    std::array<uint8_t, kRelayMaxDatagramBytes> drain{};
    for (int s = 0; s < impl_->cfg.num_players && s < kMaxPlayers; ++s) {
        if (s == impl_->cfg.local_slot) continue;
        auto& pb = impl_->peers[static_cast<size_t>(s)];
        if (clear_early_inbound) {
            pb.early_inbound.clear();
        }
        if (pb.bridge_sock != kBadSock) {
            for (int i = 0; i < 64; ++i) {
                sockaddr_in from{};
                SockLen flen = sizeof(from);
                const int n = static_cast<int>(recvfrom(pb.bridge_sock, reinterpret_cast<char*>(drain.data()),
                                                        static_cast<int>(drain.size()), 0,
                                                        reinterpret_cast<sockaddr*>(&from), &flen));
                if (n <= 0) break;
            }
        }
    }
}

bool RelayClient::matches_session(uint32_t match_id,
                                  int local_slot,
                                  int num_players,
                                  RelayPolicy policy) const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened) return false;
    return impl_->cfg.match_id == match_id &&
           impl_->cfg.local_slot == local_slot &&
           impl_->cfg.num_players == num_players &&
           impl_->cfg.policy == policy;
}

size_t RelayClient::send_raw_payload_to_all_peers(const uint8_t* data, size_t len, uint32_t repeat_count) {
    if (!data || len == 0u || len > kRelayMaxPayloadBytes || repeat_count == 0u) return 0u;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened) return 0u;
    const uint32_t repeats = std::min<uint32_t>(repeat_count, 8u);
    const uint64_t now_us = steady_now_us();
    size_t sent = 0u;
    for (uint32_t r = 0u; r < repeats; ++r) {
        for (int s = 0; s < impl_->cfg.num_players && s < kMaxPlayers; ++s) {
            if (s == impl_->cfg.local_slot) continue;
            if (!impl_->peers[static_cast<size_t>(s)].active) continue;
            impl_->send_outbound_payload_locked(s, data, len, now_us);
            ++sent;
        }
    }
    return sent;
}

void RelayClient::downgrade_qos() {
    std::lock_guard lock(impl_->mutex);
    impl_->qos.downgrade_flow();
}

void RelayClient::set_qos_bulk(bool bulk) {
    std::lock_guard lock(impl_->mutex);
    impl_->qos.set_bulk(bulk, steady_now_us());
}

bool RelayClient::qos_is_active() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->qos.is_active();
}

bool RelayClient::qos_is_bulk() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->qos.is_bulk();
}

uint32_t RelayClient::qos_tracked_dest_count() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->qos.tracked_dest_count();
}

uint32_t RelayClient::qos_qwave_flow_count() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->qos.qwave_flow_count();
}

bool RelayClient::switch_relay(const std::string& host,
                               uint16_t port,
                               const std::string& region_id,
                               std::string& err) {
    if (host.empty() || port == 0u) {
        err = "invalid relay endpoint for switch_relay";
        return false;
    }
    const std::string clean_host = udp::strip_ipv6_brackets(host);
    const bool is_v6 = (clean_host.find(':') != std::string::npos);
    sockaddr_storage ss{};
    int family = AF_INET;
    if (is_v6) {
        sockaddr_in6 addr6{};
        if (!resolve_ipv6(clean_host, port, addr6, err)) return false;
        std::memcpy(&ss, &addr6, sizeof(addr6));
        family = AF_INET6;
    } else {
        sockaddr_in addr4{};
        if (!resolve_ipv4(host, port, addr4, err)) return false;
        std::memcpy(&ss, &addr4, sizeof(addr4));
        family = AF_INET;
    }

    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened) {
        err = "RelayClient::switch_relay called before open()";
        return false;
    }
    if (is_v6 && impl_->ext_sock6 == kBadSock) {
        const auto& addr6 = *reinterpret_cast<const sockaddr_in6*>(&ss);
        const bool lb6 = is_loopback_sockaddr6(addr6);
        std::string bind6 = lb6 ? "::1" : "::";
        if (!create_bound_udp6(bind6, impl_->cfg.external_port6, impl_->ext_sock6, impl_->ext_port6, err,
                               impl_->cfg.enable_qos && !lb6)) {
            return false;
        }
        impl_->ext_port6_atomic.store(impl_->ext_port6, std::memory_order_release);
        if (impl_->cfg.chosen_adapter.has_value() && !lb6) {
            (void)apply_chosen_adapter(static_cast<uintptr_t>(impl_->ext_sock6), *impl_->cfg.chosen_adapter, true);
        }
        if (impl_->cfg.enable_qos && !lb6 && impl_->qos.marked_sock6 == kBadSock) {
            if (impl_->qos.marked_sock == kBadSock) {
                impl_->qos.enable_for_wan(kBadSock, impl_->ext_sock6, steady_now_us());
            } else {
                impl_->qos.marked_sock6 = impl_->ext_sock6;
                if (impl_->qos.downgraded || impl_->qos.bulk) {
                    (void)udp::clear_dscp_qos(impl_->ext_sock6, true);
                }
            }
        }
    }
    const uint64_t now_us = steady_now_us();
    const int existing = is_v6
                             ? impl_->find_relay_index_v6_locked(*reinterpret_cast<const sockaddr_in6*>(&ss))
                             : impl_->find_relay_index_locked(*reinterpret_cast<const sockaddr_in*>(&ss));
    size_t target_idx = 0u;
    if (existing >= 0) {
        target_idx = static_cast<size_t>(existing);
        if (!region_id.empty()) impl_->relays[target_idx].region_id = region_id;
        impl_->relays[target_idx].dead = false;
    } else {
        Impl::RelayEndpointState st{};
        st.region_id = region_id;
        st.addr = ss;
        st.family = family;
        st.port = port;
        impl_->relays.push_back(std::move(st));
        target_idx = impl_->relays.size() - 1u;
    }
    impl_->has_relay = true;
    impl_->track_relay_qos_locked(impl_->relays[target_idx]);
    if (target_idx == impl_->active_relay_idx) {
        if (!impl_->relays[target_idx].registered) {
            impl_->send_register_to_relay_locked(target_idx, now_us);
        }
        return true;
    }
    impl_->promote_relay_locked(target_idx, now_us);
    return true;
}

size_t RelayClient::active_relay_index() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->active_relay_idx;
}

std::string RelayClient::active_relay_region() const {
    std::lock_guard lock(impl_->mutex);
    if (impl_->active_relay_idx < impl_->relays.size()) {
        return impl_->relays[impl_->active_relay_idx].region_id;
    }
    return {};
}

uint16_t RelayClient::active_relay_port() const {
    std::lock_guard lock(impl_->mutex);
    if (impl_->active_relay_idx < impl_->relays.size()) {
        return impl_->relays[impl_->active_relay_idx].port;
    }
    return 0u;
}

bool RelayClient::relay_token_needs_refresh(uint32_t now_s, uint32_t lead_s) const {
    std::lock_guard lock(impl_->mutex);
    if (impl_->cfg.relay_expiry_s == 0u) return false;
    if (now_s >= impl_->cfg.relay_expiry_s) return true;
    return (impl_->cfg.relay_expiry_s - now_s) <= lead_s;
}

bool RelayClient::refresh_relay_token(uint64_t new_token, uint32_t new_expiry_s) {
    if (new_token == 0u) return false;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened) return false;
    const uint64_t now_us = steady_now_us();
    impl_->prev_relay_token = impl_->cfg.relay_token;
    impl_->prev_token_grace_until_us = now_us + 5'000'000ull;
    impl_->cfg.relay_token = new_token;
    impl_->cfg.relay_expiry_s = new_expiry_s;
    impl_->arm_relay_token_expiry_locked(now_us, new_expiry_s);
    ++impl_->stats.relay_token_refreshes;
    for (size_t i = 0u; i < impl_->relays.size(); ++i) {
        impl_->relays[i].token_expired = false;
        impl_->relays[i].dead = false;
        impl_->relays[i].reg_backoff_ms = 100u;
        impl_->send_register_to_relay_locked(i, now_us);
    }
    return true;
}

bool RelayClient::update_relay_token(uint64_t new_token, uint32_t new_expiry_s) {
    return refresh_relay_token(new_token, new_expiry_s);
}

void RelayClient::set_menu_load_grace(bool active) {
    std::lock_guard lock(impl_->mutex);
    impl_->menu_load_grace = active;
}

bool RelayClient::menu_load_grace() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->menu_load_grace;
}

void RelayClient::refresh_direct_liveness_for_next_match(uint64_t now_us) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened) return;
    const uint64_t t = (now_us != 0u) ? now_us : steady_now_us();
    for (int s = 0; s < impl_->cfg.num_players && s < kMaxPlayers; ++s) {
        if (s == impl_->cfg.local_slot) continue;
        auto& pb = impl_->peers[static_cast<size_t>(s)];
        if (!pb.active) continue;
        if (pb.direct_ready && t > pb.last_direct_rx_us) {
            pb.last_direct_rx_us = t;
            pb.path_state.on_rx4(t);
        }
        if (pb.direct6_ready && t > pb.last_direct6_rx_us) {
            pb.last_direct6_rx_us = t;
            pb.path_state.on_rx6(t);
        }
    }
}

uint64_t RelayClient::peer_last_liveness_rx_us(int remote_slot) const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->opened || remote_slot < 0 || remote_slot >= kMaxPlayers) return 0u;
    const auto& pb = impl_->peers[static_cast<size_t>(remote_slot)];
    if (!pb.active) return 0u;
    return std::max({pb.last_direct_rx_us, pb.last_direct6_rx_us,
                     pb.last_unicast_relay_data_rx_us, pb.last_relay_data_rx_us});
}

void RelayClient::set_wall_epoch_s_override_for_test(uint32_t epoch_s) {
    std::lock_guard lock(impl_->mutex);
    impl_->wall_epoch_s_override = epoch_s;
}

RelayRouteKind RelayClient::peer_route(int remote_slot) const {
    std::lock_guard lock(impl_->mutex);
    if (remote_slot < 0 || remote_slot >= kMaxPlayers) return RelayRouteKind::kUnconnected;
    return impl_->peers[static_cast<size_t>(remote_slot)].route;
}

bool RelayClient::peer_using_ipv6(int remote_slot) const {
    std::lock_guard lock(impl_->mutex);
    if (remote_slot < 0 || remote_slot >= kMaxPlayers) return false;
    return impl_->peers[static_cast<size_t>(remote_slot)].route == RelayRouteKind::kDirectIPv6;
}

uint16_t RelayClient::peer_direct_rtt_ms(int remote_slot) const {
    std::lock_guard lock(impl_->mutex);
    if (remote_slot < 0 || remote_slot >= kMaxPlayers) return 0xFFFFu;
    const auto& pb = impl_->peers[static_cast<size_t>(remote_slot)];
    const uint64_t rtt_us = (pb.route == RelayRouteKind::kDirectIPv6 && pb.direct6_rtt_us > 0u)
                                ? pb.direct6_rtt_us
                                : (pb.direct_rtt_us > 0u ? pb.direct_rtt_us : pb.direct6_rtt_us);
    if (rtt_us == 0u) return 0xFFFFu;
    return static_cast<uint16_t>(std::min<uint64_t>(65534ull, (rtt_us + 500ull) / 1000ull));
}

uint16_t RelayClient::peer_relayed_rtt_ms(int remote_slot) const {
    std::lock_guard lock(impl_->mutex);
    if (remote_slot < 0 || remote_slot >= kMaxPlayers) return 0xFFFFu;
    const auto& pb = impl_->peers[static_cast<size_t>(remote_slot)];
    if (pb.relayed_e2e_rtt_us == 0u) return 0xFFFFu;
    return static_cast<uint16_t>(std::min<uint64_t>(65534ull, (pb.relayed_e2e_rtt_us + 500ull) / 1000ull));
}

uint16_t RelayClient::active_relay_rtt_ms() const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->has_relay || impl_->active_relay_idx >= impl_->relays.size()) return 0xFFFFu;
    return impl_->relays[impl_->active_relay_idx].measured_rtt_ms;
}

bool RelayClient::all_peers_routable() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->all_routable_locked();
}

bool RelayClient::relay_registered() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->relay_registered;
}

NatMappingStatus RelayClient::nat_mapping_status() const {
    return impl_->nat_mapper.status();
}

std::string RelayClient::observed_external_ip() const {
    std::lock_guard lock(impl_->mutex);
    return ipv4_be_to_string(impl_->observed_ipv4_be);
}

uint16_t RelayClient::observed_external_port() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->observed_port;
}

int32_t RelayClient::observed_port_stride() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->cfg.observed_port_stride;
}

void RelayClient::set_v4_tx_hook_for_test(V4TxHookFn hook) {
    std::lock_guard lock(impl_->mutex);
    impl_->v4_tx_hook = std::move(hook);
}

RelayStats RelayClient::stats() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->stats;
}

uint64_t derive_peer_connect_token(uint32_t match_id,
                                   uint64_t match_connect_token,
                                   uint8_t slot_a,
                                   uint32_t ext_ipv4_a_be,
                                   uint16_t ext_port_a,
                                   uint8_t slot_b,
                                   uint32_t ext_ipv4_b_be,
                                   uint16_t ext_port_b) {
    if (slot_a > slot_b) {
        std::swap(slot_a, slot_b);
        std::swap(ext_ipv4_a_be, ext_ipv4_b_be);
        std::swap(ext_port_a, ext_port_b);
    }
    uint8_t buf[26]{};
    wire::write_u32_le(buf + 0u, match_id);
    wire::write_u64_le(buf + 4u, match_connect_token);
    buf[12] = slot_a;
    wire::write_u32_le(buf + 13u, ext_ipv4_a_be);
    wire::write_u16_le(buf + 17u, ext_port_a);
    buf[19] = slot_b;
    wire::write_u32_le(buf + 20u, ext_ipv4_b_be);
    wire::write_u16_le(buf + 24u, ext_port_b);

    uint64_t h = 14695981039346656037ull; // FNV-1a 64-bit offset basis
    for (uint8_t b : buf) {
        h ^= static_cast<uint64_t>(b);
        h *= 1099511628211ull;
    }
    return (h != 0ull) ? h : 1ull;
}

} // namespace wiiunet
