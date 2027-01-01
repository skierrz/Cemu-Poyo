#pragma once

// Shared non-blocking IPv4/IPv6 UDP socket, bounded async DNS, TTL router-opener,
// and steady-clock helpers for matchmaking.cpp, nat_traversal.cpp,
// relay_client.cpp, and rollback_transport.cpp.

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace wiiunet::udp {

using Clock = std::chrono::steady_clock;

inline uint64_t steady_now_us() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

#ifdef _WIN32
using UdpSock = SOCKET;
inline constexpr UdpSock kBadSock = INVALID_SOCKET;
using SockLen = int;
inline constexpr int kSendNoSigPipeFlags = 0;

inline void ensure_wsa() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}

inline void close_sock(UdpSock s) {
    if (s != kBadSock) closesocket(s);
}

inline bool set_nonblocking(UdpSock s) {
    u_long nb = 1;
    return ioctlsocket(s, FIONBIO, &nb) == 0;
}

// Prevents Windows ICMP Port Unreachable errors from poisoning subsequent UDP
// recvfrom() calls with WSAECONNRESET on unconnected datagram sockets.
inline bool disable_connreset(UdpSock s) {
    if (s == kBadSock) return false;
    BOOL report = FALSE;
    DWORD bytes = 0;
    return WSAIoctl(s, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &bytes, nullptr, nullptr) == 0;
}

inline void disable_sigpipe(UdpSock) {}

inline bool is_wouldblock_err() {
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
}

inline bool is_connreset_err() {
    return WSAGetLastError() == WSAECONNRESET;
}
#else
using UdpSock = int;
inline constexpr UdpSock kBadSock = -1;
using SockLen = socklen_t;
#ifdef MSG_NOSIGNAL
inline constexpr int kSendNoSigPipeFlags = MSG_NOSIGNAL;
#else
inline constexpr int kSendNoSigPipeFlags = 0;
#endif

inline void ensure_wsa() {}

inline void close_sock(UdpSock s) {
    if (s != kBadSock) ::close(s);
}

inline bool set_nonblocking(UdpSock s) {
    const int flags = ::fcntl(s, F_GETFL, 0);
    if (flags < 0) return false;
    return ::fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}

inline bool disable_connreset(UdpSock) { return true; }

inline void disable_sigpipe(UdpSock s) {
#ifdef SO_NOSIGPIPE
    if (s != kBadSock) {
        const int one = 1;
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#else
    (void)s;
#endif
}

inline bool is_wouldblock_err() {
    return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR;
}

inline bool is_connreset_err() {
    return errno == ECONNRESET;
}
#endif

// Best-effort DSCP QoS marking (EF=46 -> TOS 0xB8, fallback CS4=32 -> TOS 0x80;
// plus macOS SO_NET_SERVICE_TYPE voice/best-effort marking).
// Passing dscp=0 clears DSCP back to BestEffort (TOS=0, NET_SERVICE_TYPE_BE) with no CS4 fallback.
// Fails silently when OS policy restricts IP_TOS / IPV6_TCLASS / SO_NET_SERVICE_TYPE.
inline bool set_dscp_qos(UdpSock s, bool ipv6 = false, uint8_t dscp = 46u) {
    if (s == kBadSock) return false;
#if defined(__APPLE__) && defined(SO_NET_SERVICE_TYPE)
    const int service_type = (dscp != 0u) ? NET_SERVICE_TYPE_VO : NET_SERVICE_TYPE_BE;
    (void)setsockopt(s, SOL_SOCKET, SO_NET_SERVICE_TYPE, &service_type, sizeof(service_type));
#endif
    const int tos_primary = static_cast<int>((dscp & 0x3Fu) << 2);
    const int tos_fallback = static_cast<int>(32u << 2); // CS4
    const bool allow_fallback = (dscp != 0u && tos_primary != tos_fallback);
    if (!ipv6) {
#ifdef IP_TOS
        if (setsockopt(s, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos_primary), sizeof(tos_primary)) == 0) {
            return true;
        }
        if (allow_fallback &&
            setsockopt(s, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&tos_fallback), sizeof(tos_fallback)) == 0) {
            return true;
        }
#else
        (void)tos_primary;
        (void)tos_fallback;
        (void)allow_fallback;
#endif
        return false;
    }
#ifdef IPV6_TCLASS
    if (setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, reinterpret_cast<const char*>(&tos_primary), sizeof(tos_primary)) == 0) {
        return true;
    }
    if (allow_fallback &&
        setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, reinterpret_cast<const char*>(&tos_fallback), sizeof(tos_fallback)) == 0) {
        return true;
    }
#else
    (void)tos_primary;
    (void)tos_fallback;
    (void)allow_fallback;
#endif
    return false;
}

// Cross-OS DSCP unmark helper: resets IP_TOS (IPv4) or IPV6_TCLASS (IPv6) back to
// BestEffort (0) on Windows, Linux, and macOS when a broken ISP/router blackholes
// DSCP-marked UDP traffic either at match start or mid-match.
inline bool clear_dscp_qos(UdpSock s, bool ipv6 = false) {
    return set_dscp_qos(s, ipv6, 0u);
}

// Cross-OS QoS auto-unmark state machine (BrawlOnline #770 parity):
// - Unmarks DSCP if zero inbound WAN packets arrive within 3.0 s after mark.
// - Also unmarks DSCP mid-match if outbound WAN traffic waits >= 500 ms without
//   any inbound packet (guards ISP/Wi-Fi AP mid-match DSCP EF blackholing).
struct QosSilenceUnmarkTracker {
    static constexpr uint64_t kInitialSilenceUnmarkUs = 3'000'000ull;
    static constexpr uint64_t kMidMatchSilenceUnmarkUs = 500'000ull;

    enum class Trigger : uint8_t {
        kNone = 0,
        kInitialSilence = 1,
        kMidMatchSilence = 2,
    };

    bool active = false;
    bool seen_inbound_rx = false;
    uint64_t marked_us = 0u;
    uint64_t last_rx_us = 0u;
    uint64_t wait_since_us = 0u;
    Trigger last_trigger = Trigger::kNone;

    void arm(uint64_t now_us) noexcept {
        active = true;
        seen_inbound_rx = false;
        marked_us = now_us;
        last_rx_us = 0u;
        wait_since_us = 0u;
        last_trigger = Trigger::kNone;
    }

    void reset() noexcept {
        active = false;
        seen_inbound_rx = false;
        marked_us = 0u;
        last_rx_us = 0u;
        wait_since_us = 0u;
        last_trigger = Trigger::kNone;
    }

    bool needs_tx_timestamp() const noexcept {
        return active && seen_inbound_rx && wait_since_us == 0u;
    }

    void note_tx(uint64_t now_us) noexcept {
        if (needs_tx_timestamp()) {
            wait_since_us = now_us;
        }
    }

    void note_rx(uint64_t now_us) noexcept {
        seen_inbound_rx = true;
        last_rx_us = now_us;
        wait_since_us = 0u;
    }

    Trigger evaluate(uint64_t now_us) noexcept {
        if (!active) return Trigger::kNone;
        if (!seen_inbound_rx) {
            if (now_us >= marked_us && (now_us - marked_us) >= kInitialSilenceUnmarkUs) {
                active = false;
                wait_since_us = 0u;
                last_trigger = Trigger::kInitialSilence;
                return Trigger::kInitialSilence;
            }
            return Trigger::kNone;
        }
        if (wait_since_us != 0u && now_us >= wait_since_us &&
            (now_us - wait_since_us) >= kMidMatchSilenceUnmarkUs) {
            active = false;
            wait_since_us = 0u;
            last_trigger = Trigger::kMidMatchSilence;
            return Trigger::kMidMatchSilence;
        }
        return Trigger::kNone;
    }
};

// Applies real-time netplay socket tuning: disables Windows SIO_UDP_CONNRESET and
// POSIX SIGPIPE, sizes SO_RCVBUF/SO_SNDBUF up to `buf_bytes` (default 1 MiB with
// graceful 512 KiB / 256 KiB fallback), and optionally applies best-effort DSCP QoS.
inline void tune_realtime_udp_socket(UdpSock s,
                                     bool ipv6 = false,
                                     int buf_bytes = 1024 * 1024,
                                     bool apply_dscp = true) {
    if (s == kBadSock) return;
    disable_connreset(s);
    disable_sigpipe(s);
    const std::array<int, 3> candidates = {
        std::clamp(buf_bytes, 64 * 1024, 4 * 1024 * 1024),
        512 * 1024,
        256 * 1024,
    };
    for (int sz : candidates) {
        if (setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&sz), sizeof(sz)) == 0) {
            break;
        }
    }
    for (int sz : candidates) {
        if (setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sz), sizeof(sz)) == 0) {
            break;
        }
    }
    if (apply_dscp) {
        (void)set_dscp_qos(s, ipv6, 46u);
    }
}

inline bool is_wildcard_bind_host(std::string_view host) {
    return host.empty() || host == "0.0.0.0" || host == "*";
}

inline bool is_wildcard_bind_host6(std::string_view host) {
    return host.empty() || host == "::" || host == "[::]" || host == "*";
}

inline bool host_has_unsafe_chars(std::string_view host) {
    for (unsigned char c : host) {
        if (c <= 0x20u || c >= 0x7Fu) return true;
    }
    return false;
}

inline bool is_localhost_name(std::string_view host) {
    if (host.size() != 9u) return false;
    static constexpr char kRef[] = "localhost";
    for (size_t i = 0; i < 9u; ++i) {
        if (std::tolower(static_cast<unsigned char>(host[i])) != static_cast<unsigned char>(kRef[i])) {
            return false;
        }
    }
    return true;
}

inline std::string strip_ipv6_brackets(std::string_view host) {
    if (host.size() >= 2u && host.front() == '[' && host.back() == ']') {
        return std::string(host.substr(1u, host.size() - 2u));
    }
    return std::string(host);
}

inline bool is_numeric_ipv4(std::string_view host) {
    if (host.empty() || host.size() > 15u || host_has_unsafe_chars(host)) return false;
    char buf[16]{};
    std::memcpy(buf, host.data(), host.size());
    in_addr a{};
    return inet_pton(AF_INET, buf, &a) == 1;
}

inline bool is_numeric_ipv6(std::string_view host) {
    std::string_view clean = host;
    if (clean.size() >= 2u && clean.front() == '[' && clean.back() == ']') {
        clean = clean.substr(1u, clean.size() - 2u);
    }
    if (clean.empty() || clean.size() > 45u || host_has_unsafe_chars(clean)) return false;
    char buf[48]{};
    std::memcpy(buf, clean.data(), clean.size());
    in6_addr a{};
    return inet_pton(AF_INET6, buf, &a) == 1;
}

namespace detail {

struct DnsCacheEntry {
    std::string key;
    bool ipv6 = false;
    bool ok = false;
    uint32_t ipv4_be = 0;
    std::array<uint8_t, 16> ipv6_bytes{};
    uint64_t expires_us = 0;
};

struct DnsCache {
    static constexpr size_t kMaxEntries = 64u;
    static constexpr uint64_t kPositiveTtlUs = 60'000'000ull;
    static constexpr uint64_t kNegativeTtlUs = 5'000'000ull;

    std::mutex mutex;
    std::vector<DnsCacheEntry> entries;

    bool lookup(std::string_view key, bool ipv6, uint64_t now_us, DnsCacheEntry& out) {
        std::lock_guard lock(mutex);
        for (const auto& e : entries) {
            if (e.ipv6 == ipv6 && e.key == key && now_us < e.expires_us) {
                out = e;
                return true;
            }
        }
        return false;
    }

    void store(const DnsCacheEntry& entry) {
        std::lock_guard lock(mutex);
        for (auto& e : entries) {
            if (e.ipv6 == entry.ipv6 && e.key == entry.key) {
                e = entry;
                return;
            }
        }
        if (entries.size() >= kMaxEntries) {
            entries.erase(entries.begin());
        }
        entries.push_back(entry);
    }
};

inline DnsCache& global_dns_cache() {
    // Intentionally immortal so detached DNS workers completing near process exit
    // never touch a destroyed cache object.
    static auto* const cache = new DnsCache();
    return *cache;
}

struct AsyncDnsResult {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    uint32_t ipv4_be = 0;
    std::array<uint8_t, 16> ipv6_bytes{};
};

inline constexpr uint32_t kMaxInFlightDnsLookups = 8u;

inline std::atomic<uint32_t>& in_flight_dns_count() {
    // Intentionally immortal so detached DNS workers exiting near shutdown never hit UAF.
    static auto* const count = new std::atomic<uint32_t>(0u);
    return *count;
}

inline bool try_acquire_dns_slot() noexcept {
    auto& count = in_flight_dns_count();
    uint32_t cur = count.load(std::memory_order_relaxed);
    while (cur < kMaxInFlightDnsLookups) {
        if (count.compare_exchange_weak(cur, cur + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

inline void release_dns_slot() noexcept {
    auto& count = in_flight_dns_count();
    uint32_t cur = count.load(std::memory_order_relaxed);
    while (cur > 0u) {
        if (count.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

struct DnsSlotGuard {
    ~DnsSlotGuard() noexcept { release_dns_slot(); }
};

} // namespace detail

// Bounded-timeout IPv4 resolution: numeric literals, wildcards, and "localhost"
// resolve synchronously in nanoseconds without touching DNS; hostnames run on a
// detached background thread with a bounded wait and TTL cache so broken DNS or
// captive-portal Wi-Fi can never stall the main/game thread.
inline bool resolve_ipv4_bounded(const std::string& host,
                                 uint16_t port,
                                 sockaddr_in& out,
                                 std::string& err,
                                 uint32_t timeout_ms = 500u,
                                 const char* err_prefix = "failed to resolve IPv4 host: ") {
    std::memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    if (is_wildcard_bind_host(host)) {
        out.sin_addr.s_addr = htonl(INADDR_ANY);
        return true;
    }
    if (host_has_unsafe_chars(host) || host.size() > 255u) {
        err = std::string(err_prefix) + host;
        return false;
    }
    if (is_localhost_name(host)) {
        out.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return true;
    }
    if (inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1) {
        return true;
    }

    const uint64_t now_us = steady_now_us();
    detail::DnsCacheEntry cached{};
    if (detail::global_dns_cache().lookup(host, /*ipv6=*/false, now_us, cached)) {
        if (!cached.ok) {
            err = std::string(err_prefix) + host;
            return false;
        }
        out.sin_addr.s_addr = cached.ipv4_be;
        return true;
    }

    if (timeout_ms == 0u) {
        err = std::string(err_prefix) + host;
        return false;
    }

    auto state = std::make_shared<detail::AsyncDnsResult>();
    if (!detail::try_acquire_dns_slot()) {
        err = std::string(err_prefix) + host + " (DNS concurrency limit)";
        return false;
    }
    try {
        std::thread([host, state] {
            detail::DnsSlotGuard slot_guard{};
            ensure_wsa();
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        bool ok = false;
        uint32_t ipv4_be = 0u;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
            for (const addrinfo* r = res; r; r = r->ai_next) {
                if (r->ai_family == AF_INET && r->ai_addr && r->ai_addrlen >= sizeof(sockaddr_in)) {
                    ipv4_be = reinterpret_cast<const sockaddr_in*>(r->ai_addr)->sin_addr.s_addr;
                    ok = true;
                    break;
                }
            }
            freeaddrinfo(res);
        }
        const uint64_t done_us = steady_now_us();
        detail::DnsCacheEntry entry{};
        entry.key = host;
        entry.ipv6 = false;
        entry.ok = ok;
        entry.ipv4_be = ipv4_be;
        entry.expires_us = done_us + (ok ? detail::DnsCache::kPositiveTtlUs : detail::DnsCache::kNegativeTtlUs);
        detail::global_dns_cache().store(entry);
        {
            std::lock_guard lock(state->mutex);
            state->ok = ok;
            state->ipv4_be = ipv4_be;
            state->done = true;
        }
        state->cv.notify_all();
        }).detach();
    } catch (...) {
        detail::release_dns_slot();
        err = std::string(err_prefix) + host + " (DNS worker failed)";
        return false;
    }

    std::unique_lock lock(state->mutex);
    const bool finished =
        state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return state->done; });
    if (!finished) {
        err = std::string(err_prefix) + host + " (DNS timeout)";
        return false;
    }
    if (!state->ok) {
        err = std::string(err_prefix) + host;
        return false;
    }
    out.sin_addr.s_addr = state->ipv4_be;
    return true;
}

// Backward-compatible IPv4 resolver with strictly bounded DNS timeout (1500 ms).
inline bool resolve_ipv4(const std::string& host, uint16_t port, sockaddr_in& out, std::string& err,
                         const char* err_prefix = "failed to resolve IPv4 host: ") {
    return resolve_ipv4_bounded(host, port, out, err, 1500u, err_prefix);
}

// Bounded-timeout IPv6 resolution: numeric literals, bracketed literals, wildcards,
// and "localhost" resolve synchronously with zero DNS traffic; hostnames resolve on
// a detached background worker with bounded timeout and TTL cache.
inline bool resolve_ipv6_bounded(const std::string& host,
                                 uint16_t port,
                                 sockaddr_in6& out,
                                 std::string& err,
                                 uint32_t timeout_ms = 500u,
                                 const char* err_prefix = "failed to resolve IPv6 host: ") {
    std::memset(&out, 0, sizeof(out));
    out.sin6_family = AF_INET6;
    out.sin6_port = htons(port);

    const std::string clean = strip_ipv6_brackets(host);
    if (is_wildcard_bind_host6(clean)) {
        out.sin6_addr = in6addr_any;
        return true;
    }
    if (host_has_unsafe_chars(clean) || clean.size() > 255u) {
        err = std::string(err_prefix) + host;
        return false;
    }
    if (is_localhost_name(clean)) {
        out.sin6_addr = in6addr_loopback;
        return true;
    }
    if (inet_pton(AF_INET6, clean.c_str(), &out.sin6_addr) == 1) {
        return true;
    }

    const uint64_t now_us = steady_now_us();
    detail::DnsCacheEntry cached{};
    if (detail::global_dns_cache().lookup(clean, /*ipv6=*/true, now_us, cached)) {
        if (!cached.ok) {
            err = std::string(err_prefix) + host;
            return false;
        }
        std::memcpy(&out.sin6_addr, cached.ipv6_bytes.data(), 16u);
        return true;
    }

    if (timeout_ms == 0u) {
        err = std::string(err_prefix) + host;
        return false;
    }

    auto state = std::make_shared<detail::AsyncDnsResult>();
    if (!detail::try_acquire_dns_slot()) {
        err = std::string(err_prefix) + host + " (DNS concurrency limit)";
        return false;
    }
    try {
        std::thread([clean, state] {
            detail::DnsSlotGuard slot_guard{};
            ensure_wsa();
        addrinfo hints{};
        hints.ai_family = AF_INET6;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo* res = nullptr;
        bool ok = false;
        std::array<uint8_t, 16> bytes{};
        if (getaddrinfo(clean.c_str(), nullptr, &hints, &res) == 0 && res) {
            for (const addrinfo* r = res; r; r = r->ai_next) {
                if (r->ai_family == AF_INET6 && r->ai_addr && r->ai_addrlen >= sizeof(sockaddr_in6)) {
                    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(r->ai_addr);
                    std::memcpy(bytes.data(), &sin6->sin6_addr, 16u);
                    ok = true;
                    break;
                }
            }
            freeaddrinfo(res);
        }
        const uint64_t done_us = steady_now_us();
        detail::DnsCacheEntry entry{};
        entry.key = clean;
        entry.ipv6 = true;
        entry.ok = ok;
        entry.ipv6_bytes = bytes;
        entry.expires_us = done_us + (ok ? detail::DnsCache::kPositiveTtlUs : detail::DnsCache::kNegativeTtlUs);
        detail::global_dns_cache().store(entry);
        {
            std::lock_guard lock(state->mutex);
            state->ok = ok;
            state->ipv6_bytes = bytes;
            state->done = true;
        }
        state->cv.notify_all();
        }).detach();
    } catch (...) {
        detail::release_dns_slot();
        err = std::string(err_prefix) + host + " (DNS worker failed)";
        return false;
    }

    std::unique_lock lock(state->mutex);
    const bool finished =
        state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return state->done; });
    if (!finished) {
        err = std::string(err_prefix) + host + " (DNS timeout)";
        return false;
    }
    if (!state->ok) {
        err = std::string(err_prefix) + host;
        return false;
    }
    std::memcpy(&out.sin6_addr, state->ipv6_bytes.data(), 16u);
    return true;
}

// Pre-close / pre-handshake IP_TTL=2 router pinhole opener:
// Sends a 1-byte zero datagram with IP_TTL=ttl (default 2) so our local NAT
// creates a pinhole toward `dst` while the packet expires past hop 2 before
// reaching the remote peer's router (preventing premature remote-NAT port
// lockouts). Strictly skips loopback/zero endpoints, only transmits if
// setsockopt(IP_TTL) succeeds, and always restores the previous socket TTL.
inline bool send_ttl_router_opener(UdpSock sock, const sockaddr_in& dst, int ttl = 2) {
    if (sock == kBadSock || dst.sin_family != AF_INET || dst.sin_addr.s_addr == 0u || dst.sin_port == 0u) {
        return false;
    }
    if ((ntohl(dst.sin_addr.s_addr) >> 24) == 127u) {
        return false;
    }
    if (ttl < 1 || ttl > 8) ttl = 2;

    int prev_ttl = 0;
    SockLen tlen = sizeof(prev_ttl);
    if (getsockopt(sock, IPPROTO_IP, IP_TTL, reinterpret_cast<char*>(&prev_ttl), &tlen) != 0 || prev_ttl <= 0) {
        prev_ttl = 64;
    }
    if (setsockopt(sock, IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl)) != 0) {
        return false;
    }
    const uint8_t zero = 0u;
    const int sent = static_cast<int>(
        sendto(sock, reinterpret_cast<const char*>(&zero), 1, kSendNoSigPipeFlags,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)));
    setsockopt(sock, IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&prev_ttl), sizeof(prev_ttl));
    return sent == 1;
}

inline std::string ipv4_be_to_string(uint32_t ipv4_be) {
    if (ipv4_be == 0) return {};
    in_addr a{};
    a.s_addr = ipv4_be;
    char buf[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &a, buf, sizeof(buf))) return {};
    return std::string(buf);
}

inline uint32_t string_to_ipv4_be(const std::string& host) {
    if (host.empty() || host.size() > 15u || host_has_unsafe_chars(host)) return 0u;
    in_addr a{};
    if (inet_pton(AF_INET, host.c_str(), &a) != 1) return 0u;
    return a.s_addr;
}

inline bool sockaddr_ipv4_equal(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_family == AF_INET && b.sin_family == AF_INET &&
           a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

} // namespace wiiunet::udp
