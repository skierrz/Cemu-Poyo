#include "wiiunet/transport.h"

#include "wiiunet/udp_socket.h"

#ifndef _WIN32
#include <poll.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace wiiunet {
namespace {

using udp::Clock;
using udp::is_wildcard_bind_host;
using udp::steady_now_us;
using UdpSocket = udp::UdpSock;
constexpr UdpSocket kInvalidUdp = udp::kBadSock;

inline void ensure_wsa() { udp::ensure_wsa(); }
inline void close_udp(UdpSocket s) { udp::close_sock(s); }
inline bool set_nonblocking(UdpSocket s) { return udp::set_nonblocking(s); }
inline bool resolve_ipv4(const std::string& host, uint16_t port, sockaddr_in& out, std::string& err) {
    return udp::resolve_ipv4(host, port, out, err);
}

uint64_t next_rng(uint64_t& state) {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 2685821657736338717ull;
}

} // namespace

std::string manifest_hash_to_hex(const std::array<uint8_t, 32>& hash) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(64u);
    for (size_t i = 0; i < 32u; ++i) {
        out[i * 2u] = kHex[(hash[i] >> 4) & 0xFu];
        out[i * 2u + 1u] = kHex[hash[i] & 0xFu];
    }
    return out;
}

bool is_loopback_ipv4_be(uint32_t ip_be) {
    return (ntohl(ip_be) >> 24) == 127u;
}

bool parse_peer_endpoint(const std::string& spec, int default_slot, PeerEndpoint& out) {
    std::string rest = spec;
    int slot = default_slot;
    const size_t eq = rest.find('=');
    if (eq != std::string::npos) {
        const std::string slot_str = rest.substr(0, eq);
        if (slot_str.empty()) return false;
        char* endp = nullptr;
        const long parsed = std::strtol(slot_str.c_str(), &endp, 10);
        if (!endp || *endp != '\0' || parsed < 0 || parsed >= kMaxPlayers) return false;
        slot = static_cast<int>(parsed);
        rest = rest.substr(eq + 1);
    }
    const size_t colon = rest.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= rest.size()) return false;
    const std::string host = rest.substr(0, colon);
    const std::string port_str = rest.substr(colon + 1);
    char* endp = nullptr;
    const long port = std::strtol(port_str.c_str(), &endp, 10);
    if (!endp || *endp != '\0' || port <= 0 || port > 65535) return false;
    if (slot < 0 || slot >= kMaxPlayers) return false;
    out.slot = slot;
    out.host = host;
    out.port = static_cast<uint16_t>(port);
    return true;
}

struct RollbackTransport::Impl {
    UdpSocket sock = kInvalidUdp;
    struct PeerAddr {
        bool valid = false;
        sockaddr_in addr{};
    };
    std::array<PeerAddr, kMaxPlayers> peers{};
    NetImpairmentConfig impairment{};
    uint64_t rng_state = 0x9E3779B97F4A7C15ull;

    static constexpr size_t kMaxDelayedDatagrams = 512u;

    struct QueuedDatagram {
        uint64_t deliver_at_us = 0;
        int target_slot = -1;
        uint16_t len = 0;
        std::array<uint8_t, kMaxDatagramBytes> bytes{};
    };
    // Pre-allocated once on open() when impairment is enabled so steady-state send/flush uses 0 heap allocs.
    std::vector<QueuedDatagram> delayed_pool;
    size_t delayed_count = 0;

    // Cached full extended kHandshakeAck payload for verbatim late-handshake replies.
    bool has_cached_hs_ack = false;
    uint32_t cached_hs_session_id = 0;
    int cached_hs_local_slot = -1;
    std::array<uint8_t, kMaxDatagramBytes> cached_hs_ack_buf{};
    size_t cached_hs_ack_len = 0;
    std::array<uint64_t, kMaxPlayers> last_late_hs_ack_us{};

    static void copy_queued(QueuedDatagram& dst, const QueuedDatagram& src) {
        dst.deliver_at_us = src.deliver_at_us;
        dst.target_slot = src.target_slot;
        dst.len = src.len;
        if (src.len > 0u) {
            std::memcpy(dst.bytes.data(), src.bytes.data(), src.len);
        }
    }

    bool raw_send(int target_slot, const uint8_t* data, size_t len, TransportStats& stats) {
        if (sock == kInvalidUdp || target_slot < 0 || target_slot >= kMaxPlayers) return false;
        const PeerAddr& pa = peers[static_cast<size_t>(target_slot)];
        if (!pa.valid) return false;
        const int sent = static_cast<int>(
            sendto(sock, reinterpret_cast<const char*>(data), static_cast<int>(len), udp::kSendNoSigPipeFlags,
                   reinterpret_cast<const sockaddr*>(&pa.addr), sizeof(pa.addr)));
        if (sent != static_cast<int>(len)) {
            ++stats.send_errors;
            return false;
        }
        ++stats.datagrams_tx;
        stats.bytes_tx += static_cast<uint64_t>(len);
        return true;
    }
};

RollbackTransport::RollbackTransport() : impl_(new Impl()) {}

RollbackTransport::~RollbackTransport() {
    close();
    delete impl_;
    impl_ = nullptr;
}

bool RollbackTransport::open(const std::string& bind_host, uint16_t listen_port,
                             const std::vector<PeerEndpoint>& peers,
                             const NetImpairmentConfig& impairment,
                             std::string& err) {
    close();
    ensure_wsa();

    impl_->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (impl_->sock == kInvalidUdp) {
        err = "failed to create UDP socket";
        return false;
    }
    int one = 1;
    setsockopt(impl_->sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));

    std::string effective_bind_host = bind_host;
    bool all_loopback = (bind_host == "127.0.0.1" || bind_host == "localhost");
    if (is_wildcard_bind_host(bind_host) && !peers.empty()) {
        all_loopback = true;
        for (const auto& ep : peers) {
            sockaddr_in sa{};
            std::string perr;
            if (!resolve_ipv4(ep.host, ep.port, sa, perr) || !is_loopback_ipv4_be(sa.sin_addr.s_addr)) {
                all_loopback = false;
                break;
            }
        }
        if (all_loopback) {
            effective_bind_host = "127.0.0.1";
        }
    }

    udp::tune_realtime_udp_socket(impl_->sock, false, 1024 * 1024, !all_loopback);

    if (!set_nonblocking(impl_->sock)) {
        err = "failed to set UDP socket non-blocking";
        close();
        return false;
    }

    sockaddr_in local{};
    if (!resolve_ipv4(effective_bind_host, listen_port, local, err)) {
        close();
        return false;
    }
    if (bind(impl_->sock, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        err = "failed to bind UDP port " + std::to_string(listen_port);
        close();
        return false;
    }

    sockaddr_in bound{};
#ifdef _WIN32
    int blen = sizeof(bound);
#else
    socklen_t blen = sizeof(bound);
#endif
    if (getsockname(impl_->sock, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
        bound_port_ = ntohs(bound.sin_port);
        bound_ipv4_be_ = bound.sin_addr.s_addr;
    } else {
        bound_port_ = listen_port;
        bound_ipv4_be_ = local.sin_addr.s_addr;
    }

    impl_->impairment = impairment;
    impl_->impairment.rtt_ms = std::clamp(impl_->impairment.rtt_ms, 0.0f, 1000.0f);
    impl_->impairment.jitter_ms = std::clamp(impl_->impairment.jitter_ms, 0.0f, 250.0f);
    impl_->impairment.loss_pct = std::clamp(impl_->impairment.loss_pct, 0.0f, 50.0f);
    impl_->rng_state = (static_cast<uint64_t>(impairment.seed) << 32) ^ 0x9E3779B97F4A7C15ull;
    if (impl_->rng_state == 0) impl_->rng_state = 1ull;

    stats_ = {};
    impl_->delayed_count = 0;
    if (impl_->impairment.enabled) {
        if (impl_->delayed_pool.size() < Impl::kMaxDelayedDatagrams) {
            impl_->delayed_pool.resize(Impl::kMaxDelayedDatagrams);
        }
    } else {
        impl_->delayed_pool.clear();
    }
    for (auto& p : impl_->peers) p = {};

    for (const auto& ep : peers) {
        if (!set_peer(ep, err)) {
            close();
            return false;
        }
    }
    return true;
}

bool RollbackTransport::set_peer(const PeerEndpoint& ep, std::string& err) {
    if (ep.slot < 0 || ep.slot >= kMaxPlayers) {
        err = "invalid peer slot " + std::to_string(ep.slot);
        return false;
    }
    sockaddr_in sa{};
    if (!resolve_ipv4(ep.host, ep.port, sa, err)) return false;
    impl_->peers[static_cast<size_t>(ep.slot)].addr = sa;
    impl_->peers[static_cast<size_t>(ep.slot)].valid = true;
    return true;
}

void RollbackTransport::close() {
    if (impl_) {
        close_udp(impl_->sock);
        impl_->sock = kInvalidUdp;
        impl_->delayed_count = 0;
        impl_->delayed_pool.clear();
        impl_->has_cached_hs_ack = false;
        impl_->cached_hs_ack_len = 0;
        impl_->last_late_hs_ack_us.fill(0ull);
        for (auto& p : impl_->peers) p = {};
    }
    bound_port_ = 0;
    bound_ipv4_be_ = 0;
}

bool RollbackTransport::is_open() const {
    return impl_ && impl_->sock != kInvalidUdp;
}

bool RollbackTransport::send_to_slot(int target_slot, const uint8_t* data, size_t len, uint64_t now_us,
                                     bool bypass_impairment) {
    if (!is_open() || !data || len == 0 || len > kMaxDatagramBytes) return false;
    if (!impl_->impairment.enabled || bypass_impairment) {
        return impl_->raw_send(target_slot, data, len, stats_);
    }

    if (impl_->impairment.loss_pct > 0.0f) {
        const double u = static_cast<double>(next_rng(impl_->rng_state) & 0xFFFFFFu) / static_cast<double>(0x1000000u);
        if (u * 100.0 < static_cast<double>(impl_->impairment.loss_pct)) {
            ++stats_.datagrams_dropped_sim;
            return true;
        }
    }

    double one_way_ms = static_cast<double>(impl_->impairment.rtt_ms) * 0.5;
    if (impl_->impairment.jitter_ms > 0.0f) {
        const double u = static_cast<double>(next_rng(impl_->rng_state) & 0xFFFFFFu) / static_cast<double>(0x1000000u);
        one_way_ms += (u * 2.0 - 1.0) * static_cast<double>(impl_->impairment.jitter_ms);
    }
    if (one_way_ms <= 0.0) {
        return impl_->raw_send(target_slot, data, len, stats_);
    }

    if (impl_->delayed_count >= impl_->delayed_pool.size()) {
        return impl_->raw_send(target_slot, data, len, stats_);
    }
    Impl::QueuedDatagram& q = impl_->delayed_pool[impl_->delayed_count++];
    q.deliver_at_us = now_us + static_cast<uint64_t>(one_way_ms * 1000.0);
    q.target_slot = target_slot;
    q.len = static_cast<uint16_t>(len);
    std::memcpy(q.bytes.data(), data, len);
    return true;
}

void RollbackTransport::flush_outgoing(uint64_t now_us) {
    if (!is_open() || impl_->delayed_count == 0) return;
    size_t write_idx = 0;
    for (size_t i = 0; i < impl_->delayed_count; ++i) {
        auto& q = impl_->delayed_pool[i];
        if (q.deliver_at_us <= now_us) {
            impl_->raw_send(q.target_slot, q.bytes.data(), q.len, stats_);
        } else {
            if (write_idx != i) {
                Impl::copy_queued(impl_->delayed_pool[write_idx], q);
            }
            ++write_idx;
        }
    }
    impl_->delayed_count = write_idx;
}

bool RollbackTransport::recv_packet_into(uint8_t* dst, size_t cap, size_t& out_len, int* out_from_slot) {
    out_len = 0u;
    if (!is_open() || !dst || cap == 0u) return false;
    uint8_t buf[kMaxDatagramBytes + 16];
    for (int iter = 0; iter < 64; ++iter) {
        sockaddr_in from{};
        udp::SockLen from_len = sizeof(from);
        const int n = static_cast<int>(
            recvfrom(impl_->sock, reinterpret_cast<char*>(buf), static_cast<int>(sizeof(buf)), 0,
                     reinterpret_cast<sockaddr*>(&from), &from_len));
        if (n < 0) {
            if (udp::is_connreset_err()) continue;
            return false;
        }
        if (n == 0) continue;
        if (static_cast<size_t>(n) > kMaxDatagramBytes || static_cast<size_t>(n) > cap) continue;

        int matched = -1;
        int match_count = 0;
        for (int i = 0; i < kMaxPlayers; ++i) {
            const auto& pa = impl_->peers[static_cast<size_t>(i)];
            if (pa.valid && udp::sockaddr_ipv4_equal(pa.addr, from)) {
                matched = i;
                ++match_count;
            }
        }
        if (match_count != 1 || matched < 0) {
            continue;
        }
        std::memcpy(dst, buf, static_cast<size_t>(n));
        out_len = static_cast<size_t>(n);
        ++stats_.datagrams_rx;
        stats_.bytes_rx += static_cast<uint64_t>(n);
        if (out_from_slot) *out_from_slot = matched;
        return true;
    }
    return false;
}

bool RollbackTransport::recv_packet(std::vector<uint8_t>& out, int* out_from_slot) {
    uint8_t buf[kMaxDatagramBytes];
    size_t len = 0u;
    if (!recv_packet_into(buf, sizeof(buf), len, out_from_slot)) return false;
    out.assign(buf, buf + len);
    return true;
}

size_t RollbackTransport::drain_recv_cb(void* ctx, RecvPacketCallback cb, size_t max_packets) {
    if (!is_open() || !cb || max_packets == 0u) return 0u;
    uint8_t buf[kMaxDatagramBytes];
    size_t count = 0u;
    while (count < max_packets) {
        size_t len = 0u;
        int from_slot = -1;
        if (!recv_packet_into(buf, sizeof(buf), len, &from_slot)) break;
        cb(ctx, buf, len, from_slot);
        ++count;
    }
    return count;
}

bool RollbackTransport::wait_readable(int timeout_ms) {
    if (!is_open()) return false;
    const int clamped_ms = std::clamp(timeout_ms, 0, 1000);
#ifdef _WIN32
    WSAPOLLFD pfd{};
    pfd.fd = impl_->sock;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;
    const int rc = WSAPoll(&pfd, 1, clamped_ms);
    return rc > 0 && (pfd.revents & POLLRDNORM) != 0;
#else
    pollfd pfd{};
    pfd.fd = impl_->sock;
    pfd.events = POLLIN;
    pfd.revents = 0;
    const int rc = ::poll(&pfd, 1, clamped_ms);
    return rc > 0 && (pfd.revents & POLLIN) != 0;
#endif
}

void RollbackTransport::maybe_reply_late_handshake(const uint8_t* data, size_t len,
                                                   uint32_t session_id, int local_slot, int num_players,
                                                   int local_delay, int max_rollback,
                                                   const std::array<uint8_t, 32>& content_manifest_hash,
                                                   uint64_t now_us,
                                                   uint8_t local_caps,
                                                   uint64_t negotiated_session_seed,
                                                   int from_slot) {
    if (!data || len < 20u || data[5] != static_cast<uint8_t>(PacketType::kHandshake)) return;
    WirePacket pkt{};
    if (!decode_wire_packet(std::span<const uint8_t>(data, len), pkt)) return;
    if (pkt.type != PacketType::kHandshake || pkt.session_id != session_id) return;
    if (pkt.sender_slot == local_slot || pkt.sender_slot >= num_players) return;
    if (from_slot >= 0 && static_cast<int>(pkt.sender_slot) != from_slot) return;

    WirePacket ack{};
    ack.type = PacketType::kHandshakeAck;
    ack.session_id = session_id;
    ack.sender_slot = static_cast<uint8_t>(local_slot);
    ack.header_flags = static_cast<uint8_t>(local_caps & kWireCapAll);
    ack.num_players = static_cast<uint8_t>(num_players);
    ack.local_delay = static_cast<uint8_t>(local_delay);
    ack.max_rollback = static_cast<uint8_t>(max_rollback);
    ack.manifest_sha256 = content_manifest_hash;
    if (negotiated_session_seed != 0ull) {
        ack.has_session_seed = true;
        ack.session_seed = negotiated_session_seed;
    }
    if (pkt.manifest_sha256 != content_manifest_hash) {
        ack.handshake_status = kHandshakeStatusManifestMismatch;
    } else if (pkt.num_players != num_players || pkt.max_rollback != max_rollback) {
        ack.handshake_status = kHandshakeStatusConfigMismatch;
    } else if (negotiated_session_seed != 0ull && pkt.has_session_seed &&
               pkt.session_seed != 0ull && pkt.session_seed != negotiated_session_seed) {
        ack.handshake_status = kHandshakeStatusConfigMismatch;
    } else {
        ack.handshake_status = kHandshakeStatusOk;
    }
    // Anti-amplification rate limit on late handshake replies (<= 40 Hz per peer slot).
    if (impl_ && pkt.sender_slot < kMaxPlayers) {
        constexpr uint64_t kMinLateHsAckSpacingUs = 25'000ull;
        uint64_t& last_us = impl_->last_late_hs_ack_us[static_cast<size_t>(pkt.sender_slot)];
        if (last_us != 0ull && now_us >= last_us && (now_us - last_us) < kMinLateHsAckSpacingUs) {
            return;
        }
        last_us = now_us;
    }
    if (ack.handshake_status == kHandshakeStatusOk && impl_ && impl_->has_cached_hs_ack &&
        impl_->cached_hs_session_id == session_id && impl_->cached_hs_local_slot == local_slot &&
        impl_->cached_hs_ack_len > 0u) {
        send_to_slot(static_cast<int>(pkt.sender_slot), impl_->cached_hs_ack_buf.data(),
                     impl_->cached_hs_ack_len, now_us, true);
        return;
    }
    std::array<uint8_t, kMaxDatagramBytes> wire{};
    size_t wire_len = 0u;
    if (encode_wire_packet(ack, wire, wire_len)) {
        send_to_slot(static_cast<int>(pkt.sender_slot), wire.data(), wire_len, now_us, true);
    }
}

HandshakeResult RollbackTransport::perform_handshake(uint32_t session_id, int local_slot, int num_players,
                                                     int local_delay, int max_rollback,
                                                     const std::array<uint8_t, 32>& content_manifest_hash,
                                                     uint32_t timeout_ms,
                                                     uint8_t local_caps,
                                                     uint64_t local_session_seed,
                                                     bool explicit_session_seed,
                                                     uint32_t local_sim_version,
                                                     uint8_t local_render_skip_mode,
                                                     uint8_t local_checksum_mode,
                                                     std::span<const uint8_t> local_app_blob) {
    HandshakeConfig cfg{};
    cfg.session_id = session_id;
    cfg.local_slot = local_slot;
    cfg.num_players = num_players;
    cfg.local_delay = local_delay;
    cfg.max_rollback = max_rollback;
    cfg.content_manifest_hash = content_manifest_hash;
    cfg.timeout_ms = timeout_ms;
    cfg.local_caps = local_caps;
    cfg.local_session_seed = local_session_seed;
    cfg.explicit_session_seed = explicit_session_seed;
    cfg.local_sim_version = local_sim_version;
    cfg.local_render_skip_mode = local_render_skip_mode;
    cfg.local_checksum_mode = local_checksum_mode;
    if (!local_app_blob.empty() && local_app_blob.size() <= kMaxHandshakeAppBlobBytes) {
        (void)cfg.local_app_blob.assign(local_app_blob);
    }
    return perform_handshake(cfg);
}

HandshakeResult RollbackTransport::perform_handshake(const HandshakeConfig& cfg) {
    HandshakeResult res{};
    if (cfg.stop_requested && cfg.stop_requested->load(std::memory_order_acquire)) {
        res.ok = false;
        res.canceled = true;
        res.error = "rollback handshake canceled";
        return res;
    }
    if (!is_open()) {
        res.error = "UDP transport is not open";
        return res;
    }
    if (cfg.num_players < 2 || cfg.num_players > kMaxPlayers ||
        cfg.local_slot < 0 || cfg.local_slot >= cfg.num_players) {
        res.error = "invalid player count or local slot for handshake";
        return res;
    }

    const uint8_t adv_caps = static_cast<uint8_t>(cfg.local_caps & kWireCapAll);
    std::array<bool, kMaxPlayers> seen_peer_hs{};
    std::array<bool, kMaxPlayers> seen_peer_ack{};
    seen_peer_hs[static_cast<size_t>(cfg.local_slot)] = true;
    seen_peer_ack[static_cast<size_t>(cfg.local_slot)] = true;
    res.peer_caps[static_cast<size_t>(cfg.local_slot)] = adv_caps;

    const bool use_ext = (cfg.local_sim_version != 0u) || (cfg.local_render_skip_mode != 0u) ||
                         (cfg.local_checksum_mode != kChecksumModeFullRam) ||
                         !cfg.local_app_blob.empty();
    uint8_t agreed_render_skip = cfg.local_render_skip_mode;
    uint8_t agreed_checksum = cfg.local_checksum_mode;
    bool all_peers_ext = use_ext;
    if (!cfg.local_app_blob.empty() && cfg.local_app_blob.size() <= kMaxHandshakeAppBlobBytes) {
        res.peer_app_blobs[static_cast<size_t>(cfg.local_slot)] = cfg.local_app_blob;
    }

    uint64_t agreed_seed = cfg.local_session_seed;
    bool has_agreed_seed = (agreed_seed != 0ull) || cfg.explicit_session_seed;
    bool seed_locked = cfg.explicit_session_seed || (cfg.local_slot == 0 && agreed_seed != 0ull);

    WirePacket hs{};
    hs.type = PacketType::kHandshake;
    hs.session_id = cfg.session_id;
    hs.sender_slot = static_cast<uint8_t>(cfg.local_slot);
    hs.header_flags = adv_caps;
    hs.num_players = static_cast<uint8_t>(cfg.num_players);
    hs.local_delay = static_cast<uint8_t>(cfg.local_delay);
    hs.max_rollback = static_cast<uint8_t>(cfg.max_rollback);
    hs.handshake_status = kHandshakeStatusOk;
    hs.manifest_sha256 = cfg.content_manifest_hash;
    hs.has_session_seed = has_agreed_seed;
    hs.session_seed = agreed_seed;
    hs.has_ext_handshake = use_ext;
    hs.sim_version = cfg.local_sim_version;
    hs.render_skip_mode = cfg.local_render_skip_mode;
    hs.checksum_mode = cfg.local_checksum_mode;
    if (!cfg.local_app_blob.empty() && cfg.local_app_blob.size() <= kMaxHandshakeAppBlobBytes) {
        hs.app_blob_len = cfg.local_app_blob.len;
        std::memcpy(hs.app_blob.data(), cfg.local_app_blob.data.data(), hs.app_blob_len);
    }

    const uint64_t start_us = steady_now_us();
    const uint64_t deadline_us = start_us + static_cast<uint64_t>(cfg.timeout_ms) * 1000ull;
    uint64_t last_tx_us = 0;
    uint32_t seq = 1;
    uint8_t rx_buf[kMaxDatagramBytes];
    std::array<uint8_t, kMaxDatagramBytes> tx_buf{};

    const auto send_ack = [&](int target_slot, uint8_t status, uint64_t now_us, int burst = 1) {
        WirePacket ack{};
        ack.type = PacketType::kHandshakeAck;
        ack.session_id = cfg.session_id;
        ack.sender_slot = static_cast<uint8_t>(cfg.local_slot);
        ack.header_flags = adv_caps;
        ack.seq = seq++;
        ack.num_players = static_cast<uint8_t>(cfg.num_players);
        ack.local_delay = static_cast<uint8_t>(cfg.local_delay);
        ack.max_rollback = static_cast<uint8_t>(cfg.max_rollback);
        ack.handshake_status = status;
        ack.manifest_sha256 = cfg.content_manifest_hash;
        ack.has_session_seed = has_agreed_seed;
        ack.session_seed = agreed_seed;
        ack.has_ext_handshake = use_ext;
        ack.sim_version = cfg.local_sim_version;
        ack.render_skip_mode = cfg.local_render_skip_mode;
        ack.checksum_mode = cfg.local_checksum_mode;
        ack.app_blob_len = hs.app_blob_len;
        if (ack.app_blob_len > 0u) {
            std::memcpy(ack.app_blob.data(), hs.app_blob.data(), ack.app_blob_len);
        }
        size_t tx_len = 0u;
        if (encode_wire_packet(ack, tx_buf, tx_len)) {
            for (int k = 0; k < burst; ++k) {
                send_to_slot(target_slot, tx_buf.data(), tx_len, now_us, true);
            }
        }
    };

    const auto reconcile_peer_ext = [&](int slot, const WirePacket& pkt) -> bool {
        if (!pkt.has_ext_handshake) {
            all_peers_ext = false;
            return true;
        }
        // RenderSkipMode spans kNone(0)..kLayerResim2(6); checksum_mode spans 0..2.
        if (pkt.render_skip_mode > 6u || pkt.checksum_mode > kChecksumModeCrossplayV2) {
            return false;
        }
        if (cfg.local_sim_version != 0u && pkt.sim_version != 0u && pkt.sim_version != cfg.local_sim_version) {
            return false;
        }
        if (use_ext) {
            if (pkt.render_skip_mode < agreed_render_skip) {
                agreed_render_skip = pkt.render_skip_mode;
            }
            if (pkt.checksum_mode > agreed_checksum) {
                agreed_checksum = pkt.checksum_mode;
            }
        }
        if (pkt.app_blob_len > 0u && pkt.app_blob_len <= kMaxHandshakeAppBlobBytes) {
            (void)res.peer_app_blobs[static_cast<size_t>(slot)].assign(
                pkt.app_blob.data(), pkt.app_blob_len);
        }
        return true;
    };

    const auto reconcile_peer_seed = [&](int slot, const WirePacket& pkt) -> bool {
        if (!pkt.has_session_seed) return true;
        if (has_agreed_seed && agreed_seed != 0ull) {
            if (pkt.session_seed != 0ull && pkt.session_seed != agreed_seed) {
                if (slot == 0 && !seed_locked) {
                    agreed_seed = pkt.session_seed;
                    hs.has_session_seed = true;
                    hs.session_seed = agreed_seed;
                    return true;
                }
                return false;
            }
            return true;
        }
        if (pkt.session_seed != 0ull && (slot == 0 || !seed_locked)) {
            agreed_seed = pkt.session_seed;
            has_agreed_seed = true;
            hs.has_session_seed = true;
            hs.session_seed = agreed_seed;
        }
        return true;
    };

    std::array<uint64_t, kMaxPlayers> last_hs_ack_tx_us{};
    for (;;) {
        if (cfg.stop_requested && cfg.stop_requested->load(std::memory_order_acquire)) {
            res.ok = false;
            res.canceled = true;
            res.error = "rollback handshake canceled";
            return res;
        }
        const uint64_t now_us = steady_now_us();

        if (last_tx_us == 0 || (now_us - last_tx_us) >= 25'000ull) {
            hs.seq = seq++;
            hs.has_session_seed = has_agreed_seed;
            hs.session_seed = agreed_seed;
            size_t tx_len = 0u;
            if (encode_wire_packet(hs, tx_buf, tx_len)) {
                for (int i = 0; i < cfg.num_players; ++i) {
                    if (i == cfg.local_slot) continue;
                    if (!seen_peer_ack[static_cast<size_t>(i)] || !seen_peer_hs[static_cast<size_t>(i)]) {
                        send_to_slot(i, tx_buf.data(), tx_len, now_us, true);
                    }
                }
            }
            last_tx_us = now_us;
        }

        size_t rx_len = 0u;
        int from_slot = -1;
        // Bound per-iteration drain count & re-check deadline so continuous UDP floods cannot
        // spin forever or bypass timeout_ms.
        constexpr size_t kMaxDrainPacketsPerTick = 64u;
        size_t drained = 0u;
        while (drained < kMaxDrainPacketsPerTick && recv_packet_into(rx_buf, sizeof(rx_buf), rx_len, &from_slot)) {
            ++drained;
            if (cfg.stop_requested && cfg.stop_requested->load(std::memory_order_acquire)) {
                res.ok = false;
                res.canceled = true;
                res.error = "rollback handshake canceled";
                return res;
            }
            if (steady_now_us() >= deadline_us) break;
            WirePacket pkt{};
            if (!decode_wire_packet(std::span<const uint8_t>(rx_buf, rx_len), pkt)) continue;
            if (pkt.session_id != cfg.session_id) continue;
            if (pkt.sender_slot == cfg.local_slot || pkt.sender_slot >= cfg.num_players) continue;
            if (from_slot >= 0 && static_cast<int>(pkt.sender_slot) != from_slot) continue;
            const int slot = static_cast<int>(pkt.sender_slot);

            if (pkt.type == PacketType::kHandshake) {
                if (pkt.manifest_sha256 != cfg.content_manifest_hash) {
                    send_ack(slot, kHandshakeStatusManifestMismatch, now_us, 1);
                    res.ok = false;
                    res.manifest_mismatch = true;
                    res.mismatch_slot = slot;
                    res.remote_manifest_hex = manifest_hash_to_hex(pkt.manifest_sha256);
                    res.error = "content manifest mismatch with slot " + std::to_string(slot) +
                                ": local=" + manifest_hash_to_hex(cfg.content_manifest_hash) +
                                " remote=" + res.remote_manifest_hex;
                    return res;
                }
                if (pkt.num_players != cfg.num_players || pkt.max_rollback != cfg.max_rollback) {
                    send_ack(slot, kHandshakeStatusConfigMismatch, now_us, 1);
                    res.ok = false;
                    res.config_mismatch = true;
                    res.mismatch_slot = slot;
                    res.error = "rollback config mismatch with slot " + std::to_string(slot);
                    return res;
                }
                if (!reconcile_peer_seed(slot, pkt)) {
                    send_ack(slot, kHandshakeStatusConfigMismatch, now_us, 1);
                    res.ok = false;
                    res.config_mismatch = true;
                    res.mismatch_slot = slot;
                    res.error = "session seed mismatch with slot " + std::to_string(slot);
                    return res;
                }
                if (!reconcile_peer_ext(slot, pkt)) {
                    send_ack(slot, kHandshakeStatusConfigMismatch, now_us, 1);
                    res.ok = false;
                    res.config_mismatch = true;
                    res.mismatch_slot = slot;
                    res.error = "simulation version mismatch with slot " + std::to_string(slot);
                    return res;
                }
                seen_peer_hs[static_cast<size_t>(slot)] = true;
                res.peer_caps[static_cast<size_t>(slot)] =
                    static_cast<uint8_t>(pkt.header_flags & adv_caps);
                const uint64_t ack_now = steady_now_us();
                uint64_t& last_ack = last_hs_ack_tx_us[static_cast<size_t>(slot)];
                if (last_ack == 0ull || (ack_now >= last_ack && (ack_now - last_ack) >= 25'000ull)) {
                    send_ack(slot, kHandshakeStatusOk, ack_now, 1);
                    last_ack = ack_now;
                }
            } else if (pkt.type == PacketType::kHandshakeAck) {
                if (pkt.handshake_status == kHandshakeStatusManifestMismatch) {
                    res.ok = false;
                    res.manifest_mismatch = true;
                    res.mismatch_slot = slot;
                    res.remote_manifest_hex = manifest_hash_to_hex(pkt.manifest_sha256);
                    res.error = "peer slot " + std::to_string(slot) +
                                " rejected content manifest: local=" + manifest_hash_to_hex(cfg.content_manifest_hash) +
                                " remote=" + res.remote_manifest_hex;
                    return res;
                }
                if (pkt.handshake_status == kHandshakeStatusConfigMismatch) {
                    res.ok = false;
                    res.config_mismatch = true;
                    res.mismatch_slot = slot;
                    res.error = "peer slot " + std::to_string(slot) + " rejected rollback config";
                    return res;
                }
                if (pkt.handshake_status != kHandshakeStatusOk) {
                    continue;
                }
                if (pkt.manifest_sha256 != cfg.content_manifest_hash) {
                    res.ok = false;
                    res.manifest_mismatch = true;
                    res.mismatch_slot = slot;
                    res.remote_manifest_hex = manifest_hash_to_hex(pkt.manifest_sha256);
                    res.error = "content manifest mismatch in ack from slot " + std::to_string(slot);
                    return res;
                }
                if (pkt.num_players != cfg.num_players || pkt.max_rollback != cfg.max_rollback) {
                    res.ok = false;
                    res.config_mismatch = true;
                    res.mismatch_slot = slot;
                    res.error = "rollback config mismatch in ack from slot " + std::to_string(slot);
                    return res;
                }
                if (!reconcile_peer_seed(slot, pkt)) {
                    res.ok = false;
                    res.config_mismatch = true;
                    res.mismatch_slot = slot;
                    res.error = "session seed mismatch in ack from slot " + std::to_string(slot);
                    return res;
                }
                if (!reconcile_peer_ext(slot, pkt)) {
                    res.ok = false;
                    res.config_mismatch = true;
                    res.mismatch_slot = slot;
                    res.error = "simulation version mismatch in ack from slot " + std::to_string(slot);
                    return res;
                }
                // A validated kHandshakeAck(Ok) carries the peer's full verified handshake fields
                // and proves the peer already validated our kHandshake. If the peer exited
                // perform_handshake() first (e.g. slice rollover or dropped initial kHandshake),
                // it only replies via maybe_reply_late_handshake() with kHandshakeAck(Ok).
                const bool first_from_peer = !seen_peer_hs[static_cast<size_t>(slot)];
                seen_peer_ack[static_cast<size_t>(slot)] = true;
                seen_peer_hs[static_cast<size_t>(slot)] = true;
                if (first_from_peer) {
                    res.peer_caps[static_cast<size_t>(slot)] =
                        static_cast<uint8_t>(pkt.header_flags & adv_caps);
                    const uint64_t ack_now = steady_now_us();
                    uint64_t& last_ack = last_hs_ack_tx_us[static_cast<size_t>(slot)];
                    if (last_ack == 0ull || (ack_now >= last_ack && (ack_now - last_ack) >= 25'000ull)) {
                        send_ack(slot, kHandshakeStatusOk, ack_now, 1);
                        last_ack = ack_now;
                    }
                } else {
                    res.peer_caps[static_cast<size_t>(slot)] &=
                        static_cast<uint8_t>(pkt.header_flags & adv_caps);
                }
            } else if (pkt.type == PacketType::kDisconnect) {
                // Pre-match cancel notification (BrawlOnline #831): abort immediately when a
                // verified session peer sends kDisconnect so we never stall for the full timeout.
                res.ok = false;
                res.peer_disconnected = true;
                res.mismatch_slot = slot;
                res.error = "peer slot " + std::to_string(slot) + " canceled before match start";
                return res;
            }
        }

        bool all_ready = true;
        for (int i = 0; i < cfg.num_players; ++i) {
            if (!seen_peer_hs[static_cast<size_t>(i)] || !seen_peer_ack[static_cast<size_t>(i)]) {
                all_ready = false;
                break;
            }
        }
        if (all_ready) {
            WirePacket cached_ack{};
            cached_ack.type = PacketType::kHandshakeAck;
            cached_ack.session_id = cfg.session_id;
            cached_ack.sender_slot = static_cast<uint8_t>(cfg.local_slot);
            cached_ack.header_flags = adv_caps;
            cached_ack.seq = seq++;
            cached_ack.num_players = static_cast<uint8_t>(cfg.num_players);
            cached_ack.local_delay = static_cast<uint8_t>(cfg.local_delay);
            cached_ack.max_rollback = static_cast<uint8_t>(cfg.max_rollback);
            cached_ack.handshake_status = kHandshakeStatusOk;
            cached_ack.manifest_sha256 = cfg.content_manifest_hash;
            cached_ack.has_session_seed = has_agreed_seed;
            cached_ack.session_seed = agreed_seed;
            cached_ack.has_ext_handshake = use_ext;
            cached_ack.sim_version = cfg.local_sim_version;
            cached_ack.render_skip_mode = cfg.local_render_skip_mode;
            cached_ack.checksum_mode = cfg.local_checksum_mode;
            cached_ack.app_blob_len = hs.app_blob_len;
            if (cached_ack.app_blob_len > 0u) {
                std::memcpy(cached_ack.app_blob.data(), hs.app_blob.data(), cached_ack.app_blob_len);
            }
            size_t cached_len = 0u;
            if (encode_wire_packet(cached_ack, impl_->cached_hs_ack_buf, cached_len)) {
                impl_->has_cached_hs_ack = true;
                impl_->cached_hs_session_id = cfg.session_id;
                impl_->cached_hs_local_slot = cfg.local_slot;
                impl_->cached_hs_ack_len = cached_len;
            }
            uint8_t common = adv_caps;
            for (int i = 0; i < cfg.num_players; ++i) {
                if (i == cfg.local_slot) continue;
                common &= res.peer_caps[static_cast<size_t>(i)];
            }
            res.negotiated_caps = common;
            res.has_session_seed = has_agreed_seed;
            res.negotiated_session_seed = agreed_seed;
            res.has_ext_negotiation = all_peers_ext;
            res.negotiated_sim_version = cfg.local_sim_version;
            res.negotiated_render_skip_mode = agreed_render_skip;
            res.negotiated_checksum_mode = agreed_checksum;
            res.ok = true;
            return res;
        }
        if (now_us >= deadline_us) {
            res.ok = false;
            res.timed_out = true;
            res.error = "rollback handshake timed out after " + std::to_string(cfg.timeout_ms) + " ms";
            return res;
        }
        (void)wait_readable(2);
    }
}

} // namespace wiiunet
