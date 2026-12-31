#include "wiiunet/nat_traversal.h"

#include "wiiunet/udp_socket.h"
#include "wiiunet/wire_io_ext.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <iphlpapi.h>
#else
#if defined(__linux__) || defined(__APPLE__)
#include <ifaddrs.h>
#include <net/if.h>
#endif
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/time.h>
#endif

namespace wiiunet {
namespace {

using udp::SockLen;
using udp::UdpSock;
using udp::close_sock;
using udp::disable_connreset;
using udp::disable_sigpipe;
using udp::ensure_wsa;
using udp::ipv4_be_to_string;
using udp::kBadSock;
using udp::kSendNoSigPipeFlags;
using udp::set_nonblocking;
using udp::steady_now_us;

#ifdef _WIN32
int last_sock_err() { return WSAGetLastError(); }
bool sock_err_refused(int e) { return e == WSAECONNRESET || e == WSAECONNREFUSED; }
bool sock_err_in_progress(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
#else
int last_sock_err() { return errno; }
bool sock_err_refused(int e) { return e == ECONNREFUSED; }
bool sock_err_in_progress(int e) { return e == EINPROGRESS || e == EWOULDBLOCK || e == EAGAIN; }
#endif

inline bool aborted(const std::atomic<bool>* flag) {
    return flag != nullptr && flag->load(std::memory_order_acquire);
}

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string_view trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

bool has_ctrl_chars(std::string_view s) {
    for (unsigned char c : s) {
        if (c < 0x20u || c == 0x7Fu) return true;
    }
    return false;
}

// Overflow-safe strict non-negative ASCII integer parser (zero std::atoi UB).
bool parse_bounded_u64(std::string_view sv, uint64_t min_val, uint64_t max_val, uint64_t& out) {
    sv = trim_ascii(sv);
    if (sv.empty() || sv.size() > 20u) return false;
    uint64_t acc = 0u;
    for (char ch : sv) {
        if (ch < '0' || ch > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (acc > ((std::numeric_limits<uint64_t>::max)() - digit) / 10u) return false;
        acc = acc * 10u + digit;
    }
    if (acc < min_val || acc > max_val) return false;
    out = acc;
    return true;
}

bool parse_leading_u64(std::string_view sv, uint64_t min_val, uint64_t max_val, uint64_t& out) {
    sv = trim_ascii(sv);
    size_t digits = 0u;
    while (digits < sv.size() && sv[digits] >= '0' && sv[digits] <= '9') ++digits;
    if (digits == 0u) return false;
    return parse_bounded_u64(sv.substr(0u, digits), min_val, max_val, out);
}

bool is_xml_tag_delim(char c) {
    return c == '>' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool extract_xml_tag(std::string_view xml, std::string_view tag_name, std::string& out_value) {
    if (xml.empty() || tag_name.empty()) return false;
    const std::string lower_xml = to_lower_ascii(xml);
    const std::string lower_tag = to_lower_ascii(tag_name);
    const std::string open_prefix = "<" + lower_tag;
    const std::string close_tag = "</" + lower_tag + ">";

    size_t search_pos = 0u;
    while (search_pos < lower_xml.size()) {
        const size_t start = lower_xml.find(open_prefix, search_pos);
        if (start == std::string::npos) return false;
        const size_t after = start + open_prefix.size();
        if (after >= lower_xml.size()) return false;
        if (!is_xml_tag_delim(lower_xml[after])) {
            search_pos = after;
            continue;
        }
        const size_t gt = lower_xml.find('>', after);
        if (gt == std::string::npos) return false;
        // Skip self-closing elements like <tag/> or <tag attr="1" />.
        if (gt > start && lower_xml[gt - 1u] == '/') {
            search_pos = gt + 1u;
            continue;
        }
        const size_t body_pos = gt + 1u;
        const size_t end = lower_xml.find(close_tag, body_pos);
        if (end == std::string::npos || end < body_pos) return false;
        out_value = std::string(trim_ascii(xml.substr(body_pos, end - body_pos)));
        return true;
    }
    return false;
}

// Extracts an XML tag ignoring optional namespace prefix (e.g. <u:errorCode> or <errorCode>).
bool extract_xml_tag_any_ns(std::string_view xml, std::string_view local_name, std::string& out_value) {
    if (extract_xml_tag(xml, local_name, out_value)) return true;
    if (xml.empty() || local_name.empty()) return false;
    const std::string lower_xml = to_lower_ascii(xml);
    const std::string suffix = ":" + to_lower_ascii(local_name);
    size_t pos = 0u;
    while ((pos = lower_xml.find(suffix, pos)) != std::string::npos) {
        size_t lt = pos;
        bool valid_ns = true;
        while (lt > 0u && lower_xml[lt - 1u] != '<') {
            --lt;
            const unsigned char c = static_cast<unsigned char>(lower_xml[lt]);
            if (!(std::isalnum(c) || c == '_' || c == '-')) {
                valid_ns = false;
                break;
            }
        }
        if (valid_ns && lt > 0u && lower_xml[lt - 1u] == '<') {
            const size_t after = pos + suffix.size();
            if (after < lower_xml.size() && is_xml_tag_delim(lower_xml[after])) {
                const size_t gt = lower_xml.find('>', after);
                if (gt != std::string::npos && !(gt > after && lower_xml[gt - 1u] == '/')) {
                    const std::string full_tag = lower_xml.substr(lt, after - lt);
                    const std::string close = "</" + full_tag + ">";
                    const size_t end = lower_xml.find(close, gt + 1u);
                    if (end != std::string::npos && end >= gt + 1u) {
                        out_value = std::string(trim_ascii(xml.substr(gt + 1u, end - (gt + 1u))));
                        return true;
                    }
                }
            }
        }
        pos += suffix.size();
    }
    return false;
}

std::string resolve_relative_url(std::string_view base_url, std::string_view rel) {
    const std::string_view trimmed = trim_ascii(rel);
    if (trimmed.empty()) return {};
    const std::string low = to_lower_ascii(trimmed);
    if (low.rfind("http://", 0) == 0) {
        return std::string(trimmed);
    }
    ParsedHttpUrl base{};
    if (!parse_http_url(base_url, base)) return {};
    std::string origin = "http://";
    if (base.is_ipv6) {
        origin += "[" + base.host + "]";
    } else {
        origin += base.host;
    }
    if (base.port != 80u) {
        origin += ":" + std::to_string(base.port);
    }
    if (trimmed.front() == '/') {
        return origin + std::string(trimmed);
    }
    std::string dir = base.path;
    const size_t slash = dir.rfind('/');
    if (slash == std::string::npos) {
        dir = "/";
    } else {
        dir.resize(slash + 1u);
    }
    return origin + dir + std::string(trimmed);
}

std::string xml_escape(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:
            if (static_cast<unsigned char>(c) >= 0x20u && static_cast<unsigned char>(c) < 0x7Fu) {
                out.push_back(c);
            }
            break;
        }
    }
    return out;
}

bool wait_socket_ready(UdpSock s, bool for_write, uint32_t timeout_ms) {
    if (s == kBadSock) return false;
#ifdef _WIN32
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(s, &fds);
    timeval tv{};
    tv.tv_sec = static_cast<long>(timeout_ms / 1000u);
    tv.tv_usec = static_cast<long>((timeout_ms % 1000u) * 1000u);
    const int r = select(0, for_write ? nullptr : &fds, for_write ? &fds : nullptr, nullptr, &tv);
    return r > 0;
#else
    pollfd pfd{};
    pfd.fd = s;
    pfd.events = for_write ? POLLOUT : POLLIN;
    pfd.revents = 0;
    const int clamped_ms = static_cast<int>(std::min<uint32_t>(timeout_ms, 60000u));
    const int r = ::poll(&pfd, 1, clamped_ms);
    return r > 0 && (pfd.revents & (for_write ? POLLOUT : POLLIN)) != 0;
#endif
}

bool parse_ipv4_literal_be(std::string_view host, uint32_t& out_ipv4_be) {
    out_ipv4_be = 0u;
    if (host.empty() || host.size() > 15u || has_ctrl_chars(host)) return false;
    std::string s(host);
    in_addr a{};
    if (inet_pton(AF_INET, s.c_str(), &a) != 1) return false;
    out_ipv4_be = a.s_addr;
    return true;
}

bool same_ipv4_slash24(uint32_t a_be, uint32_t b_be) {
    return (ntohl(a_be) & 0xFFFFFF00u) == (ntohl(b_be) & 0xFFFFFF00u);
}

bool is_http_200_response(std::string_view raw) {
    const size_t eol = raw.find('\n');
    if (eol == std::string_view::npos) return false;
    const std::string line = to_lower_ascii(trim_ascii(raw.substr(0u, eol)));
    return line.rfind("http/1.", 0u) == 0u && line.find(" 200") != std::string::npos;
}

// Minimal bounded-timeout HTTP/1.1 TCP client for local router UPnP XML & SOAP.
// Enforces strict SSRF guard (RFC1918 LAN IPv4 literals only - blocks loopback
// 127.0.0.0/8, link-local/metadata 169.254.0.0/16, DNS hostnames, and public WAN),
// optional SSDP responder IP pinning, and short abort-aware polling slices.
bool http_exchange_local(const ParsedHttpUrl& url,
                         std::string_view request,
                         std::string& out_response,
                         std::string* out_local_ip,
                         uint32_t timeout_ms,
                         const std::atomic<bool>* abort_flag = nullptr,
                         uint32_t pinned_ipv4_be = 0u,
                         bool allow_loopback_test = false) {
    out_response.clear();
    if (aborted(abort_flag)) return false;
    ensure_wsa();

    const uint32_t bounded_timeout = std::clamp<uint32_t>(timeout_ms, 50u, 3000u);
    const uint64_t deadline_us = steady_now_us() + uint64_t(bounded_timeout) * 1000ull;

    if (url.is_ipv6 || url.port == 0u) return false;
    uint32_t dst_ip_be = 0u;
    // Strict literal IPv4 parsing (no DNS lookups on SSDP/IGD URLs to prevent DNS rebinding).
    if (!parse_ipv4_literal_be(url.host, dst_ip_be)) {
        return false;
    }
    // SSRF guard: block loopback (127.0.0.0/8), link-local/metadata (169.254.0.0/16),
    // unspecified (0.0.0.0/8), multicast, and public WAN addresses.
    const bool allowed_ip = allow_loopback_test
                                ? (is_allowed_igd_ipv4_addr(dst_ip_be) || is_loopback_ipv4_addr(dst_ip_be))
                                : is_allowed_igd_ipv4_addr(dst_ip_be);
    if (!allowed_ip) {
        return false;
    }
    if (pinned_ipv4_be != 0u && dst_ip_be != pinned_ipv4_be) {
        return false;
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(url.port);
    dst.sin_addr.s_addr = dst_ip_be;
    if (aborted(abort_flag)) return false;

    UdpSock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kBadSock) return false;
    disable_sigpipe(s);
    if (!set_nonblocking(s)) {
        close_sock(s);
        return false;
    }

    int cr = connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
    if (cr != 0) {
        if (!sock_err_in_progress(last_sock_err())) {
            close_sock(s);
            return false;
        }
        bool connected = false;
        while (!connected) {
            if (aborted(abort_flag)) {
                close_sock(s);
                return false;
            }
            const uint64_t now = steady_now_us();
            if (now >= deadline_us) {
                close_sock(s);
                return false;
            }
            const uint32_t rem_ms = static_cast<uint32_t>(std::max<uint64_t>(1ull, (deadline_us - now + 999ull) / 1000ull));
            const uint32_t slice_ms = abort_flag ? std::min<uint32_t>(rem_ms, 10u) : rem_ms;
            if (wait_socket_ready(s, /*for_write=*/true, slice_ms)) {
                connected = true;
            }
        }
        int so_err = 0;
        SockLen slen = sizeof(so_err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &slen) != 0 || so_err != 0) {
            close_sock(s);
            return false;
        }
    }

    if (out_local_ip) {
        sockaddr_in local{};
        SockLen llen = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &llen) == 0 && local.sin_addr.s_addr != 0u) {
            *out_local_ip = ipv4_be_to_string(local.sin_addr.s_addr);
        }
    }

    // Send full HTTP request within deadline.
    size_t sent_total = 0u;
    while (sent_total < request.size()) {
        if (aborted(abort_flag)) {
            close_sock(s);
            return false;
        }
        const uint64_t now = steady_now_us();
        if (now >= deadline_us) {
            close_sock(s);
            return false;
        }
        const int n = static_cast<int>(
            send(s, request.data() + sent_total, static_cast<int>(request.size() - sent_total), kSendNoSigPipeFlags));
        if (n > 0) {
            sent_total += static_cast<size_t>(n);
        } else if (sock_err_in_progress(last_sock_err())) {
            const uint32_t rem_ms = static_cast<uint32_t>(std::max<uint64_t>(1ull, (deadline_us - now) / 1000ull));
            const uint32_t slice_ms = abort_flag ? std::min<uint32_t>(rem_ms, 10u) : rem_ms;
            wait_socket_ready(s, /*for_write=*/true, slice_ms);
        } else {
            close_sock(s);
            return false;
        }
    }

    // Receive up to 64 KiB response within deadline.
    constexpr size_t kMaxHttpBytes = 65536u;
    char buf[4096];
    while (out_response.size() < kMaxHttpBytes) {
        if (aborted(abort_flag)) break;
        const uint64_t now = steady_now_us();
        if (now >= deadline_us) break;
        const uint32_t rem_ms = static_cast<uint32_t>(std::max<uint64_t>(1ull, (deadline_us - now) / 1000ull));
        const uint32_t slice_ms = abort_flag ? std::min<uint32_t>(rem_ms, 10u) : rem_ms;
        if (!wait_socket_ready(s, /*for_write=*/false, slice_ms)) continue;
        const int n = static_cast<int>(recv(s, buf, sizeof(buf), 0));
        if (n > 0) {
            const size_t take = std::min<size_t>(static_cast<size_t>(n), kMaxHttpBytes - out_response.size());
            out_response.append(buf, take);
            // Stop early if Content-Length is satisfied.
            const size_t hdr_end = out_response.find("\r\n\r\n");
            if (hdr_end != std::string::npos) {
                const std::string hdr_low = to_lower_ascii(std::string_view(out_response).substr(0u, hdr_end));
                const size_t cl_pos = hdr_low.find("content-length:");
                if (cl_pos != std::string::npos) {
                    const size_t val_start = cl_pos + 15u;
                    const size_t val_end = hdr_low.find("\r\n", val_start);
                    const size_t val_len = (val_end == std::string::npos) ? std::string_view::npos : (val_end - val_start);
                    const std::string_view cl_sv = trim_ascii(std::string_view(hdr_low).substr(val_start, val_len));
                    uint64_t cl = 0u;
                    if (parse_bounded_u64(cl_sv, 0u, kMaxHttpBytes, cl)) {
                        size_t needed = 0u;
                        if (wire::checked_add_size(hdr_end + 4u, static_cast<size_t>(cl), needed) &&
                            out_response.size() >= needed) {
                            break;
                        }
                    }
                }
            }
        } else if (n == 0) {
            break;
        } else if (!sock_err_in_progress(last_sock_err())) {
            break;
        }
    }

    close_sock(s);
    return !out_response.empty() && !aborted(abort_flag);
}

bool natpmp_or_pcp_udp_exchange(uint32_t gateway_ipv4_be,
                                uint16_t server_port,
                                const uint8_t* req,
                                size_t req_len,
                                uint8_t* resp,
                                size_t resp_cap,
                                size_t& out_resp_len,
                                int tries,
                                uint32_t first_wait_ms,
                                uint8_t expected_ver,
                                uint8_t expected_op_byte,
                                const std::atomic<bool>* abort_flag = nullptr,
                                const NetworkAdapterInfo* chosen_adapter = nullptr) {
    out_resp_len = 0u;
    if (gateway_ipv4_be == 0u || server_port == 0u || !req || req_len == 0u || !resp || resp_cap == 0u) return false;
    if (aborted(abort_flag)) return false;
    ensure_wsa();

    UdpSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) return false;
    disable_sigpipe(s);
    set_nonblocking(s);
    if (chosen_adapter && !is_loopback_ipv4_addr(gateway_ipv4_be)) {
        (void)apply_chosen_adapter(static_cast<uintptr_t>(s), *chosen_adapter, false);
    }

    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(server_port);
    to.sin_addr.s_addr = gateway_ipv4_be;
    // Connected UDP socket: receives ICMP Port Unreachable immediately if router lacks port 5351.
    if (connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) != 0) {
        close_sock(s);
        return false;
    }

    uint32_t wait_ms = std::max<uint32_t>(30u, first_wait_ms);
    const int n_tries = std::clamp(tries, 1, 5);
    bool got = false;
    for (int t = 0; t < n_tries && !got && !aborted(abort_flag); ++t, wait_ms = std::min<uint32_t>(wait_ms * 2u, 1500u)) {
        if (send(s, reinterpret_cast<const char*>(req), static_cast<int>(req_len), kSendNoSigPipeFlags) < 0) {
            break;
        }
        const uint64_t deadline_us = steady_now_us() + uint64_t(wait_ms) * 1000ull;
        while (!got && !aborted(abort_flag)) {
            const uint64_t now = steady_now_us();
            if (now >= deadline_us) break;
            const uint32_t rem_ms = static_cast<uint32_t>(std::max<uint64_t>(1ull, (deadline_us - now) / 1000ull));
            const uint32_t slice_ms = abort_flag ? std::min<uint32_t>(rem_ms, 10u) : rem_ms;
            if (!wait_socket_ready(s, /*for_write=*/false, slice_ms)) continue;
            std::array<uint8_t, 128> buf{};
            const int n = static_cast<int>(recv(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0));
            if (n < 0) {
                if (sock_err_refused(last_sock_err())) {
                    close_sock(s);
                    return false;
                }
                continue;
            }
            if (n < 4) continue;
            if (buf[0] != expected_ver || buf[1] != expected_op_byte) continue;
            out_resp_len = std::min<size_t>(static_cast<size_t>(n), resp_cap);
            std::memcpy(resp, buf.data(), out_resp_len);
            got = true;
        }
    }
    close_sock(s);
    return got;
}

uint32_t detect_local_ipv4_toward(uint32_t dst_ipv4_be) {
    ensure_wsa();
    UdpSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) return 0u;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(5351u);
    to.sin_addr.s_addr = dst_ipv4_be;
    uint32_t local_ip = 0u;
    if (connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == 0) {
        sockaddr_in loc{};
        SockLen len = sizeof(loc);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&loc), &len) == 0) {
            local_ip = loc.sin_addr.s_addr;
        }
    }
    close_sock(s);
    return local_ip;
}

bool parse_igd_description_xml_internal(std::string_view xml,
                                        std::string_view base_url,
                                        IgdServiceInfo& out,
                                        bool allow_loopback_test);

bool upnp_discover_igd_internal(IgdServiceInfo& out_service,
                                std::string& out_lan_ip,
                                uint32_t timeout_ms,
                                const std::atomic<bool>* abort_flag,
                                bool allow_loopback_test = false,
                                uint32_t ssdp_dst_ipv4_be = 0u,
                                uint16_t ssdp_dst_port = 1900u,
                                const NetworkAdapterInfo* chosen_adapter = nullptr) {
    out_service = IgdServiceInfo{};
    out_lan_ip.clear();
    if (!allow_loopback_test && nat_traversal_env_disabled()) return false;
    if (aborted(abort_flag)) return false;
    if (allow_loopback_test && (!is_loopback_ipv4_addr(ssdp_dst_ipv4_be) || ssdp_dst_port == 0u)) {
        return false;
    }
    ensure_wsa();

    uint32_t default_gw_be = 0u;
    uint32_t local_toward_gw_be = 0u;
    std::vector<uint32_t> iface_plan;
    uint32_t chosen_ip_be = 0u;
    if (!allow_loopback_test) {
        if (chosen_adapter && !chosen_adapter->address.empty()) {
            in_addr ca{};
            if (inet_pton(AF_INET, chosen_adapter->address.c_str(), &ca) == 1 && !is_loopback_ipv4_addr(ca.s_addr)) {
                chosen_ip_be = ca.s_addr;
            }
        }
        (void)detect_default_gateway_ipv4(default_gw_be, chosen_adapter ? chosen_adapter->if_index : 0u);
        if (!is_allowed_igd_ipv4_addr(default_gw_be)) {
            default_gw_be = 0u;
        }
        if (chosen_ip_be != 0u) {
            local_toward_gw_be = chosen_ip_be;
            iface_plan.push_back(chosen_ip_be);
        } else {
            if (default_gw_be != 0u) {
                local_toward_gw_be = detect_local_ipv4_toward(default_gw_be);
                if (is_loopback_ipv4_addr(local_toward_gw_be)) {
                    local_toward_gw_be = 0u;
                }
            }
            iface_plan = build_upnp_ssdp_interface_plan(local_toward_gw_be, enumerate_rfc1918_ipv4_interfaces());
        }
    }

    UdpSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) return false;
    disable_connreset(s);
    disable_sigpipe(s);
    set_nonblocking(s);
    if (!allow_loopback_test && chosen_adapter) {
        (void)apply_chosen_adapter(static_cast<uintptr_t>(s), *chosen_adapter, false);
    }

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = 0;
    local.sin_addr.s_addr = allow_loopback_test ? htonl(INADDR_LOOPBACK) : htonl(INADDR_ANY);
    if (bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) {
        close_sock(s);
        return false;
    }

    sockaddr_in mcast{};
    mcast.sin_family = AF_INET;
    if (allow_loopback_test) {
        mcast.sin_port = htons(ssdp_dst_port);
        mcast.sin_addr.s_addr = ssdp_dst_ipv4_be;
    } else {
        mcast.sin_port = htons(1900u);
        inet_pton(AF_INET, "239.255.255.250", &mcast.sin_addr);
    }

    auto send_msearch_burst = [&](uint32_t mcast_iface_be) -> bool {
        if (!allow_loopback_test && mcast_iface_be != 0u) {
            (void)set_ipv4_multicast_interface(static_cast<uintptr_t>(s), mcast_iface_be);
        }
        for (const char* st : kUpnpSsdpSearchTargets) {
            if (aborted(abort_flag)) return false;
            const std::string req = build_ssdp_msearch(st, 1);
            sendto(s, req.data(), static_cast<int>(req.size()), kSendNoSigPipeFlags,
                   reinterpret_cast<const sockaddr*>(&mcast), sizeof(mcast));
        }
        return true;
    };

    bool fallback_sent = false;
    uint64_t fallback_due_us = 0u;
    if (allow_loopback_test) {
        if (!send_msearch_burst(0u)) {
            close_sock(s);
            return false;
        }
    } else if (!iface_plan.empty()) {
        if (local_toward_gw_be != 0u) {
            // Send first on the gateway-facing local IPv4 interface via IP_MULTICAST_IF.
            if (!send_msearch_burst(iface_plan[0])) {
                close_sock(s);
                return false;
            }
            if (iface_plan.size() > 1u) {
                fallback_due_us = steady_now_us() + 350'000ull;
            } else {
                fallback_sent = true;
            }
        } else {
            // Default gateway unavailable or non-RFC1918 (e.g. VPN tunnel): probe every active LAN NIC.
            fallback_sent = true;
            for (uint32_t iface_be : iface_plan) {
                if (!send_msearch_burst(iface_be)) {
                    close_sock(s);
                    return false;
                }
            }
        }
    } else {
        fallback_sent = true;
        if (!send_msearch_burst(0u)) {
            close_sock(s);
            return false;
        }
    }

    const uint64_t deadline_us = steady_now_us() + uint64_t(std::clamp<uint32_t>(timeout_ms, 100u, 3000u)) * 1000ull;
    std::vector<std::string> seen_locations;
    char buf[4096];

    while (steady_now_us() < deadline_us && !aborted(abort_flag)) {
        const uint64_t now = steady_now_us();
        if (!allow_loopback_test && !fallback_sent && iface_plan.size() > 1u &&
            fallback_due_us != 0u && now >= fallback_due_us) {
            fallback_sent = true;
            for (size_t i = 1u; i < iface_plan.size(); ++i) {
                if (!send_msearch_burst(iface_plan[i])) {
                    close_sock(s);
                    return false;
                }
            }
        }
        const uint32_t rem_ms = static_cast<uint32_t>(std::max<uint64_t>(1ull, (deadline_us - now) / 1000ull));
        const uint32_t slice_ms = abort_flag ? std::min<uint32_t>(rem_ms, 10u) : std::min<uint32_t>(rem_ms, 30u);
        if (!wait_socket_ready(s, /*for_write=*/false, slice_ms)) {
            continue;
        }
        sockaddr_in from{};
        SockLen flen = sizeof(from);
        const int n = static_cast<int>(recvfrom(s, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &flen));
        if (n <= 0) continue;

        // Pin SSDP responder to RFC1918 LAN and the detected default gateway (or fallback LAN NIC) subnet.
        const uint32_t sender_ip_be = from.sin_addr.s_addr;
        if (allow_loopback_test) {
            if (sender_ip_be != ssdp_dst_ipv4_be || !is_loopback_ipv4_addr(sender_ip_be)) continue;
        } else {
            if (!is_allowed_igd_ipv4_addr(sender_ip_be)) continue;
            const bool matches_default_gw =
                (default_gw_be != 0u) &&
                (sender_ip_be == default_gw_be || same_ipv4_slash24(sender_ip_be, default_gw_be));
            if (!matches_default_gw) {
                if (default_gw_be != 0u && !fallback_sent) {
                    continue;
                }
                const uint32_t local_toward_be = detect_local_ipv4_toward(sender_ip_be);
                if (local_toward_be == 0u || !same_ipv4_slash24(sender_ip_be, local_toward_be)) {
                    continue;
                }
            }
        }

        SsdpResponse resp{};
        if (!parse_ssdp_response(std::string_view(buf, static_cast<size_t>(n)), resp)) continue;
        if (std::find(seen_locations.begin(), seen_locations.end(), resp.location) != seen_locations.end()) {
            continue;
        }
        if (seen_locations.size() >= 16u) continue;
        seen_locations.push_back(resp.location);

        ParsedHttpUrl loc{};
        if (!parse_http_url(resp.location, loc) || loc.is_ipv6) continue;
        // Pin LOCATION host to exact SSDP responder IPv4 literal (blocks loopback/metadata/cross-host SSRF).
        uint32_t loc_ip_be = 0u;
        if (!parse_ipv4_literal_be(loc.host, loc_ip_be) || loc_ip_be != sender_ip_be) continue;

        std::string host_hdr = loc.host;
        if (loc.port != 80u) host_hdr += ":" + std::to_string(loc.port);
        const std::string get_req =
            "GET " + loc.path + " HTTP/1.1\r\n"
            "Host: " + host_hdr + "\r\n"
            "Connection: close\r\n\r\n";

        std::string xml_http;
        std::string lan_ip;
        if (!http_exchange_local(loc, get_req, xml_http, &lan_ip, 500u, abort_flag, sender_ip_be, allow_loopback_test)) {
            continue;
        }
        if (!is_http_200_response(xml_http)) continue;
        const size_t body_sep = xml_http.find("\r\n\r\n");
        const std::string_view xml_body =
            (body_sep != std::string::npos) ? std::string_view(xml_http).substr(body_sep + 4u)
                                            : std::string_view(xml_http);
        IgdServiceInfo svc{};
        if (parse_igd_description_xml_internal(xml_body, resp.location, svc, allow_loopback_test)) {
            ParsedHttpUrl ctrl{};
            uint32_t ctrl_ip_be = 0u;
            if (!parse_http_url(svc.control_url, ctrl) || ctrl.is_ipv6 ||
                !parse_ipv4_literal_be(ctrl.host, ctrl_ip_be) ||
                ctrl_ip_be != sender_ip_be ||
                !(allow_loopback_test ? is_loopback_ipv4_addr(ctrl_ip_be) : is_allowed_igd_ipv4_addr(ctrl_ip_be))) {
                continue;
            }
            out_service = std::move(svc);
            out_lan_ip = (!allow_loopback_test && chosen_adapter && !chosen_adapter->address.empty())
                             ? chosen_adapter->address
                             : std::move(lan_ip);
            close_sock(s);
            return true;
        }
    }

    close_sock(s);
    return false;
}

bool upnp_add_udp_mapping_internal(const IgdServiceInfo& svc,
                                   std::string_view lan_ip,
                                   uint16_t port,
                                   uint32_t lease_s,
                                   std::string_view desc,
                                   uint32_t timeout_ms,
                                   const std::atomic<bool>* abort_flag,
                                   bool allow_loopback_test = false) {
    if (port == 0u || lan_ip.empty() || svc.control_url.empty() || svc.service_type.empty() || aborted(abort_flag)) {
        return false;
    }
    ParsedHttpUrl ctrl{};
    if (!parse_http_url(svc.control_url, ctrl)) return false;

    auto send_once = [&](uint32_t lease, SoapResponse& out_resp) -> bool {
        const SoapHttpRequest req =
            build_soap_add_port_mapping(ctrl, svc.service_type, port, port, lan_ip, desc, lease);
        std::string raw;
        if (!http_exchange_local(ctrl, req.http_request, raw, nullptr, timeout_ms, abort_flag, 0u, allow_loopback_test)) {
            return false;
        }
        return parse_soap_response(raw, out_resp);
    };

    SoapResponse resp{};
    if (!send_once(lease_s, resp)) return false;
    if (!resp.ok && resp.error_code == 725 && lease_s != 0u && !aborted(abort_flag)) {
        // UPnP 725 OnlyPermanentLeasesSupported: retry with lease 0 (permanent).
        if (!send_once(0u, resp)) return false;
    }
    return resp.ok;
}

bool upnp_get_external_ip_internal(const IgdServiceInfo& svc,
                                   std::string& out_ip,
                                   uint32_t timeout_ms,
                                   const std::atomic<bool>* abort_flag,
                                   bool allow_loopback_test = false,
                                   bool* out_empty_or_zero = nullptr) {
    out_ip.clear();
    if (out_empty_or_zero) *out_empty_or_zero = false;
    if (svc.control_url.empty() || svc.service_type.empty() || aborted(abort_flag)) return false;
    ParsedHttpUrl ctrl{};
    if (!parse_http_url(svc.control_url, ctrl)) return false;
    const SoapHttpRequest req = build_soap_get_external_ip(ctrl, svc.service_type);
    std::string raw;
    if (!http_exchange_local(ctrl, req.http_request, raw, nullptr, timeout_ms, abort_flag, 0u, allow_loopback_test)) {
        return false;
    }
    SoapResponse resp{};
    if (!parse_soap_response(raw, resp) || !resp.ok) return false;
    const std::string_view ip_sv = trim_ascii(resp.external_ip);
    if (ip_sv.empty() || ip_sv == "0.0.0.0") {
        if (out_empty_or_zero) *out_empty_or_zero = true;
        return false;
    }
    out_ip = std::string(ip_sv);
    return true;
}

bool natpmp_get_external_address_internal(uint32_t gateway_ipv4_be,
                                          NatPmpExternalAddrResponse& out,
                                          int tries,
                                          uint32_t first_wait_ms,
                                          uint16_t server_port,
                                          const std::atomic<bool>* abort_flag,
                                          const NetworkAdapterInfo* chosen_adapter = nullptr) {
    const auto req = encode_natpmp_external_address_request();
    std::array<uint8_t, 32> buf{};
    size_t got = 0u;
    if (!natpmp_or_pcp_udp_exchange(gateway_ipv4_be, server_port, req.data(), req.size(), buf.data(), buf.size(), got,
                                    tries, first_wait_ms, kNatPmpVersion, 0x80u, abort_flag, chosen_adapter)) {
        return false;
    }
    return decode_natpmp_external_address_response(buf.data(), got, out);
}

bool natpmp_map_udp_internal(uint32_t gateway_ipv4_be,
                             uint16_t internal_port,
                             uint16_t external_port,
                             uint32_t lifetime_s,
                             NatPmpMapResponse& out,
                             int tries,
                             uint32_t first_wait_ms,
                             uint16_t server_port,
                             const std::atomic<bool>* abort_flag,
                             const NetworkAdapterInfo* chosen_adapter = nullptr) {
    const auto req = encode_natpmp_map_udp_request(internal_port, external_port, lifetime_s);
    std::array<uint8_t, 32> buf{};
    size_t got = 0u;
    if (!natpmp_or_pcp_udp_exchange(gateway_ipv4_be, server_port, req.data(), req.size(), buf.data(), buf.size(), got,
                                    tries, first_wait_ms, kNatPmpVersion, 0x81u, abort_flag, chosen_adapter)) {
        return false;
    }
    if (!decode_natpmp_map_udp_response(buf.data(), got, out)) return false;
    if (out.result_code == 0u && out.internal_port != internal_port) return false;
    return true;
}

bool pcp_map_udp_internal(uint32_t gateway_ipv4_be,
                          uint32_t client_ipv4_be,
                          uint16_t internal_port,
                          uint16_t external_port,
                          uint32_t lifetime_s,
                          PcpMapResponse& out,
                          int tries,
                          uint32_t first_wait_ms,
                          uint16_t server_port,
                          const std::atomic<bool>* abort_flag,
                          const NetworkAdapterInfo* chosen_adapter = nullptr) {
    std::array<uint8_t, 12> nonce{};
    std::random_device rd;
    for (size_t i = 0u; i < 12u; i += 4u) {
        wire::write_u32_be(nonce.data() + i, rd());
    }
    const auto req = encode_pcp_map_udp_request(client_ipv4_be, nonce, internal_port, external_port, lifetime_s);
    std::array<uint8_t, 96> buf{};
    size_t got = 0u;
    if (!natpmp_or_pcp_udp_exchange(gateway_ipv4_be, server_port, req.data(), req.size(), buf.data(), buf.size(), got,
                                    tries, first_wait_ms, kPcpVersion, static_cast<uint8_t>(0x80u | kPcpOpcodeMap),
                                    abort_flag, chosen_adapter)) {
        return false;
    }
    if (!decode_pcp_map_udp_response(buf.data(), got, nonce, out)) return false;
    if (out.result_code == 0u && out.internal_port != internal_port) return false;
    return true;
}

} // namespace

// ------------------------------------------------ Loopback, Privacy & Route Priority Guards

bool is_loopback_ipv4_addr(uint32_t ipv4_be) {
    return (ntohl(ipv4_be) >> 24) == 127u;
}

bool is_rfc1918_lan_ipv4_addr(uint32_t ipv4_be) {
    const uint32_t h = ntohl(ipv4_be);
    const uint32_t a = (h >> 24) & 0xFFu;
    const uint32_t b = (h >> 16) & 0xFFu;
    if (a == 10u) return true;                          // 10.0.0.0/8
    if (a == 172u && b >= 16u && b <= 31u) return true; // 172.16.0.0/12
    if (a == 192u && b == 168u) return true;            // 192.168.0.0/16
    if (a == 169u && b == 254u) return true;            // 169.254.0.0/16 (link-local)
    return false;
}

bool is_cgnat_ipv4_addr(uint32_t ipv4_be) {
    const uint32_t h = ntohl(ipv4_be);
    return (h & 0xFFC00000u) == 0x64400000u; // 100.64.0.0/10 (RFC 6598)
}

bool is_private_ipv4_addr(uint32_t ipv4_be) {
    return is_loopback_ipv4_addr(ipv4_be) || is_rfc1918_lan_ipv4_addr(ipv4_be) || is_cgnat_ipv4_addr(ipv4_be);
}

bool is_allowed_igd_ipv4_addr(uint32_t ipv4_be) {
    const uint32_t h = ntohl(ipv4_be);
    const uint32_t a = (h >> 24) & 0xFFu;
    const uint32_t b = (h >> 16) & 0xFFu;
    // Allow RFC1918 private LAN only; explicitly exclude loopback (127.0.0.0/8),
    // link-local/cloud metadata (169.254.0.0/16), unspecified, CGNAT, and WAN.
    if (a == 10u) return true;                          // 10.0.0.0/8
    if (a == 172u && b >= 16u && b <= 31u) return true; // 172.16.0.0/12
    if (a == 192u && b == 168u) return true;            // 192.168.0.0/16
    return false;
}

bool is_valid_unicast_ipv4_addr(uint32_t ipv4_be) {
    if (ipv4_be == 0u) return false;
    const uint32_t a = (ntohl(ipv4_be) >> 24) & 0xFFu;
    if (a == 0u) return false;   // 0.0.0.0/8 unspecified
    if (a >= 224u) return false; // 224.0.0.0/4 multicast + 240.0.0.0/4 reserved/broadcast
    return true;
}

uint8_t ipv4_route_priority(uint32_t ipv4_be) {
    if (is_loopback_ipv4_addr(ipv4_be)) return 3u;
    if (is_rfc1918_lan_ipv4_addr(ipv4_be)) return 2u;
    if (is_cgnat_ipv4_addr(ipv4_be)) return 1u;
    return 0u;
}

bool should_prefer_ipv4_direct_addr(uint32_t current_ipv4_be,
                                    uint32_t candidate_ipv4_be,
                                    uint64_t last_rx_us,
                                    uint64_t now_us,
                                    uint64_t pin_window_us) {
    if (!is_valid_unicast_ipv4_addr(candidate_ipv4_be)) return false;
    if (current_ipv4_be == 0u || last_rx_us == 0u) return true;
    const bool current_fresh = (now_us >= last_rx_us) && ((now_us - last_rx_us) < pin_window_us);
    if (current_fresh && ipv4_route_priority(candidate_ipv4_be) < ipv4_route_priority(current_ipv4_be)) {
        return false;
    }
    return true;
}

bool detect_double_nat(uint32_t router_external_ipv4_be, uint32_t reflexive_external_ipv4_be) {
    if (router_external_ipv4_be == 0u) return false;
    if (is_private_ipv4_addr(router_external_ipv4_be)) return true;
    if (reflexive_external_ipv4_be != 0u && router_external_ipv4_be != reflexive_external_ipv4_be) return true;
    return false;
}

bool is_loopback_host(std::string_view host) {
    const std::string low = to_lower_ascii(trim_ascii(host));
    if (low.empty() || has_ctrl_chars(low)) return false;
    if (low == "localhost" || low == "::1" || low == "[::1]") return true;
    in_addr a{};
    if (inet_pton(AF_INET, low.c_str(), &a) == 1) {
        return is_loopback_ipv4_addr(a.s_addr);
    }
    return false;
}

bool nat_traversal_env_disabled() {
    auto is_one = [](const char* name) {
        const char* v = std::getenv(name);
        return v != nullptr && (std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0);
    };
    return is_one("SM4SHNET_DISABLE_NAT_TRAVERSAL") || is_one("SM4SHNET_NO_UPNP");
}

bool should_enable_nat_traversal(uint32_t target_ipv4_be, bool relay_only, bool explicit_enable) {
    if (!explicit_enable || relay_only || nat_traversal_env_disabled()) return false;
    if (!is_valid_unicast_ipv4_addr(target_ipv4_be) || is_loopback_ipv4_addr(target_ipv4_be)) return false;
    return true;
}

bool should_enable_nat_traversal_for_targets(const std::vector<uint32_t>& targets_ipv4_be,
                                             bool relay_only,
                                             bool explicit_enable) {
    if (!explicit_enable || relay_only || nat_traversal_env_disabled()) return false;
    for (uint32_t ip : targets_ipv4_be) {
        if (is_valid_unicast_ipv4_addr(ip) && !is_loopback_ipv4_addr(ip)) return true;
    }
    return false;
}

// ------------------------------------------------ UPnP IGD (SSDP + SOAP)

bool parse_http_url(std::string_view url, ParsedHttpUrl& out) {
    out = ParsedHttpUrl{};
    url = trim_ascii(url);
    if (url.size() < 8u || url.size() > 1024u || has_ctrl_chars(url)) return false;
    if (to_lower_ascii(url.substr(0u, 7u)) != "http://") return false;
    std::string_view rest = url.substr(7u);

    const size_t slash = rest.find('/');
    const std::string_view authority = (slash == std::string_view::npos) ? rest : rest.substr(0u, slash);
    out.path = (slash == std::string_view::npos) ? std::string("/") : std::string(rest.substr(slash));
    if (authority.empty() || authority.find('@') != std::string_view::npos) return false;
    if (out.path.find(' ') != std::string::npos || out.path.find('\t') != std::string::npos) return false;

    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string_view::npos || close <= 1u) return false;
        out.host = std::string(authority.substr(1u, close - 1u));
        out.is_ipv6 = true;
        if (out.host.find(' ') != std::string::npos || out.host.find('?') != std::string::npos ||
            out.host.find('#') != std::string::npos || out.host.find('\\') != std::string::npos) {
            return false;
        }
        if (close + 1u < authority.size()) {
            if (authority[close + 1u] != ':') return false;
            uint64_t port = 0u;
            if (!parse_bounded_u64(authority.substr(close + 2u), 1u, 65535u, port)) return false;
            out.port = static_cast<uint16_t>(port);
        }
        return true;
    }

    const size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
        out.host = std::string(authority.substr(0u, colon));
        uint64_t port = 0u;
        if (out.host.empty() || !parse_bounded_u64(authority.substr(colon + 1u), 1u, 65535u, port)) return false;
        out.port = static_cast<uint16_t>(port);
    } else {
        out.host = std::string(authority);
        out.port = 80u;
    }
    if (out.host.empty()) return false;
    for (char c : out.host) {
        if (c == ':' || c == ' ' || c == '\t' || c == '?' || c == '#' || c == '\\') return false;
    }
    return true;
}

std::string build_ssdp_msearch(std::string_view search_target, int mx_seconds) {
    const int mx = std::clamp(mx_seconds, 1, 5);
    std::string req;
    req.reserve(192);
    req += "M-SEARCH * HTTP/1.1\r\n";
    req += "HOST: 239.255.255.250:1900\r\n";
    req += "MAN: \"ssdp:discover\"\r\n";
    req += "MX: " + std::to_string(mx) + "\r\n";
    req += "ST: ";
    req.append(search_target.data(), search_target.size());
    req += "\r\n\r\n";
    return req;
}

bool parse_ssdp_response(std::string_view raw, SsdpResponse& out) {
    out = SsdpResponse{};
    if (raw.empty() || raw.size() > 8192u) return false;

    const size_t first_eol = raw.find('\n');
    if (first_eol == std::string_view::npos) return false;
    const std::string status_line = to_lower_ascii(trim_ascii(raw.substr(0u, first_eol)));
    if (status_line.rfind("http/1.", 0) != 0 || status_line.find(" 200") == std::string::npos) {
        return false;
    }

    size_t pos = first_eol + 1u;
    while (pos < raw.size()) {
        size_t eol = raw.find('\n', pos);
        if (eol == std::string_view::npos) eol = raw.size();
        const std::string_view line = trim_ascii(raw.substr(pos, eol - pos));
        pos = (eol < raw.size()) ? (eol + 1u) : raw.size();
        if (line.empty()) break;
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string key = to_lower_ascii(trim_ascii(line.substr(0u, colon)));
        const std::string_view val = trim_ascii(line.substr(colon + 1u));
        if (key == "location") {
            out.location = std::string(val);
        } else if (key == "st") {
            out.st = std::string(val);
        } else if (key == "usn") {
            out.usn = std::string(val);
        }
    }

    ParsedHttpUrl parsed{};
    return !out.location.empty() && parse_http_url(out.location, parsed);
}

namespace {
bool parse_igd_description_xml_internal(std::string_view xml,
                                        std::string_view base_url,
                                        IgdServiceInfo& out,
                                        bool allow_loopback_test) {
    out = IgdServiceInfo{};
    if (xml.empty() || xml.size() > 131072u) return false;

    ParsedHttpUrl base_parsed{};
    uint32_t base_ip_be = 0u;
    if (!parse_http_url(base_url, base_parsed) || base_parsed.is_ipv6 ||
        !parse_ipv4_literal_be(base_parsed.host, base_ip_be)) {
        return false;
    }
    const bool base_ip_ok = allow_loopback_test
                                ? (is_allowed_igd_ipv4_addr(base_ip_be) || is_loopback_ipv4_addr(base_ip_be))
                                : is_allowed_igd_ipv4_addr(base_ip_be);
    if (!base_ip_ok) {
        return false;
    }

    std::string effective_base(base_url);
    std::string url_base;
    if (extract_xml_tag(xml, "URLBase", url_base) && !url_base.empty()) {
        ParsedHttpUrl chk{};
        uint32_t ub_ip_be = 0u;
        if (parse_http_url(url_base, chk) && !chk.is_ipv6 &&
            parse_ipv4_literal_be(chk.host, ub_ip_be) && ub_ip_be == base_ip_be) {
            effective_base = url_base;
        }
    }

    static constexpr std::array<const char*, 3> kPreferredServices = {
        "urn:schemas-upnp-org:service:WANIPConnection:2",
        "urn:schemas-upnp-org:service:WANIPConnection:1",
        "urn:schemas-upnp-org:service:WANPPPConnection:1",
    };

    const std::string lower_xml = to_lower_ascii(xml);
    int best_rank = 999;
    std::string best_type;
    std::string best_ctrl;

    size_t cursor = 0u;
    while (cursor < lower_xml.size()) {
        const size_t svc_open = lower_xml.find("<service", cursor);
        if (svc_open == std::string::npos) break;
        const size_t after = svc_open + 8u;
        if (after >= lower_xml.size() || !is_xml_tag_delim(lower_xml[after])) {
            cursor = after;
            continue;
        }
        const size_t svc_close = lower_xml.find("</service>", after);
        if (svc_close == std::string::npos) break;
        const std::string_view block = xml.substr(svc_open, svc_close - svc_open + 10u);
        cursor = svc_close + 10u;

        std::string stype;
        std::string curl;
        if (!extract_xml_tag(block, "serviceType", stype) || !extract_xml_tag(block, "controlURL", curl)) {
            continue;
        }
        const std::string stype_low = to_lower_ascii(stype);
        for (int rank = 0; rank < static_cast<int>(kPreferredServices.size()); ++rank) {
            if (stype_low == to_lower_ascii(kPreferredServices[static_cast<size_t>(rank)])) {
                const std::string abs_ctrl = resolve_relative_url(effective_base, curl);
                ParsedHttpUrl parsed{};
                uint32_t ctrl_ip_be = 0u;
                if (!abs_ctrl.empty() && parse_http_url(abs_ctrl, parsed) && !parsed.is_ipv6 &&
                    parse_ipv4_literal_be(parsed.host, ctrl_ip_be) &&
                    ctrl_ip_be == base_ip_be &&
                    (allow_loopback_test
                         ? (is_allowed_igd_ipv4_addr(ctrl_ip_be) || is_loopback_ipv4_addr(ctrl_ip_be))
                         : is_allowed_igd_ipv4_addr(ctrl_ip_be)) &&
                    rank < best_rank) {
                    best_rank = rank;
                    best_type = stype;
                    best_ctrl = abs_ctrl;
                }
                break;
            }
        }
    }

    if (best_ctrl.empty()) return false;
    out.service_type = std::move(best_type);
    out.control_url = std::move(best_ctrl);
    return true;
}
} // namespace

bool parse_igd_description_xml(std::string_view xml, std::string_view base_url, IgdServiceInfo& out) {
    return parse_igd_description_xml_internal(xml, base_url, out, /*allow_loopback_test=*/false);
}

namespace {

SoapHttpRequest wrap_soap_http(const ParsedHttpUrl& ctrl,
                               std::string_view service_type,
                               std::string_view action_name,
                               std::string_view inner_args_xml) {
    SoapHttpRequest req{};
    req.soap_action = std::string(service_type) + "#" + std::string(action_name);
    req.xml_body =
        "<?xml version=\"1.0\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body>"
        "<u:" + std::string(action_name) + " xmlns:u=\"" + xml_escape(service_type) + "\">" +
        std::string(inner_args_xml) +
        "</u:" + std::string(action_name) + ">"
        "</s:Body></s:Envelope>\r\n";

    std::string host_hdr = ctrl.is_ipv6 ? ("[" + ctrl.host + "]") : ctrl.host;
    if (ctrl.port != 80u) host_hdr += ":" + std::to_string(ctrl.port);

    req.http_request =
        "POST " + ctrl.path + " HTTP/1.1\r\n"
        "Host: " + host_hdr + "\r\n"
        "Content-Type: text/xml; charset=\"utf-8\"\r\n"
        "Content-Length: " + std::to_string(req.xml_body.size()) + "\r\n"
        "SOAPAction: \"" + req.soap_action + "\"\r\n"
        "Connection: close\r\n\r\n" +
        req.xml_body;
    return req;
}

} // namespace

SoapHttpRequest build_soap_add_port_mapping(const ParsedHttpUrl& ctrl,
                                            std::string_view service_type,
                                            uint16_t external_port,
                                            uint16_t internal_port,
                                            std::string_view internal_client,
                                            std::string_view description,
                                            uint32_t lease_duration_s) {
    std::string args;
    args += "<NewRemoteHost></NewRemoteHost>";
    args += "<NewExternalPort>" + std::to_string(external_port) + "</NewExternalPort>";
    args += "<NewProtocol>UDP</NewProtocol>";
    args += "<NewInternalPort>" + std::to_string(internal_port) + "</NewInternalPort>";
    args += "<NewInternalClient>" + xml_escape(internal_client) + "</NewInternalClient>";
    args += "<NewEnabled>1</NewEnabled>";
    args += "<NewPortMappingDescription>" + xml_escape(description) + "</NewPortMappingDescription>";
    args += "<NewLeaseDuration>" + std::to_string(lease_duration_s) + "</NewLeaseDuration>";
    return wrap_soap_http(ctrl, service_type, "AddPortMapping", args);
}

SoapHttpRequest build_soap_delete_port_mapping(const ParsedHttpUrl& ctrl,
                                               std::string_view service_type,
                                               uint16_t external_port) {
    std::string args;
    args += "<NewRemoteHost></NewRemoteHost>";
    args += "<NewExternalPort>" + std::to_string(external_port) + "</NewExternalPort>";
    args += "<NewProtocol>UDP</NewProtocol>";
    return wrap_soap_http(ctrl, service_type, "DeletePortMapping", args);
}

SoapHttpRequest build_soap_get_external_ip(const ParsedHttpUrl& ctrl, std::string_view service_type) {
    return wrap_soap_http(ctrl, service_type, "GetExternalIPAddress", "");
}

bool parse_soap_response(std::string_view http_raw, SoapResponse& out) {
    out = SoapResponse{};
    if (http_raw.empty() || http_raw.size() > 131072u) return false;
    const size_t eol = http_raw.find('\n');
    if (eol == std::string_view::npos) return false;
    const std::string_view status_line = trim_ascii(http_raw.substr(0u, eol));
    if (status_line.size() < 9u || to_lower_ascii(status_line.substr(0u, 5u)) != "http/") return false;
    const size_t sp1 = status_line.find(' ');
    if (sp1 == std::string_view::npos) return false;
    uint64_t status_code = 0u;
    if (!parse_leading_u64(status_line.substr(sp1 + 1u), 100u, 599u, status_code)) return false;
    out.http_status = static_cast<int>(status_code);

    const size_t body_sep = http_raw.find("\r\n\r\n");
    const std::string_view body = (body_sep != std::string_view::npos) ? http_raw.substr(body_sep + 4u) : http_raw;

    std::string err_code_str;
    if (extract_xml_tag_any_ns(body, "errorCode", err_code_str)) {
        uint64_t ec = 0u;
        if (parse_leading_u64(err_code_str, 0u, 99999u, ec)) {
            out.error_code = static_cast<int>(ec);
        } else {
            out.error_code = -1;
        }
    }
    extract_xml_tag_any_ns(body, "errorDescription", out.error_desc);
    extract_xml_tag_any_ns(body, "NewExternalIPAddress", out.external_ip);

    out.ok = (out.http_status >= 200 && out.http_status < 300 && out.error_code == 0);
    return true;
}

bool upnp_discover_igd(IgdServiceInfo& out_service, std::string& out_lan_ip, uint32_t timeout_ms) {
    return upnp_discover_igd_internal(out_service, out_lan_ip, timeout_ms, nullptr);
}

bool upnp_discover_igd_for_test(uint32_t ssdp_dst_ipv4_be,
                                uint16_t ssdp_dst_port,
                                IgdServiceInfo& out_service,
                                std::string& out_lan_ip,
                                uint32_t timeout_ms,
                                const std::atomic<bool>* abort_flag) {
    const uint32_t eff_timeout = (timeout_ms == 0u) ? kDefaultUpnpSsdpDiscoveryTimeoutMs : timeout_ms;
    return upnp_discover_igd_internal(out_service, out_lan_ip, eff_timeout, abort_flag,
                                      /*allow_loopback_test=*/true, ssdp_dst_ipv4_be, ssdp_dst_port);
}

bool upnp_add_udp_mapping(const IgdServiceInfo& svc,
                          std::string_view lan_ip,
                          uint16_t port,
                          uint32_t lease_s,
                          std::string_view desc,
                          uint32_t timeout_ms) {
    return upnp_add_udp_mapping_internal(svc, lan_ip, port, lease_s, desc, timeout_ms, nullptr);
}

bool upnp_delete_udp_mapping_internal(const IgdServiceInfo& svc,
                                      uint16_t port,
                                      uint32_t timeout_ms,
                                      const std::atomic<bool>* abort_flag,
                                      bool allow_loopback_test = false) {
    if (port == 0u || svc.control_url.empty() || svc.service_type.empty()) return false;
    ParsedHttpUrl ctrl{};
    if (!parse_http_url(svc.control_url, ctrl)) return false;
    const SoapHttpRequest req = build_soap_delete_port_mapping(ctrl, svc.service_type, port);
    std::string raw;
    if (!http_exchange_local(ctrl, req.http_request, raw, nullptr, timeout_ms, abort_flag, 0u, allow_loopback_test)) {
        return false;
    }
    SoapResponse resp{};
    return parse_soap_response(raw, resp) && resp.ok;
}

bool upnp_delete_udp_mapping(const IgdServiceInfo& svc, uint16_t port, uint32_t timeout_ms) {
    return upnp_delete_udp_mapping_internal(svc, port, timeout_ms, nullptr);
}

bool upnp_get_external_ip(const IgdServiceInfo& svc, std::string& out_ip, uint32_t timeout_ms) {
    return upnp_get_external_ip_internal(svc, out_ip, timeout_ms, nullptr);
}

// ------------------------------------------------ RFC 5389 STUN Binding Codec

std::array<uint8_t, kStunHeaderBytes> encode_stun_binding_request(const std::array<uint8_t, 12>& tx_id) {
    std::array<uint8_t, kStunHeaderBytes> buf{};
    wire::WireWriter w(buf.data(), buf.size());
    w.write_u16_be(kStunMethodBindingRequest);
    w.write_u16_be(0u);
    w.write_u32_be(kStunMagicCookie);
    w.write_bytes(tx_id.data(), tx_id.size());
    return buf;
}

std::vector<uint8_t> encode_stun_binding_response_v4(const std::array<uint8_t, 12>& tx_id,
                                                     uint32_t mapped_ipv4_be,
                                                     uint16_t mapped_port,
                                                     bool xor_mapped) {
    constexpr size_t kAttrValLen = 8u;
    constexpr size_t kAttrWireLen = 4u + kAttrValLen;
    std::vector<uint8_t> out(kStunHeaderBytes + kAttrWireLen, 0u);
    wire::WireWriter w(out.data(), out.size());
    w.write_u16_be(kStunMethodBindingResponse);
    w.write_u16_be(static_cast<uint16_t>(kAttrWireLen));
    w.write_u32_be(kStunMagicCookie);
    w.write_bytes(tx_id.data(), tx_id.size());

    w.write_u16_be(xor_mapped ? kStunAttrXorMappedAddress : kStunAttrMappedAddress);
    w.write_u16_be(static_cast<uint16_t>(kAttrValLen));
    w.write_u8(0u);
    w.write_u8(0x01u); // IPv4
    const uint16_t wire_port =
        xor_mapped ? static_cast<uint16_t>(mapped_port ^ static_cast<uint16_t>(kStunMagicCookie >> 16)) : mapped_port;
    w.write_u16_be(wire_port);
    uint8_t ip_bytes[4]{};
    std::memcpy(ip_bytes, &mapped_ipv4_be, 4u);
    if (xor_mapped) {
        uint8_t cookie_be[4]{};
        wire::write_u32_be(cookie_be, kStunMagicCookie);
        for (size_t i = 0u; i < 4u; ++i) ip_bytes[i] ^= cookie_be[i];
    }
    w.write_bytes(ip_bytes, 4u);
    return out;
}

std::vector<uint8_t> encode_stun_binding_response_v6(const std::array<uint8_t, 12>& tx_id,
                                                     const std::array<uint8_t, 16>& mapped_ipv6,
                                                     uint16_t mapped_port) {
    constexpr size_t kAttrValLen = 20u;
    constexpr size_t kAttrWireLen = 4u + kAttrValLen;
    std::vector<uint8_t> out(kStunHeaderBytes + kAttrWireLen, 0u);
    wire::WireWriter w(out.data(), out.size());
    w.write_u16_be(kStunMethodBindingResponse);
    w.write_u16_be(static_cast<uint16_t>(kAttrWireLen));
    w.write_u32_be(kStunMagicCookie);
    w.write_bytes(tx_id.data(), tx_id.size());

    w.write_u16_be(kStunAttrXorMappedAddress);
    w.write_u16_be(static_cast<uint16_t>(kAttrValLen));
    w.write_u8(0u);
    w.write_u8(0x02u); // IPv6
    w.write_u16_be(static_cast<uint16_t>(mapped_port ^ static_cast<uint16_t>(kStunMagicCookie >> 16)));
    std::array<uint8_t, 16> mask{};
    wire::write_u32_be(mask.data(), kStunMagicCookie);
    std::memcpy(mask.data() + 4u, tx_id.data(), 12u);
    std::array<uint8_t, 16> xored{};
    for (size_t i = 0u; i < 16u; ++i) xored[i] = static_cast<uint8_t>(mapped_ipv6[i] ^ mask[i]);
    w.write_bytes(xored.data(), 16u);
    return out;
}

bool decode_stun_binding_response(const uint8_t* data,
                                  size_t len,
                                  const std::array<uint8_t, 12>& expected_tx_id,
                                  StunBindingResponse& out) {
    out = StunBindingResponse{};
    if (!data || len < kStunHeaderBytes || len > 1500u) return false;
    wire::WireReader r(data, len);

    uint16_t msg_type = 0u;
    uint16_t msg_len = 0u;
    uint32_t magic = 0u;
    if (!r.read_u16_be(msg_type) || !r.read_u16_be(msg_len) || !r.read_u32_be(magic)) return false;
    // RFC 5389 Section 6: top 2 bits of STUN message type MUST be 00, message length multiple of 4.
    if ((msg_type & 0xC000u) != 0u || msg_type != kStunMethodBindingResponse) return false;
    if (magic != kStunMagicCookie) return false;
    if ((msg_len & 3u) != 0u || kStunHeaderBytes + static_cast<size_t>(msg_len) != len) return false;
    if (!r.read_bytes(out.tx_id.data(), 12u) || out.tx_id != expected_tx_id) return false;

    std::array<uint8_t, 16> v6_mask{};
    wire::write_u32_be(v6_mask.data(), kStunMagicCookie);
    std::memcpy(v6_mask.data() + 4u, expected_tx_id.data(), 12u);

    bool found_xor = false;
    bool found_plain = false;
    StunBindingResponse plain_candidate{};

    while (!r.eof()) {
        uint16_t attr_type = 0u;
        uint16_t attr_len = 0u;
        if (!r.read_u16_be(attr_type) || !r.read_u16_be(attr_len)) return false;
        if (!r.has(attr_len)) return false;
        wire::WireReader val(nullptr, 0u);
        if (!r.sub_reader(attr_len, val)) return false;
        const size_t pad = (4u - (static_cast<size_t>(attr_len) & 3u)) & 3u;
        if (!r.skip(pad)) return false;

        if (attr_type == kStunAttrXorMappedAddress || attr_type == kStunAttrMappedAddress) {
            const bool is_xor = (attr_type == kStunAttrXorMappedAddress);
            uint8_t zero_byte = 0u;
            uint8_t family = 0u;
            uint16_t raw_port = 0u;
            if (!val.read_u8(zero_byte) || !val.read_u8(family) || !val.read_u16_be(raw_port)) return false;
            const uint16_t port =
                is_xor ? static_cast<uint16_t>(raw_port ^ static_cast<uint16_t>(kStunMagicCookie >> 16)) : raw_port;
            if (family == 0x01u) {
                if (val.remaining() != 4u) return false;
                uint8_t ip_bytes[4]{};
                if (!val.read_bytes(ip_bytes, 4u)) return false;
                if (is_xor) {
                    for (size_t i = 0u; i < 4u; ++i) ip_bytes[i] ^= v6_mask[i];
                }
                StunBindingResponse cand{};
                cand.ok = true;
                cand.is_ipv6 = false;
                cand.from_xor_mapped = is_xor;
                std::memcpy(&cand.mapped_ipv4_be, ip_bytes, 4u);
                cand.mapped_port = port;
                cand.tx_id = out.tx_id;
                if (is_xor) {
                    out = cand;
                    found_xor = true;
                } else if (!found_plain) {
                    plain_candidate = cand;
                    found_plain = true;
                }
            } else if (family == 0x02u) {
                if (val.remaining() != 16u) return false;
                std::array<uint8_t, 16> ip6{};
                if (!val.read_bytes(ip6.data(), 16u)) return false;
                if (is_xor) {
                    for (size_t i = 0u; i < 16u; ++i) ip6[i] ^= v6_mask[i];
                }
                StunBindingResponse cand{};
                cand.ok = true;
                cand.is_ipv6 = true;
                cand.from_xor_mapped = is_xor;
                cand.mapped_ipv6 = ip6;
                cand.mapped_port = port;
                cand.tx_id = out.tx_id;
                if (is_xor) {
                    out = cand;
                    found_xor = true;
                } else if (!found_plain) {
                    plain_candidate = cand;
                    found_plain = true;
                }
            } else {
                return false;
            }
        }
    }

    if (found_xor) return true;
    if (found_plain) {
        out = plain_candidate;
        return true;
    }
    return false;
}

// ------------------------------------------------ RFC 6886 NAT-PMP & RFC 6887 PCP

std::array<uint8_t, 2> encode_natpmp_external_address_request() {
    return {kNatPmpVersion, 0u};
}

bool decode_natpmp_external_address_response(const uint8_t* data, size_t len, NatPmpExternalAddrResponse& out) {
    out = NatPmpExternalAddrResponse{};
    if (!data || len < 8u || len > 512u) return false;
    wire::WireReader r(data, len);
    uint8_t ver = 0u;
    uint8_t op = 0u;
    if (!r.read_u8(ver) || !r.read_u8(op)) return false;
    if (ver != kNatPmpVersion || op != 0x80u) return false;
    if (!r.read_u16_be(out.result_code) || !r.read_u32_be(out.epoch_s)) return false;
    if (out.result_code == 0u) {
        uint8_t ip4[4]{};
        if (!r.read_bytes(ip4, 4u)) return false;
        std::memcpy(&out.external_ipv4_be, ip4, 4u);
    }
    return true;
}

std::array<uint8_t, 12> encode_natpmp_map_udp_request(uint16_t internal_port,
                                                      uint16_t external_port,
                                                      uint32_t lifetime_s) {
    std::array<uint8_t, 12> req{};
    wire::WireWriter w(req.data(), req.size());
    w.write_u8(kNatPmpVersion);
    w.write_u8(1u); // Map UDP
    w.write_u16_be(0u);
    w.write_u16_be(internal_port);
    w.write_u16_be(external_port);
    w.write_u32_be(lifetime_s);
    return req;
}

bool decode_natpmp_map_udp_response(const uint8_t* data, size_t len, NatPmpMapResponse& out) {
    out = NatPmpMapResponse{};
    if (!data || len < 8u || len > 512u) return false;
    wire::WireReader r(data, len);
    uint8_t ver = 0u;
    uint8_t op = 0u;
    if (!r.read_u8(ver) || !r.read_u8(op)) return false;
    if (ver != kNatPmpVersion || op != 0x81u) return false;
    if (!r.read_u16_be(out.result_code) || !r.read_u32_be(out.epoch_s)) return false;
    if (out.result_code == 0u) {
        if (!r.read_u16_be(out.internal_port) || !r.read_u16_be(out.external_port) ||
            !r.read_u32_be(out.lifetime_s)) {
            return false;
        }
    }
    return true;
}

const char* natpmp_result_text(uint16_t result_code) {
    switch (result_code) {
    case 0: return "success";
    case 1: return "unsupported version";
    case 2: return "not authorized";
    case 3: return "network failure";
    case 4: return "out of resources";
    case 5: return "unsupported opcode";
    default: return "unknown error";
    }
}

std::array<uint8_t, kPcpMapPacketBytes> encode_pcp_map_udp_request(uint32_t client_ipv4_be,
                                                                   const std::array<uint8_t, 12>& nonce,
                                                                   uint16_t internal_port,
                                                                   uint16_t external_port,
                                                                   uint32_t lifetime_s) {
    std::array<uint8_t, kPcpMapPacketBytes> req{};
    wire::WireWriter w(req.data(), req.size());
    // 24-byte PCP common request header (RFC 6887 Section 7.1)
    w.write_u8(kPcpVersion);
    w.write_u8(kPcpOpcodeMap); // R=0, Opcode=1 (MAP)
    w.write_u16_be(0u);
    w.write_u32_be(lifetime_s);
    // Client IP as IPv4-mapped IPv6 ::ffff:a.b.c.d at bytes [8..23]
    w.write_zeros(10u);
    w.write_u8(0xFFu);
    w.write_u8(0xFFu);
    uint8_t ip4[4]{};
    std::memcpy(ip4, &client_ipv4_be, 4u);
    w.write_bytes(ip4, 4u);

    // 36-byte MAP opcode payload (RFC 6887 Section 11.1) at bytes [24..59]
    w.write_bytes(nonce.data(), 12u);
    w.write_u8(kPcpProtoUdp);
    w.write_zeros(3u);
    w.write_u16_be(internal_port);
    w.write_u16_be(external_port);
    // Suggested external IP: IPv4-mapped 0.0.0.0 (::ffff:0.0.0.0) at bytes [44..59]
    w.write_zeros(10u);
    w.write_u8(0xFFu);
    w.write_u8(0xFFu);
    w.write_zeros(4u);
    return req;
}

bool decode_pcp_map_udp_response(const uint8_t* data,
                                 size_t len,
                                 const std::array<uint8_t, 12>& expected_nonce,
                                 PcpMapResponse& out) {
    out = PcpMapResponse{};
    // RFC 6887 Section 7.2: PCP messages are 24..1100 bytes and 4-byte aligned.
    if (!data || len < 24u || len > 1100u || (len & 3u) != 0u) return false;
    wire::WireReader r(data, len);
    uint8_t ver = 0u;
    uint8_t op = 0u;
    uint8_t reserved = 0u;
    if (!r.read_u8(ver) || !r.read_u8(op) || !r.read_u8(reserved) || !r.read_u8(out.result_code)) return false;
    if (ver != kPcpVersion || op != static_cast<uint8_t>(0x80u | kPcpOpcodeMap)) return false;
    if (!r.read_u32_be(out.lifetime_s) || !r.read_u32_be(out.epoch_s) || !r.skip(12u)) return false;
    if (out.result_code != 0u) {
        return true;
    }
    if (len < kPcpMapPacketBytes) return false;
    if (!r.read_bytes(out.nonce.data(), 12u) || out.nonce != expected_nonce) return false;
    if (!r.read_u8(out.protocol) || out.protocol != kPcpProtoUdp) return false;
    if (!r.skip(3u) || !r.read_u16_be(out.internal_port) || !r.read_u16_be(out.external_port)) return false;
    if (!r.read_bytes(out.external_ip.data(), 16u)) return false;

    static constexpr std::array<uint8_t, 12> kV4MappedPrefix = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFFu, 0xFFu};
    if (std::memcmp(out.external_ip.data(), kV4MappedPrefix.data(), 12u) == 0) {
        out.is_ipv4_mapped = true;
        std::memcpy(&out.external_ipv4_be, out.external_ip.data() + 12u, 4u);
    }
    return true;
}

std::string extract_ipv4_from_cidr(std::string_view cidr_or_ip) {
    std::string_view s = trim_ascii(cidr_or_ip);
    if (s.empty() || has_ctrl_chars(s)) return {};
    const size_t slash = s.find('/');
    if (slash != std::string_view::npos) {
        const std::string_view prefix_sv = s.substr(slash + 1u);
        uint64_t prefix = 0u;
        if (!parse_bounded_u64(prefix_sv, 0u, 32u, prefix)) return {};
        s = s.substr(0u, slash);
    }
    if (s.empty() || s.size() > 15u) return {};
    std::string ip(s);
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1 || a.s_addr == 0u) return {};
    return ip;
}

std::optional<NetworkAdapterInfo> find_network_adapter_by_ipv4(std::string_view address) {
    const std::string clean = extract_ipv4_from_cidr(address);
    if (clean.empty()) return std::nullopt;
    in_addr want{};
    if (inet_pton(AF_INET, clean.c_str(), &want) != 1) return std::nullopt;
    ensure_wsa();
#ifdef _WIN32
    constexpr ULONG kFlags =
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 32u * 1024u;
    std::vector<uint8_t> buf;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 4 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_UNSPEC, kFlags, nullptr,
                                  reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return std::nullopt;
    for (const auto* a = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        for (const auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            const sockaddr* sa = u->Address.lpSockaddr;
            if (!sa || sa->sa_family != AF_INET) continue;
            if (reinterpret_cast<const sockaddr_in*>(sa)->sin_addr.s_addr == want.s_addr) {
                std::string name;
                if (a->FriendlyName && a->FriendlyName[0] != L'\0') {
                    const int needed = WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, nullptr, 0, nullptr, nullptr);
                    if (needed > 1) {
                        name.resize(static_cast<size_t>(needed - 1));
                        WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, name.data(), needed, nullptr, nullptr);
                    }
                }
                if (name.empty() && a->AdapterName) name = a->AdapterName;
                return NetworkAdapterInfo{
                    clean,
                    std::move(name),
                    static_cast<uint32_t>(a->IfIndex),
                    static_cast<uint32_t>(a->Ipv6IfIndex),
                };
            }
        }
    }
    return std::nullopt;
#elif defined(__linux__) || defined(__APPLE__)
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0 || !list) return std::nullopt;
    std::optional<NetworkAdapterInfo> found;
    for (const ifaddrs* a = list; a && !found; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || (a->ifa_flags & IFF_UP) == 0u) continue;
        if (reinterpret_cast<const sockaddr_in*>(a->ifa_addr)->sin_addr.s_addr != want.s_addr) continue;
        const uint32_t idx = a->ifa_name ? static_cast<uint32_t>(if_nametoindex(a->ifa_name)) : 0u;
        if (idx != 0u) {
            found = NetworkAdapterInfo{clean, a->ifa_name ? std::string(a->ifa_name) : std::string{}, idx, idx};
        }
    }
    freeifaddrs(list);
    return found;
#else
    return std::nullopt;
#endif
}

bool apply_chosen_adapter(uintptr_t native_sock, const NetworkAdapterInfo& adapter, bool ipv6) {
    const UdpSock sock = static_cast<UdpSock>(native_sock);
    if (sock == kBadSock) return false;
    const uint32_t index = ipv6 ? adapter.if_index6 : adapter.if_index;
    if (index == 0u) return false;
#if defined(_WIN32)
    // Windows: IP_UNICAST_IF takes network byte order, IPV6_UNICAST_IF takes host byte order.
    const DWORD value = ipv6 ? static_cast<DWORD>(index) : static_cast<DWORD>(htonl(index));
    return setsockopt(sock, ipv6 ? IPPROTO_IPV6 : IPPROTO_IP,
                      ipv6 ? IPV6_UNICAST_IF : IP_UNICAST_IF,
                      reinterpret_cast<const char*>(&value), sizeof(value)) == 0;
#elif defined(__APPLE__)
    const unsigned int value = index;
    return setsockopt(sock, ipv6 ? IPPROTO_IPV6 : IPPROTO_IP,
                      ipv6 ? IPV6_BOUND_IF : IP_BOUND_IF,
                      &value, sizeof(value)) == 0;
#elif defined(__linux__)
    if (!adapter.name.empty() &&
        setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE, adapter.name.c_str(),
                   static_cast<socklen_t>(adapter.name.size() + 1u)) == 0) {
        return true;
    }
#if defined(IP_UNICAST_IF) && defined(IPV6_UNICAST_IF)
    const uint32_t value = htonl(index);
    return setsockopt(sock, ipv6 ? IPPROTO_IPV6 : IPPROTO_IP,
                      ipv6 ? IPV6_UNICAST_IF : IP_UNICAST_IF,
                      &value, sizeof(value)) == 0;
#else
    return false;
#endif
#else
    (void)ipv6;
    return false;
#endif
}

uint32_t PortBlockOpener::send_part(
    uintptr_t native_sock,
    bool& out_done,
    const std::function<void(uint32_t dst_ipv4_be, uint16_t dst_port)>& tx_observer) {
    out_done = done();
    if (out_done) return 0u;
    const UdpSock sock = static_cast<UdpSock>(native_sock);
    if (sock == kBadSock || !is_valid_unicast_ipv4_addr(peer_ipv4_be) ||
        (!allow_loopback_for_test &&
         (is_loopback_ipv4_addr(peer_ipv4_be) || is_rfc1918_lan_ipv4_addr(peer_ipv4_be)))) {
        sent = kPortBlockSize;
        out_done = true;
        return 0u;
    }
    int old_ttl = 0;
    SockLen ttl_len = sizeof(old_ttl);
    if (getsockopt(sock, IPPROTO_IP, IP_TTL, reinterpret_cast<char*>(&old_ttl), &ttl_len) != 0 || old_ttl <= 0) {
        sent = kPortBlockSize;
        out_done = true;
        return 0u;
    }
    const int ttl = kPortBlockTtl;
    if (setsockopt(sock, IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl)) != 0) {
        sent = kPortBlockSize;
        out_done = true;
        return 0u;
    }

    const uint32_t start = port_block_start(seen_port);
    const uint32_t end = std::min<uint32_t>(sent + kPortBlockPart, kPortBlockSize);
    const uint8_t zero = 0u;
    uint32_t sent_now = 0u;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = peer_ipv4_be;
    for (; sent < end; ++sent) {
        const uint32_t port_u32 = start + sent;
        if (port_u32 == 0u || port_u32 > 65535u) continue;
        const uint16_t port = static_cast<uint16_t>(port_u32);
        dst.sin_port = htons(port);
        if (tx_observer) tx_observer(peer_ipv4_be, port);
        (void)sendto(sock, reinterpret_cast<const char*>(&zero), 1, kSendNoSigPipeFlags,
                     reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        ++sent_now;
    }
    (void)setsockopt(sock, IPPROTO_IP, IP_TTL, reinterpret_cast<const char*>(&old_ttl), sizeof(old_ttl));
    out_done = (sent >= kPortBlockSize);
    return sent_now;
}

bool set_ipv4_multicast_interface(uintptr_t native_sock, uint32_t local_ipv4_be) {
    const UdpSock sock = static_cast<UdpSock>(native_sock);
    if (sock == kBadSock || local_ipv4_be == 0u || is_loopback_ipv4_addr(local_ipv4_be)) {
        return false;
    }
    in_addr mif{};
    mif.s_addr = local_ipv4_be;
    return setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF,
                      reinterpret_cast<const char*>(&mif), sizeof(mif)) == 0;
}

std::vector<uint32_t> enumerate_rfc1918_ipv4_interfaces() {
    std::vector<uint32_t> out;
    auto push_unique = [&](uint32_t ip_be) {
        if (!is_rfc1918_lan_ipv4_addr(ip_be)) return;
        if (std::find(out.begin(), out.end(), ip_be) == out.end()) {
            out.push_back(ip_be);
        }
    };
#ifdef _WIN32
    struct MibIpAddrRowMin {
        DWORD dwAddr;
        DWORD dwIndex;
        DWORD dwMask;
        DWORD dwBCastAddr;
        DWORD dwReasmSize;
        unsigned short unused1;
        unsigned short wType;
    };
    using GetIpAddrTableFn = DWORD(WINAPI*)(void*, ULONG*, BOOL);
    static GetIpAddrTableFn p_get_ip_addr_table = []() -> GetIpAddrTableFn {
        HMODULE mod = LoadLibraryExW(L"iphlpapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) return nullptr;
        return reinterpret_cast<GetIpAddrTableFn>(
            reinterpret_cast<void*>(GetProcAddress(mod, "GetIpAddrTable")));
    }();
    if (!p_get_ip_addr_table) return out;
    ULONG sz = 0u;
    if (p_get_ip_addr_table(nullptr, &sz, FALSE) != ERROR_INSUFFICIENT_BUFFER ||
        sz < sizeof(DWORD) || sz > (1024u * 1024u)) {
        return out;
    }
    std::vector<uint8_t> buf(sz, 0u);
    if (p_get_ip_addr_table(buf.data(), &sz, FALSE) != NO_ERROR) {
        return out;
    }
    DWORD count = 0u;
    std::memcpy(&count, buf.data(), sizeof(count));
    const size_t max_rows = (buf.size() - sizeof(DWORD)) / sizeof(MibIpAddrRowMin);
    const size_t rows = std::min<size_t>(static_cast<size_t>(count), max_rows);
    for (size_t i = 0u; i < rows; ++i) {
        MibIpAddrRowMin row{};
        std::memcpy(&row, buf.data() + sizeof(DWORD) + i * sizeof(MibIpAddrRowMin), sizeof(row));
        // Skip deleted (0x0040) or disconnected (0x0008) interfaces.
        if ((row.wType & 0x0048u) != 0u) continue;
        push_unique(static_cast<uint32_t>(row.dwAddr));
    }
#elif defined(__linux__) || defined(__APPLE__)
    ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) == 0 && ifa) {
        for (const ifaddrs* cur = ifa; cur; cur = cur->ifa_next) {
            if (!cur->ifa_addr || cur->ifa_addr->sa_family != AF_INET) continue;
            if ((cur->ifa_flags & IFF_UP) == 0u || (cur->ifa_flags & IFF_LOOPBACK) != 0u) continue;
            const auto* sin = reinterpret_cast<const sockaddr_in*>(cur->ifa_addr);
            push_unique(sin->sin_addr.s_addr);
        }
        freeifaddrs(ifa);
    }
#endif
    return out;
}

std::vector<uint32_t> build_upnp_ssdp_interface_plan(uint32_t local_toward_gw_be,
                                                     const std::vector<uint32_t>& active_rfc1918_be) {
    std::vector<uint32_t> plan;
    auto push_unique = [&](uint32_t ip_be) {
        if (ip_be == 0u || is_loopback_ipv4_addr(ip_be)) return;
        if (std::find(plan.begin(), plan.end(), ip_be) == plan.end()) {
            plan.push_back(ip_be);
        }
    };
    if (is_valid_unicast_ipv4_addr(local_toward_gw_be) && !is_loopback_ipv4_addr(local_toward_gw_be)) {
        push_unique(local_toward_gw_be);
    }
    for (uint32_t ip_be : active_rfc1918_be) {
        if (is_rfc1918_lan_ipv4_addr(ip_be)) {
            push_unique(ip_be);
        }
    }
    return plan;
}

bool detect_default_gateway_ipv4(uint32_t& out_gateway_ipv4_be, uint32_t if_index) {
    out_gateway_ipv4_be = 0u;
#ifdef _WIN32
    if (if_index != 0u) {
        ULONG sz = 0u;
        if (GetIpForwardTable(nullptr, &sz, FALSE) == ERROR_INSUFFICIENT_BUFFER &&
            sz >= sizeof(DWORD) && sz <= (4u * 1024u * 1024u)) {
            std::vector<uint8_t> buf(sz, 0u);
            auto* tbl = reinterpret_cast<MIB_IPFORWARDTABLE*>(buf.data());
            if (GetIpForwardTable(tbl, &sz, FALSE) == NO_ERROR) {
                bool found = false;
                DWORD best_metric = 0u;
                for (DWORD i = 0u; i < tbl->dwNumEntries; ++i) {
                    const MIB_IPFORWARDROW& r = tbl->table[i];
                    if (r.dwForwardDest != 0u || r.dwForwardMask != 0u || r.dwForwardNextHop == 0u) continue;
                    if (r.dwForwardIfIndex != if_index) continue;
                    if (!found || r.dwForwardMetric1 < best_metric) {
                        found = true;
                        best_metric = r.dwForwardMetric1;
                        out_gateway_ipv4_be = static_cast<uint32_t>(r.dwForwardNextHop);
                    }
                }
                if (found) return true;
            }
        }
        return false;
    }
    MIB_IPFORWARDROW row{};
    if (GetBestRoute(htonl(0x08080808u), 0, &row) != NO_ERROR || row.dwForwardNextHop == 0) {
        return false;
    }
    out_gateway_ipv4_be = static_cast<uint32_t>(row.dwForwardNextHop);
    return true;
#elif defined(__linux__)
    FILE* f = std::fopen("/proc/net/route", "r");
    if (!f) return false;
    char line[512];
    bool header = true;
    bool found = false;
    unsigned long best_metric = 0;
    while (std::fgets(line, sizeof(line), f)) {
        if (header) {
            header = false;
            continue;
        }
        char iface[64];
        unsigned long dest = 0, gw = 0, flags = 0, ref = 0, use = 0, metric = 0, mask = 0;
        if (std::sscanf(line, "%63s %lx %lx %lx %lu %lu %lu %lx", iface, &dest, &gw, &flags, &ref, &use, &metric,
                        &mask) != 8) {
            continue;
        }
        if (dest != 0 || mask != 0 || gw == 0 || (flags & 0x3ul) != 0x3ul) continue;
        if (if_index != 0u && static_cast<uint32_t>(if_nametoindex(iface)) != if_index) continue;
        if (!found || metric < best_metric) {
            found = true;
            best_metric = metric;
            out_gateway_ipv4_be = static_cast<uint32_t>(gw);
        }
    }
    std::fclose(f);
    return found;
#else
    (void)if_index;
    return false;
#endif
}

bool natpmp_get_external_address(uint32_t gateway_ipv4_be,
                                 NatPmpExternalAddrResponse& out,
                                 int tries,
                                 uint32_t first_wait_ms,
                                 uint16_t server_port) {
    return natpmp_get_external_address_internal(gateway_ipv4_be, out, tries, first_wait_ms, server_port, nullptr);
}

bool natpmp_map_udp(uint32_t gateway_ipv4_be,
                    uint16_t internal_port,
                    uint16_t external_port,
                    uint32_t lifetime_s,
                    NatPmpMapResponse& out,
                    int tries,
                    uint32_t first_wait_ms,
                    uint16_t server_port) {
    return natpmp_map_udp_internal(gateway_ipv4_be, internal_port, external_port, lifetime_s, out, tries, first_wait_ms,
                                   server_port, nullptr);
}

bool pcp_map_udp(uint32_t gateway_ipv4_be,
                 uint32_t client_ipv4_be,
                 uint16_t internal_port,
                 uint16_t external_port,
                 uint32_t lifetime_s,
                 PcpMapResponse& out,
                 int tries,
                 uint32_t first_wait_ms,
                 uint16_t server_port) {
    return pcp_map_udp_internal(gateway_ipv4_be, client_ipv4_be, internal_port, external_port, lifetime_s, out, tries,
                                first_wait_ms, server_port, nullptr);
}

// ------------------------------------------------ Async Background Port Mapper (3-Way Parallel Race)

namespace {

// Quick bounded liveness probe of gateway UDP port 5351 (RFC 6886 NAT-PMP / RFC 6887 PCP).
// Aborts immediately on ICMP Port Unreachable or returns true on any valid reply >= 4 bytes.
bool probe_port5351_alive_internal(uint32_t gateway_ipv4_be,
                                   uint32_t local_ipv4_be,
                                   const std::atomic<bool>* abort_flag,
                                   const NetworkAdapterInfo* chosen_adapter = nullptr) {
    if (gateway_ipv4_be == 0u || is_loopback_ipv4_addr(gateway_ipv4_be) || aborted(abort_flag)) {
        return false;
    }
    ensure_wsa();
    UdpSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) return false;
    disable_sigpipe(s);
    set_nonblocking(s);
    if (chosen_adapter) {
        (void)apply_chosen_adapter(static_cast<uintptr_t>(s), *chosen_adapter, false);
    }

    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(kNatPmpPort);
    to.sin_addr.s_addr = gateway_ipv4_be;
    if (connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) != 0) {
        close_sock(s);
        return false;
    }

    const std::array<uint8_t, 2> natpmp_req = encode_natpmp_external_address_request();
    std::array<uint8_t, 24> pcp_announce{};
    pcp_announce[0] = kPcpVersion;
    pcp_announce[1] = 0u; // PCP ANNOUNCE opcode (RFC 6887 Section 14.1)
    if (local_ipv4_be != 0u) {
        pcp_announce[18] = 0xFFu;
        pcp_announce[19] = 0xFFu;
        std::memcpy(pcp_announce.data() + 20u, &local_ipv4_be, 4u);
    }

    uint32_t wait_ms = 150u;
    for (int t = 0; t < 2 && !aborted(abort_flag); ++t, wait_ms = 250u) {
        if (send(s, reinterpret_cast<const char*>(natpmp_req.data()),
                 static_cast<int>(natpmp_req.size()), kSendNoSigPipeFlags) < 0) {
            break;
        }
        if (local_ipv4_be != 0u) {
            (void)send(s, reinterpret_cast<const char*>(pcp_announce.data()),
                       static_cast<int>(pcp_announce.size()), kSendNoSigPipeFlags);
        }
        const uint64_t deadline_us = steady_now_us() + uint64_t(wait_ms) * 1000ull;
        while (!aborted(abort_flag)) {
            const uint64_t now = steady_now_us();
            if (now >= deadline_us) break;
            const uint32_t rem_ms = static_cast<uint32_t>(std::max<uint64_t>(1ull, (deadline_us - now) / 1000ull));
            const uint32_t slice_ms = abort_flag ? std::min<uint32_t>(rem_ms, 10u) : rem_ms;
            if (!wait_socket_ready(s, /*for_write=*/false, slice_ms)) continue;
            std::array<uint8_t, 64> buf{};
            const int n = static_cast<int>(recv(s, reinterpret_cast<char*>(buf.data()),
                                                static_cast<int>(buf.size()), 0));
            if (n < 0) {
                if (sock_err_refused(last_sock_err())) {
                    close_sock(s);
                    return false;
                }
                continue;
            }
            if (n >= 4 && (buf[0] == kNatPmpVersion || buf[0] == kPcpVersion)) {
                close_sock(s);
                return true;
            }
        }
    }
    close_sock(s);
    return false;
}

struct SharedBootDiscoveryCache {
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<NetworkAdapterInfo> adapter;
    bool started = false;
    bool done = false;
    bool igd_ok = false;
    bool port5351_alive = false;
    bool router_has_no_ipv4 = false;
    IgdServiceInfo igd{};
    std::string lan_ip;
    uint32_t gw_be = 0u;
    uint32_t local_ip_be = 0u;
};

std::shared_ptr<SharedBootDiscoveryCache> shared_boot_cache_ptr() {
    // Intentionally immortal so static-destruction-order differences between
    // NatPortMapper::shared_boot_mapper() and this cache can never cause UAF.
    static auto* const holder = new std::shared_ptr<SharedBootDiscoveryCache>(
        std::make_shared<SharedBootDiscoveryCache>());
    return *holder;
}

SharedBootDiscoveryCache& shared_boot_cache() {
    return *shared_boot_cache_ptr();
}

} // namespace

struct NatPortMapper::Impl {
    mutable std::mutex mutex;
    mutable std::condition_variable cv;
    std::thread worker;
    std::thread boot_worker;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> race_abort{false};
    std::atomic<bool> boot_stop_requested{false};

    // Cached boot pre-discovery state.
    std::optional<NetworkAdapterInfo> chosen_adapter;
    bool boot_started = false;
    bool boot_done = false;
    bool cached_igd_ok = false;
    bool cached_port5351_alive = false;
    bool cached_router_has_no_ipv4 = false;
    IgdServiceInfo cached_igd{};
    std::string cached_lan_ip;
    uint32_t cached_gw_be = 0u;
    uint32_t cached_local_ip_be = 0u;

    NatMappingStatus status{};
    IgdServiceInfo igd_svc{};
    uint32_t gateway_be = 0u;
    uint32_t client_ip_be = 0u;
    uint16_t gateway_port = kNatPmpPort;
    bool used_test_overrides = false;
};

NatPortMapper& NatPortMapper::shared_boot_mapper() {
    static NatPortMapper instance;
    return instance;
}

NatPortMapper::NatPortMapper() : impl_(new Impl()) {}

NatPortMapper::~NatPortMapper() {
    unmap_and_stop();
    if (impl_) {
        impl_->boot_stop_requested.store(true, std::memory_order_release);
        if (impl_->boot_worker.joinable()) impl_->boot_worker.join();
    }
    delete impl_;
    impl_ = nullptr;
}

void NatPortMapper::start_boot_discovery_async() {
    if (!impl_ || nat_traversal_env_disabled()) return;
    std::optional<NetworkAdapterInfo> adapter_copy;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->boot_started) return;
        impl_->boot_started = true;
        impl_->boot_done = false;
        adapter_copy = impl_->chosen_adapter;
    }
    {
        auto& sc = shared_boot_cache();
        std::lock_guard slock(sc.mutex);
        if (sc.done && sc.adapter == adapter_copy) {
            std::lock_guard lock(impl_->mutex);
            impl_->cached_igd_ok = sc.igd_ok;
            impl_->cached_port5351_alive = sc.port5351_alive;
            impl_->cached_router_has_no_ipv4 = sc.router_has_no_ipv4;
            impl_->cached_igd = sc.igd;
            impl_->cached_lan_ip = sc.lan_ip;
            impl_->cached_gw_be = sc.gw_be;
            impl_->cached_local_ip_be = sc.local_ip_be;
            impl_->boot_done = true;
            impl_->cv.notify_all();
            return;
        }
        sc.adapter = adapter_copy;
        sc.started = true;
        sc.done = false;
    }
    impl_->boot_stop_requested.store(false, std::memory_order_release);
    auto sc_ref = shared_boot_cache_ptr();
    impl_->boot_worker = std::thread([this, sc_ref = std::move(sc_ref), adapter_copy] {
        const NetworkAdapterInfo* adp_ptr = adapter_copy ? &(*adapter_copy) : nullptr;
        IgdServiceInfo igd{};
        std::string lan_ip;
        bool igd_ok = false;
        bool router_has_no_ipv4 = false;
        std::thread upnp_probe([&] {
            igd_ok = upnp_discover_igd_internal(igd, lan_ip, kDefaultUpnpSsdpDiscoveryTimeoutMs,
                                                &impl_->boot_stop_requested, false, 0u, 1900u, adp_ptr);
            if (igd_ok && !impl_->boot_stop_requested.load(std::memory_order_acquire)) {
                std::string ext_ip;
                bool empty_or_zero = false;
                if (!upnp_get_external_ip_internal(igd, ext_ip, 350u, &impl_->boot_stop_requested, false,
                                                   &empty_or_zero) &&
                    empty_or_zero) {
                    router_has_no_ipv4 = true;
                }
            }
        });
        uint32_t gw_be = 0u;
        uint32_t local_be = 0u;
        bool port5351_alive = false;
        if (!impl_->boot_stop_requested.load(std::memory_order_acquire) &&
            detect_default_gateway_ipv4(gw_be, adp_ptr ? adp_ptr->if_index : 0u) &&
            gw_be != 0u && !is_loopback_ipv4_addr(gw_be)) {
            if (adp_ptr && !adp_ptr->address.empty()) {
                in_addr ca{};
                if (inet_pton(AF_INET, adp_ptr->address.c_str(), &ca) == 1) local_be = ca.s_addr;
            }
            if (local_be == 0u) local_be = detect_local_ipv4_toward(gw_be);
            port5351_alive = probe_port5351_alive_internal(gw_be, local_be, &impl_->boot_stop_requested, adp_ptr);
        }
        if (upnp_probe.joinable()) upnp_probe.join();
        if (!impl_->boot_stop_requested.load(std::memory_order_acquire)) {
            auto& sc = *sc_ref;
            std::lock_guard slock(sc.mutex);
            if (sc.adapter == adapter_copy) {
                sc.igd_ok = igd_ok;
                sc.port5351_alive = port5351_alive;
                sc.router_has_no_ipv4 = router_has_no_ipv4;
                sc.igd = igd;
                sc.lan_ip = lan_ip;
                sc.gw_be = gw_be;
                sc.local_ip_be = local_be;
                sc.done = true;
                sc.cv.notify_all();
            }
        }
        {
            std::lock_guard lock(impl_->mutex);
            if (impl_->chosen_adapter == adapter_copy) {
                impl_->cached_igd_ok = igd_ok;
                impl_->cached_port5351_alive = port5351_alive;
                impl_->cached_router_has_no_ipv4 = router_has_no_ipv4;
                impl_->cached_igd = std::move(igd);
                impl_->cached_lan_ip = std::move(lan_ip);
                impl_->cached_gw_be = gw_be;
                impl_->cached_local_ip_be = local_be;
                impl_->boot_done = true;
            }
        }
        impl_->cv.notify_all();
    });
}

void NatPortMapper::set_chosen_adapter(const std::optional<NetworkAdapterInfo>& adapter) {
    if (!impl_) return;
    bool changed = false;
    bool restart_boot = false;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->chosen_adapter == adapter) return;
        changed = true;
        restart_boot = impl_->boot_started;
    }
    if (!changed) return;
    unmap_and_stop();
    impl_->boot_stop_requested.store(true, std::memory_order_release);
    if (impl_->boot_worker.joinable()) impl_->boot_worker.join();
    {
        std::lock_guard lock(impl_->mutex);
        impl_->chosen_adapter = adapter;
        impl_->boot_started = false;
        impl_->boot_done = false;
        impl_->cached_igd_ok = false;
        impl_->cached_port5351_alive = false;
        impl_->cached_router_has_no_ipv4 = false;
        impl_->cached_igd = IgdServiceInfo{};
        impl_->cached_lan_ip.clear();
        impl_->cached_gw_be = 0u;
        impl_->cached_local_ip_be = 0u;
    }
    {
        auto& sc = shared_boot_cache();
        std::lock_guard slock(sc.mutex);
        if (sc.adapter != adapter) {
            sc.adapter = adapter;
            sc.started = false;
            sc.done = false;
            sc.igd_ok = false;
            sc.port5351_alive = false;
            sc.router_has_no_ipv4 = false;
            sc.igd = IgdServiceInfo{};
            sc.lan_ip.clear();
            sc.gw_be = 0u;
            sc.local_ip_be = 0u;
            sc.cv.notify_all();
        }
    }
    if (restart_boot) {
        start_boot_discovery_async();
    }
}

std::optional<NetworkAdapterInfo> NatPortMapper::chosen_adapter() const {
    if (!impl_) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    return impl_->chosen_adapter;
}

bool NatPortMapper::boot_discovery_done() const {
    if (!impl_) return true;
    std::optional<NetworkAdapterInfo> adp;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->boot_done) return true;
        adp = impl_->chosen_adapter;
    }
    auto& sc = shared_boot_cache();
    std::lock_guard slock(sc.mutex);
    return sc.done && sc.adapter == adp;
}

bool NatPortMapper::boot_confirmed_no_mapper() const {
    if (!impl_) return false;
    std::optional<NetworkAdapterInfo> adp;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->used_test_overrides) return false;
        if (impl_->boot_done) {
            return !impl_->cached_igd_ok && !impl_->cached_port5351_alive;
        }
        adp = impl_->chosen_adapter;
    }
    auto& sc = shared_boot_cache();
    std::lock_guard slock(sc.mutex);
    return sc.done && sc.adapter == adp && !sc.igd_ok && !sc.port5351_alive;
}

void NatPortMapper::reset_shared_boot_cache_for_test() {
    auto& sc = shared_boot_cache();
    std::lock_guard slock(sc.mutex);
    sc.adapter.reset();
    sc.started = false;
    sc.done = false;
    sc.igd_ok = false;
    sc.port5351_alive = false;
    sc.router_has_no_ipv4 = false;
    sc.igd = IgdServiceInfo{};
    sc.lan_ip.clear();
    sc.gw_be = 0u;
    sc.local_ip_be = 0u;
    sc.cv.notify_all();
}

void NatPortMapper::set_shared_boot_cache_no_mapper_for_test(bool no_mapper) {
    auto& sc = shared_boot_cache();
    std::lock_guard slock(sc.mutex);
    sc.started = true;
    sc.done = true;
    sc.igd_ok = !no_mapper;
    sc.port5351_alive = !no_mapper;
    sc.router_has_no_ipv4 = false;
    sc.igd = IgdServiceInfo{};
    sc.lan_ip.clear();
    sc.gw_be = 0u;
    sc.local_ip_be = 0u;
    sc.cv.notify_all();
}

void NatPortMapper::map_udp_port_async(uint16_t internal_port,
                                       uint32_t target_ipv4_be,
                                       bool relay_only,
                                       uint32_t lease_s) {
    unmap_and_stop();
    if (internal_port == 0u || !should_enable_nat_traversal(target_ipv4_be, relay_only, true)) {
        std::lock_guard lock(impl_->mutex);
        impl_->status = NatMappingStatus{};
        impl_->status.discovery_done = true;
        impl_->cv.notify_all();
        return;
    }

    if (boot_confirmed_no_mapper()) {
        std::lock_guard lock(impl_->mutex);
        impl_->status = NatMappingStatus{};
        impl_->status.internal_port = internal_port;
        impl_->status.discovery_done = true;
        impl_->cv.notify_all();
        return;
    }

    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->race_abort.store(false, std::memory_order_release);
    std::optional<NetworkAdapterInfo> adapter_copy;
    {
        std::lock_guard lock(impl_->mutex);
        impl_->status = NatMappingStatus{};
        impl_->status.internal_port = internal_port;
        impl_->used_test_overrides = false;
        adapter_copy = impl_->chosen_adapter;
    }

    impl_->worker = std::thread([this, internal_port, lease_s, adapter_copy] {
        const NetworkAdapterInfo* adp_ptr = adapter_copy ? &(*adapter_copy) : nullptr;
        // True 3-way parallel race: UPnP IGD + RFC 6887 PCP + RFC 6886 NAT-PMP.
        // Whichever protocol succeeds first wins immediately and aborts the other two.
        enum class ClaimOutcome {
            kWon,
            kLostSameMapping,
            kLostDifferentMapping,
            kStopped,
        };
        std::atomic<bool> winner_claimed{false};

        auto effective_ext_port = [](const NatMappingStatus& s) -> uint16_t {
            return s.external_port != 0u ? s.external_port : s.internal_port;
        };

        auto sync_abort = [&]() -> bool {
            if (impl_->stop_requested.load(std::memory_order_acquire)) {
                impl_->race_abort.store(true, std::memory_order_release);
                return true;
            }
            return impl_->race_abort.load(std::memory_order_acquire) ||
                   winner_claimed.load(std::memory_order_acquire);
        };

        auto try_claim_winner = [&](const NatMappingStatus& st_win,
                                    const IgdServiceInfo& igd_win,
                                    uint32_t gw_win,
                                    uint32_t local_win,
                                    uint16_t gw_port_win) -> ClaimOutcome {
            std::lock_guard lock(impl_->mutex);
            if (winner_claimed.load(std::memory_order_acquire)) {
                const bool same_mapping =
                    impl_->status.mapped &&
                    impl_->status.internal_port == st_win.internal_port &&
                    effective_ext_port(impl_->status) == effective_ext_port(st_win);
                return same_mapping ? ClaimOutcome::kLostSameMapping : ClaimOutcome::kLostDifferentMapping;
            }
            if (impl_->stop_requested.load(std::memory_order_acquire)) {
                return ClaimOutcome::kStopped;
            }
            winner_claimed.store(true, std::memory_order_release);
            impl_->race_abort.store(true, std::memory_order_release);
            NatMappingStatus pub = st_win;
            pub.discovery_done = true;
            impl_->status = pub;
            impl_->igd_svc = igd_win;
            impl_->gateway_be = gw_win;
            impl_->client_ip_be = local_win;
            impl_->gateway_port = gw_port_win;
            impl_->cv.notify_all();
            return ClaimOutcome::kWon;
        };

        // Snapshot any instance or process-wide boot pre-discovery cache.
        bool boot_checked = false;
        bool have_cached_igd = false;
        bool cached_port5351 = false;
        bool cached_no_ipv4 = false;
        IgdServiceInfo cached_igd{};
        std::string cached_lan_ip;
        uint32_t cached_gw = 0u;
        uint32_t cached_local = 0u;
        {
            std::lock_guard lock(impl_->mutex);
            if (impl_->boot_done) {
                boot_checked = true;
                have_cached_igd = impl_->cached_igd_ok;
                cached_port5351 = impl_->cached_port5351_alive;
                cached_no_ipv4 = impl_->cached_router_has_no_ipv4;
                cached_igd = impl_->cached_igd;
                cached_lan_ip = impl_->cached_lan_ip;
                cached_gw = impl_->cached_gw_be;
                cached_local = impl_->cached_local_ip_be;
            }
        }
        if (!boot_checked) {
            auto& sc = shared_boot_cache();
            std::unique_lock slock(sc.mutex);
            if (sc.adapter == adapter_copy && sc.started && !sc.done && !sync_abort()) {
                // If process-wide boot discovery is actively finishing, wait briefly (abort-aware)
                // so we reuse its SSDP/gateway result instead of issuing duplicate SSDP broadcasts.
                const uint64_t wait_deadline =
                    steady_now_us() + uint64_t(kDefaultUpnpSsdpDiscoveryTimeoutMs) * 1000ull;
                while (sc.adapter == adapter_copy && !sc.done && !sync_abort() && steady_now_us() < wait_deadline) {
                    sc.cv.wait_for(slock, std::chrono::milliseconds(15));
                }
            }
            if (sc.adapter == adapter_copy && sc.done) {
                boot_checked = true;
                have_cached_igd = sc.igd_ok;
                cached_port5351 = sc.port5351_alive;
                cached_no_ipv4 = sc.router_has_no_ipv4;
                cached_igd = sc.igd;
                cached_lan_ip = sc.lan_ip;
                cached_gw = sc.gw_be;
                cached_local = sc.local_ip_be;
            }
        }

        if (boot_checked && !have_cached_igd && !cached_port5351) {
            NatMappingStatus st{};
            st.internal_port = internal_port;
            st.discovery_done = true;
            {
                std::lock_guard lock(impl_->mutex);
                impl_->status = st;
            }
            impl_->cv.notify_all();
            return;
        }

        // Resolve default gateway once before fanning out PCP & NAT-PMP concurrently.
        uint32_t gw_be = cached_gw;
        uint32_t local_ip_be = cached_local;
        if (gw_be == 0u && !sync_abort()) {
            detect_default_gateway_ipv4(gw_be, adp_ptr ? adp_ptr->if_index : 0u);
        }
        if (gw_be != 0u && !is_loopback_ipv4_addr(gw_be) && local_ip_be == 0u && !sync_abort()) {
            if (adp_ptr && !adp_ptr->address.empty()) {
                in_addr ca{};
                if (inet_pton(AF_INET, adp_ptr->address.c_str(), &ca) == 1) local_ip_be = ca.s_addr;
            }
            if (local_ip_be == 0u) local_ip_be = detect_local_ipv4_toward(gw_be);
        }

        std::atomic<bool> upnp_igd_found{false};
        std::atomic<bool> upnp_router_has_no_ipv4{false};

        // Branch 1: UPnP IGD (SSDP + XML + SOAP).
        std::thread upnp_branch([&] {
            if (sync_abort()) return;
            if (boot_checked && !have_cached_igd) {
                return;
            }
            IgdServiceInfo igd = cached_igd;
            std::string lan_ip = cached_lan_ip;
            if (!have_cached_igd) {
                if (!upnp_discover_igd_internal(igd, lan_ip, kDefaultUpnpSsdpDiscoveryTimeoutMs,
                                                &impl_->race_abort, false, 0u, 1900u, adp_ptr) ||
                    sync_abort()) {
                    return;
                }
            }
            upnp_igd_found.store(true, std::memory_order_release);
            if (have_cached_igd && cached_no_ipv4) {
                upnp_router_has_no_ipv4.store(true, std::memory_order_release);
            }
            if (!upnp_add_udp_mapping_internal(igd, lan_ip, internal_port, lease_s, "Sm4shNet UDP", 750u,
                                               &impl_->race_abort)) {
                // DS-Lite AFTR detection (BrawlOnline #800): even when AddPortMapping fails,
                // query GetExternalIPAddress (bounded to 350 ms) to detect an IGD with no IPv4 WAN address.
                if (!upnp_router_has_no_ipv4.load(std::memory_order_acquire) && !sync_abort()) {
                    std::string ext_ip;
                    bool empty_or_zero = false;
                    if (!upnp_get_external_ip_internal(igd, ext_ip, 350u, &impl_->race_abort, false,
                                                       &empty_or_zero) &&
                        empty_or_zero) {
                        upnp_router_has_no_ipv4.store(true, std::memory_order_release);
                        auto& sc = shared_boot_cache();
                        std::lock_guard slock(sc.mutex);
                        if (sc.done && sc.igd_ok) sc.router_has_no_ipv4 = true;
                    }
                }
                return;
            }
            NatMappingStatus st{};
            st.internal_port = internal_port;
            st.mapped = true;
            st.method = NatMappingMethod::kUpnpIgd;
            st.external_port = internal_port;
            st.igd_found = true;
            std::string ext_ip;
            bool empty_or_zero = false;
            if (!sync_abort()) {
                if (upnp_get_external_ip_internal(igd, ext_ip, 450u, &impl_->race_abort, false, &empty_or_zero)) {
                    st.external_ip = ext_ip;
                    in_addr a{};
                    if (inet_pton(AF_INET, ext_ip.c_str(), &a) == 1) {
                        st.external_ip_is_private = is_private_ipv4_addr(a.s_addr);
                    }
                } else if (empty_or_zero) {
                    st.router_has_no_ipv4 = true;
                    upnp_router_has_no_ipv4.store(true, std::memory_order_release);
                }
            }
            const ClaimOutcome outcome = try_claim_winner(st, igd, 0u, 0u, kNatPmpPort);
            if (outcome == ClaimOutcome::kLostDifferentMapping) {
                upnp_delete_udp_mapping_internal(igd, effective_ext_port(st), 200u, &impl_->stop_requested);
            } else if (outcome == ClaimOutcome::kStopped) {
                upnp_delete_udp_mapping_internal(igd, effective_ext_port(st), 25u, nullptr);
            }
        });

        // Branch 2: RFC 6887 PCP MAP UDP (concurrent with UPnP & NAT-PMP!).
        std::thread pcp_branch([&] {
            if (sync_abort() || gw_be == 0u || is_loopback_ipv4_addr(gw_be) ||
                local_ip_be == 0u || is_loopback_ipv4_addr(local_ip_be)) {
                return;
            }
            PcpMapResponse pcp_resp{};
            if (pcp_map_udp_internal(gw_be, local_ip_be, internal_port, internal_port, lease_s, pcp_resp, 2, 150u,
                                     kNatPmpPort, &impl_->race_abort, adp_ptr) &&
                pcp_resp.result_code == 0u && pcp_resp.external_port != 0u) {
                NatMappingStatus st{};
                st.internal_port = internal_port;
                st.mapped = true;
                st.method = NatMappingMethod::kPcp;
                st.external_port = pcp_resp.external_port;
                if (pcp_resp.is_ipv4_mapped && pcp_resp.external_ipv4_be != 0u) {
                    st.external_ip = ipv4_be_to_string(pcp_resp.external_ipv4_be);
                    st.external_ip_is_private = is_private_ipv4_addr(pcp_resp.external_ipv4_be);
                }
                const ClaimOutcome outcome = try_claim_winner(st, IgdServiceInfo{}, gw_be, local_ip_be, kNatPmpPort);
                if (outcome == ClaimOutcome::kLostDifferentMapping) {
                    PcpMapResponse unused{};
                    pcp_map_udp_internal(gw_be, local_ip_be, internal_port, 0u, 0u, unused, 1, 100u, kNatPmpPort,
                                         &impl_->stop_requested, adp_ptr);
                } else if (outcome == ClaimOutcome::kStopped) {
                    PcpMapResponse unused{};
                    pcp_map_udp_internal(gw_be, local_ip_be, internal_port, 0u, 0u, unused, 1, 25u, kNatPmpPort,
                                         nullptr, adp_ptr);
                }
            }
        });

        // Branch 3: RFC 6886 NAT-PMP MAP UDP (concurrent with UPnP & PCP!).
        if (!sync_abort() && gw_be != 0u && !is_loopback_ipv4_addr(gw_be)) {
            NatPmpExternalAddrResponse ext{};
            if (natpmp_get_external_address_internal(gw_be, ext, 2, 150u, kNatPmpPort, &impl_->race_abort, adp_ptr) &&
                ext.result_code == 0u && !sync_abort()) {
                NatPmpMapResponse mresp{};
                if (natpmp_map_udp_internal(gw_be, internal_port, internal_port, lease_s, mresp, 2, 150u,
                                            kNatPmpPort, &impl_->race_abort, adp_ptr) &&
                    mresp.result_code == 0u && mresp.external_port != 0u) {
                    NatMappingStatus st{};
                    st.internal_port = internal_port;
                    st.mapped = true;
                    st.method = NatMappingMethod::kNatPmp;
                    st.external_port = mresp.external_port;
                    st.external_ip = ipv4_be_to_string(ext.external_ipv4_be);
                    st.external_ip_is_private = is_private_ipv4_addr(ext.external_ipv4_be);
                    const ClaimOutcome outcome =
                        try_claim_winner(st, IgdServiceInfo{}, gw_be, local_ip_be, kNatPmpPort);
                    if (outcome == ClaimOutcome::kLostDifferentMapping) {
                        NatPmpMapResponse unused{};
                        natpmp_map_udp_internal(gw_be, internal_port, 0u, 0u, unused, 1, 100u, kNatPmpPort,
                                                &impl_->stop_requested, adp_ptr);
                    } else if (outcome == ClaimOutcome::kStopped) {
                        NatPmpMapResponse unused{};
                        natpmp_map_udp_internal(gw_be, internal_port, 0u, 0u, unused, 1, 25u, kNatPmpPort, nullptr,
                                                adp_ptr);
                    }
                }
            }
        }

        if (impl_->stop_requested.load(std::memory_order_acquire)) {
            impl_->race_abort.store(true, std::memory_order_release);
        }
        if (upnp_branch.joinable()) upnp_branch.join();
        if (pcp_branch.joinable()) pcp_branch.join();

        if (!winner_claimed.load(std::memory_order_acquire)) {
            NatMappingStatus st{};
            st.internal_port = internal_port;
            st.discovery_done = true;
            st.igd_found = upnp_igd_found.load(std::memory_order_acquire);
            st.router_has_no_ipv4 = st.igd_found && upnp_router_has_no_ipv4.load(std::memory_order_acquire);
            {
                std::lock_guard lock(impl_->mutex);
                impl_->status = st;
            }
            impl_->cv.notify_all();
        }
    });
}

void NatPortMapper::map_udp_port_with_overrides_async(uint16_t internal_port,
                                                      const NatMapperTestOverrides& overrides,
                                                      uint32_t lease_s) {
    unmap_and_stop();
    if (internal_port == 0u) {
        std::lock_guard lock(impl_->mutex);
        impl_->status = NatMappingStatus{};
        impl_->status.discovery_done = true;
        impl_->cv.notify_all();
        return;
    }

    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->race_abort.store(false, std::memory_order_release);
    {
        std::lock_guard lock(impl_->mutex);
        impl_->status = NatMappingStatus{};
        impl_->status.internal_port = internal_port;
        impl_->used_test_overrides = true;
    }

    impl_->worker = std::thread([this, internal_port, overrides, lease_s] {
        enum class ClaimOutcome {
            kWon,
            kLostSameMapping,
            kLostDifferentMapping,
            kStopped,
        };
        std::atomic<bool> winner_claimed{false};

        auto effective_ext_port = [](const NatMappingStatus& s) -> uint16_t {
            return s.external_port != 0u ? s.external_port : s.internal_port;
        };

        auto sync_abort = [&]() -> bool {
            if (impl_->stop_requested.load(std::memory_order_acquire)) {
                impl_->race_abort.store(true, std::memory_order_release);
                return true;
            }
            return impl_->race_abort.load(std::memory_order_acquire) ||
                   winner_claimed.load(std::memory_order_acquire);
        };

        auto try_claim_winner = [&](const NatMappingStatus& st_win,
                                    const IgdServiceInfo& igd_win,
                                    uint32_t gw_win,
                                    uint32_t local_win,
                                    uint16_t gw_port_win) -> ClaimOutcome {
            std::lock_guard lock(impl_->mutex);
            if (winner_claimed.load(std::memory_order_acquire)) {
                const bool same_mapping =
                    impl_->status.mapped &&
                    impl_->status.internal_port == st_win.internal_port &&
                    effective_ext_port(impl_->status) == effective_ext_port(st_win);
                return same_mapping ? ClaimOutcome::kLostSameMapping : ClaimOutcome::kLostDifferentMapping;
            }
            if (impl_->stop_requested.load(std::memory_order_acquire)) {
                return ClaimOutcome::kStopped;
            }
            winner_claimed.store(true, std::memory_order_release);
            impl_->race_abort.store(true, std::memory_order_release);
            NatMappingStatus pub = st_win;
            pub.discovery_done = true;
            impl_->status = pub;
            impl_->igd_svc = igd_win;
            impl_->gateway_be = gw_win;
            impl_->client_ip_be = local_win;
            impl_->gateway_port = gw_port_win;
            impl_->cv.notify_all();
            return ClaimOutcome::kWon;
        };

        const uint32_t op_ms = std::clamp<uint32_t>(overrides.op_timeout_ms, 50u, 1500u);
        std::atomic<bool> upnp_igd_found{false};
        std::atomic<bool> upnp_router_has_no_ipv4{false};

        std::thread upnp_branch([&] {
            if (!overrides.enable_upnp || sync_abort()) return;
            IgdServiceInfo igd = overrides.upnp_service;
            std::string lan_ip = overrides.upnp_lan_ip;
            if (overrides.upnp_ssdp_port != 0u) {
                const uint32_t ssdp_ip =
                    (overrides.upnp_ssdp_ipv4_be != 0u) ? overrides.upnp_ssdp_ipv4_be : htonl(INADDR_LOOPBACK);
                if (!upnp_discover_igd_internal(igd, lan_ip, kDefaultUpnpSsdpDiscoveryTimeoutMs, &impl_->race_abort,
                                                /*allow_loopback_test=*/true, ssdp_ip, overrides.upnp_ssdp_port) ||
                    sync_abort()) {
                    return;
                }
                if (lan_ip.empty() && !overrides.upnp_lan_ip.empty()) {
                    lan_ip = overrides.upnp_lan_ip;
                }
            }
            if (!igd.control_url.empty() && !igd.service_type.empty()) {
                upnp_igd_found.store(true, std::memory_order_release);
            }
            if (!upnp_add_udp_mapping_internal(igd, lan_ip, internal_port, lease_s,
                                               "Sm4shNet UDP", op_ms, &impl_->race_abort,
                                               /*allow_loopback_test=*/true)) {
                if (!sync_abort()) {
                    std::string ext_ip;
                    bool empty_or_zero = false;
                    if (!upnp_get_external_ip_internal(igd, ext_ip,
                                                       std::min<uint32_t>(op_ms, 350u), &impl_->race_abort,
                                                       /*allow_loopback_test=*/true, &empty_or_zero) &&
                        empty_or_zero) {
                        upnp_router_has_no_ipv4.store(true, std::memory_order_release);
                    }
                }
                return;
            }
            NatMappingStatus st{};
            st.internal_port = internal_port;
            st.mapped = true;
            st.method = NatMappingMethod::kUpnpIgd;
            st.external_port = internal_port;
            st.igd_found = true;
            std::string ext_ip;
            bool empty_or_zero = false;
            if (!sync_abort()) {
                if (upnp_get_external_ip_internal(igd, ext_ip, op_ms, &impl_->race_abort,
                                                  /*allow_loopback_test=*/true, &empty_or_zero)) {
                    st.external_ip = ext_ip;
                    in_addr a{};
                    if (inet_pton(AF_INET, ext_ip.c_str(), &a) == 1) {
                        st.external_ip_is_private = is_private_ipv4_addr(a.s_addr);
                    }
                } else if (empty_or_zero) {
                    st.router_has_no_ipv4 = true;
                    upnp_router_has_no_ipv4.store(true, std::memory_order_release);
                }
            }
            const ClaimOutcome outcome = try_claim_winner(st, igd, 0u, 0u, kNatPmpPort);
            if (outcome == ClaimOutcome::kLostDifferentMapping) {
                upnp_delete_udp_mapping_internal(igd, effective_ext_port(st), 150u,
                                                 &impl_->stop_requested, /*allow_loopback_test=*/true);
            } else if (outcome == ClaimOutcome::kStopped) {
                upnp_delete_udp_mapping_internal(igd, effective_ext_port(st), 25u, nullptr,
                                                 /*allow_loopback_test=*/true);
            }
        });

        std::thread pcp_branch([&] {
            if (!overrides.enable_pcp || sync_abort()) return;
            PcpMapResponse pcp_resp{};
            if (pcp_map_udp_internal(overrides.pcp_gateway_be, overrides.pcp_client_be, internal_port, internal_port,
                                     lease_s, pcp_resp, 2, op_ms / 2u, overrides.pcp_server_port,
                                     &impl_->race_abort) &&
                pcp_resp.result_code == 0u && pcp_resp.external_port != 0u) {
                NatMappingStatus st{};
                st.internal_port = internal_port;
                st.mapped = true;
                st.method = NatMappingMethod::kPcp;
                st.external_port = pcp_resp.external_port;
                if (pcp_resp.is_ipv4_mapped && pcp_resp.external_ipv4_be != 0u) {
                    st.external_ip = ipv4_be_to_string(pcp_resp.external_ipv4_be);
                    st.external_ip_is_private = is_private_ipv4_addr(pcp_resp.external_ipv4_be);
                }
                const ClaimOutcome outcome = try_claim_winner(st, IgdServiceInfo{}, overrides.pcp_gateway_be,
                                                              overrides.pcp_client_be, overrides.pcp_server_port);
                if (outcome == ClaimOutcome::kLostDifferentMapping) {
                    PcpMapResponse unused{};
                    pcp_map_udp_internal(overrides.pcp_gateway_be, overrides.pcp_client_be, internal_port, 0u, 0u,
                                         unused, 1, 80u, overrides.pcp_server_port, &impl_->stop_requested);
                } else if (outcome == ClaimOutcome::kStopped) {
                    PcpMapResponse unused{};
                    pcp_map_udp_internal(overrides.pcp_gateway_be, overrides.pcp_client_be, internal_port, 0u, 0u,
                                         unused, 1, 25u, overrides.pcp_server_port, nullptr);
                }
            }
        });

        if (overrides.enable_natpmp && !sync_abort()) {
            NatPmpExternalAddrResponse ext{};
            if (natpmp_get_external_address_internal(overrides.natpmp_gateway_be, ext, 2, op_ms / 2u,
                                                     overrides.natpmp_server_port, &impl_->race_abort) &&
                ext.result_code == 0u && !sync_abort()) {
                NatPmpMapResponse mresp{};
                if (natpmp_map_udp_internal(overrides.natpmp_gateway_be, internal_port, internal_port, lease_s, mresp,
                                            2, op_ms / 2u, overrides.natpmp_server_port, &impl_->race_abort) &&
                    mresp.result_code == 0u && mresp.external_port != 0u) {
                    NatMappingStatus st{};
                    st.internal_port = internal_port;
                    st.mapped = true;
                    st.method = NatMappingMethod::kNatPmp;
                    st.external_port = mresp.external_port;
                    st.external_ip = ipv4_be_to_string(ext.external_ipv4_be);
                    st.external_ip_is_private = is_private_ipv4_addr(ext.external_ipv4_be);
                    const ClaimOutcome outcome = try_claim_winner(st, IgdServiceInfo{}, overrides.natpmp_gateway_be,
                                                                  0u, overrides.natpmp_server_port);
                    if (outcome == ClaimOutcome::kLostDifferentMapping) {
                        NatPmpMapResponse unused{};
                        natpmp_map_udp_internal(overrides.natpmp_gateway_be, internal_port, 0u, 0u, unused, 1, 80u,
                                                overrides.natpmp_server_port, &impl_->stop_requested);
                    } else if (outcome == ClaimOutcome::kStopped) {
                        NatPmpMapResponse unused{};
                        natpmp_map_udp_internal(overrides.natpmp_gateway_be, internal_port, 0u, 0u, unused, 1, 25u,
                                                overrides.natpmp_server_port, nullptr);
                    }
                }
            }
        }

        if (impl_->stop_requested.load(std::memory_order_acquire)) {
            impl_->race_abort.store(true, std::memory_order_release);
        }
        if (upnp_branch.joinable()) upnp_branch.join();
        if (pcp_branch.joinable()) pcp_branch.join();

        if (!winner_claimed.load(std::memory_order_acquire)) {
            NatMappingStatus st{};
            st.internal_port = internal_port;
            st.discovery_done = true;
            st.igd_found = upnp_igd_found.load(std::memory_order_acquire);
            st.router_has_no_ipv4 = st.igd_found && upnp_router_has_no_ipv4.load(std::memory_order_acquire);
            {
                std::lock_guard lock(impl_->mutex);
                impl_->status = st;
            }
            impl_->cv.notify_all();
        }
    });
}

bool NatPortMapper::wait_done(uint32_t timeout_ms, NatMappingStatus* out) const {
    std::unique_lock lock(impl_->mutex);
    if (!impl_->status.discovery_done && timeout_ms > 0u) {
        impl_->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return impl_->status.discovery_done; });
    }
    if (out) *out = impl_->status;
    return impl_->status.discovery_done;
}

NatMappingStatus NatPortMapper::status() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->status;
}

void NatPortMapper::unmap_and_stop() {
    if (!impl_) return;
    impl_->stop_requested.store(true, std::memory_order_release);
    impl_->race_abort.store(true, std::memory_order_release);
    if (impl_->worker.joinable()) impl_->worker.join();

    NatMappingStatus st{};
    IgdServiceInfo igd{};
    uint32_t gw_be = 0u;
    uint32_t client_be = 0u;
    uint16_t gw_port = kNatPmpPort;
    bool was_test_override = false;
    {
        std::lock_guard lock(impl_->mutex);
        st = impl_->status;
        igd = impl_->igd_svc;
        gw_be = impl_->gateway_be;
        client_be = impl_->client_ip_be;
        gw_port = impl_->gateway_port;
        was_test_override = impl_->used_test_overrides;
        impl_->status = NatMappingStatus{};
        impl_->igd_svc = IgdServiceInfo{};
        impl_->gateway_be = 0u;
        impl_->client_ip_be = 0u;
        impl_->gateway_port = kNatPmpPort;
        impl_->used_test_overrides = false;
    }

    if (!st.mapped || st.internal_port == 0u) return;
    if (st.method == NatMappingMethod::kUpnpIgd) {
        upnp_delete_udp_mapping_internal(igd, st.external_port != 0u ? st.external_port : st.internal_port, 350u,
                                         nullptr, was_test_override);
    } else if (st.method == NatMappingMethod::kNatPmp && gw_be != 0u) {
        NatPmpMapResponse unused{};
        natpmp_map_udp(gw_be, st.internal_port, 0u, 0u, unused, 1, 150u, gw_port);
    } else if (st.method == NatMappingMethod::kPcp && gw_be != 0u && client_be != 0u) {
        PcpMapResponse unused{};
        pcp_map_udp(gw_be, client_be, st.internal_port, 0u, 0u, unused, 1, 150u, gw_port);
    }
}

// ------------------------------------------------ SM46 Dual-Stack IPv6 Probe & Async Discovery

bool probe6_valid_token(std::string_view token) {
    if (token.size() < kProbe6TokenMin || token.size() > kProbe6TokenMax) return false;
    for (unsigned char c : token) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

std::string probe6_generate_token() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string out;
    out.reserve(32);
    for (int i = 0; i < 4; ++i) {
        const uint32_t v = rd();
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(kHex[(v >> shift) & 0xFu]);
        }
    }
    return out;
}

bool encode_probe6_request(std::string_view token, std::vector<uint8_t>& out) {
    out.clear();
    if (!probe6_valid_token(token)) return false;
    const size_t total = std::max<size_t>(kProbe6RequestMin, 6u + token.size());
    out.assign(total, 0u);
    wire::WireWriter w(out.data(), out.size());
    w.write_u8('S');
    w.write_u8('M');
    w.write_u8('4');
    w.write_u8('6');
    w.write_u8(kProbe6Version);
    w.write_u8(static_cast<uint8_t>(token.size()));
    w.write_bytes(reinterpret_cast<const uint8_t*>(token.data()), token.size());
    return true;
}

bool decode_probe6_request(const uint8_t* data, size_t len, std::string& out_token) {
    out_token.clear();
    if (!data || len < kProbe6RequestMin || len > 1500u) return false;
    wire::WireReader r(data, len);
    uint8_t hdr[6]{};
    if (!r.read_bytes(hdr, 6u)) return false;
    if (hdr[0] != 'S' || hdr[1] != 'M' || hdr[2] != '4' || hdr[3] != '6') return false;
    if (hdr[4] != kProbe6Version) return false;
    const size_t tlen = hdr[5];
    const uint8_t* tok_ptr = nullptr;
    if (!r.read_span(tlen, tok_ptr)) return false;
    const std::string_view tok(reinterpret_cast<const char*>(tok_ptr), tlen);
    if (!probe6_valid_token(tok)) return false;
    out_token.assign(tok.data(), tok.size());
    return true;
}

bool encode_probe6_reply(const Ipv6Endpoint& seen, std::array<uint8_t, kProbe6ReplyLen>& out) {
    if (!seen.valid) return false;
    wire::WireWriter w(out.data(), out.size());
    w.write_u8('S');
    w.write_u8('M');
    w.write_u8('4');
    w.write_u8('6');
    w.write_u8(kProbe6ReplyKind);
    w.write_bytes(seen.addr.data(), 16u);
    w.write_u16_be(seen.port);
    return true;
}

bool decode_probe6_reply(const uint8_t* data, size_t len, Ipv6Endpoint& out) {
    out = Ipv6Endpoint{};
    if (!data || len != kProbe6ReplyLen) return false;
    wire::WireReader r(data, len);
    uint8_t hdr[5]{};
    if (!r.read_bytes(hdr, 5u)) return false;
    if (hdr[0] != 'S' || hdr[1] != 'M' || hdr[2] != '4' || hdr[3] != '6') return false;
    if (hdr[4] != kProbe6ReplyKind) return false;
    if (!r.read_bytes(out.addr.data(), 16u) || !r.read_u16_be(out.port)) return false;
    out.valid = true;
    return true;
}

bool is_ipv6_loopback(const std::array<uint8_t, 16>& addr) {
    static constexpr std::array<uint8_t, 16> kLoopback = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    return addr == kLoopback;
}

bool is_reachable_ipv6(const std::array<uint8_t, 16>& addr, bool allow_loopback) {
    if (is_ipv6_loopback(addr)) return allow_loopback;
    const uint16_t s0 = static_cast<uint16_t>((uint16_t(addr[0]) << 8) | addr[1]);
    const uint16_t s1 = static_cast<uint16_t>((uint16_t(addr[2]) << 8) | addr[3]);
    // Global unicast 2000::/3 excluding 2001:db8::/32 (documentation), 2001::/32 (Teredo), 2002::/16 (6to4).
    return (s0 & 0xE000u) == 0x2000u && !(s0 == 0x2001u && (s1 == 0x0DB8u || s1 == 0u)) && s0 != 0x2002u;
}

bool is_cloudflare_proxy_ipv6(const std::array<uint8_t, 16>& addr) {
    const uint32_t top = (uint32_t(addr[0]) << 24) | (uint32_t(addr[1]) << 16) |
                         (uint32_t(addr[2]) << 8) | uint32_t(addr[3]);
    struct Range {
        uint32_t prefix;
        int bits;
    };
    static constexpr std::array<Range, 7> kRanges = {{
        {0x2400CB00u, 32},
        {0x26064700u, 32},
        {0x2803F800u, 32},
        {0x2405B500u, 32},
        {0x24058100u, 32},
        {0x2A0698C0u, 29},
        {0x2C0FF248u, 32},
    }};
    for (const Range& r : kRanges) {
        if ((top >> (32 - r.bits)) == (r.prefix >> (32 - r.bits))) return true;
    }
    return false;
}

std::string format_ipv6_addr(const std::array<uint8_t, 16>& addr) {
    char buf[INET6_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET6, addr.data(), buf, sizeof(buf))) return {};
    return std::string(buf);
}

std::string format_ipv6_endpoint(const Ipv6Endpoint& ep) {
    if (!ep.valid) return {};
    const std::string host = format_ipv6_addr(ep.addr);
    if (host.empty()) return {};
    return "[" + host + "]:" + std::to_string(ep.port);
}

bool parse_ipv6_endpoint(std::string_view text, Ipv6Endpoint& out) {
    out = Ipv6Endpoint{};
    text = trim_ascii(text);
    if (text.size() < 5u || text.size() > 64u || text.front() != '[' || has_ctrl_chars(text)) return false;
    const size_t close = text.find("]:");
    if (close == std::string_view::npos || close <= 1u) return false;
    const std::string host(text.substr(1u, close - 1u));
    const std::string_view port_sv = text.substr(close + 2u);
    if (host.find('%') != std::string::npos || host.find(' ') != std::string::npos) return false;
    uint64_t port = 0u;
    if (!parse_bounded_u64(port_sv, 1u, 65535u, port)) return false;

    in6_addr a6{};
    if (inet_pton(AF_INET6, host.c_str(), &a6) != 1) return false;
    std::memcpy(out.addr.data(), &a6, 16u);
    // Reject unspecified ::
    bool all_zero = true;
    for (uint8_t b : out.addr) {
        if (b != 0u) {
            all_zero = false;
            break;
        }
    }
    if (all_zero) return false;
    out.port = static_cast<uint16_t>(port);
    out.valid = true;
    return true;
}

bool detect_local_ipv6_toward(const Ipv6Endpoint& server, Ipv6Endpoint& out_local, std::string* why) {
    out_local = Ipv6Endpoint{};
    if (!server.valid || server.port == 0u) {
        if (why) *why = "invalid IPv6 server endpoint";
        return false;
    }
    ensure_wsa();
    const bool loopback_server = is_ipv6_loopback(server.addr);
    UdpSock s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) {
        if (why) *why = "no IPv6 socket support on this machine";
        return false;
    }
    sockaddr_in6 dst{};
    dst.sin6_family = AF_INET6;
    dst.sin6_port = htons(server.port);
    std::memcpy(&dst.sin6_addr, server.addr.data(), 16u);

    // UDP connect sends zero packets; OS selects outgoing interface & local IPv6 source address.
    sockaddr_in6 loc{};
    SockLen llen = sizeof(loc);
    const bool ok = (connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) &&
                    (getsockname(s, reinterpret_cast<sockaddr*>(&loc), &llen) == 0);
    close_sock(s);
    if (!ok) {
        if (why) *why = "no IPv6 route to server";
        return false;
    }

    std::array<uint8_t, 16> bytes{};
    std::memcpy(bytes.data(), &loc.sin6_addr, 16u);
    if (!is_reachable_ipv6(bytes, loopback_server)) {
        if (why) *why = "local IPv6 address is not globally reachable";
        return false;
    }
    out_local.addr = bytes;
    out_local.port = 0u;
    out_local.valid = true;
    return true;
}

struct AsyncIpv6Discovery::Impl {
    static constexpr uint64_t kRetryBackoffUs = 60'000'000ull;

    struct Shared {
        mutable std::mutex mutex;
        mutable std::condition_variable cv;
        std::string host;
        uint16_t port = 0u;
        bool running = false;
        bool done = false;
        uint64_t done_us = 0u;
        Ipv6Endpoint server{};
        bool cf_proxy = false;
    };

    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
};

AsyncIpv6Discovery::AsyncIpv6Discovery() : impl_(new Impl()) {}

AsyncIpv6Discovery::~AsyncIpv6Discovery() {
    delete impl_;
    impl_ = nullptr;
}

void AsyncIpv6Discovery::start(const std::string& host, uint16_t port) {
    if (!impl_ || host.empty() || port == 0u) return;
    auto sh = impl_->shared;
    {
        std::lock_guard lock(sh->mutex);
        const uint64_t now_us = steady_now_us();
        const bool same = (sh->host == host && sh->port == port);
        if (same && (sh->running ||
                     (sh->done && (sh->server.valid ||
                                   (now_us >= sh->done_us && (now_us - sh->done_us) < Impl::kRetryBackoffUs))))) {
            return;
        }
        sh->host = host;
        sh->port = port;
        sh->running = true;
        sh->done = false;
        sh->server = Ipv6Endpoint{};
        sh->cf_proxy = false;
    }

    // Detached worker holds shared_ptr<Shared> so destruction never blocks or causes UAF.
    std::thread([sh, host, port] {
        sockaddr_in6 sa{};
        std::string err;
        Ipv6Endpoint ep{};
        bool cf = false;
        if (udp::resolve_ipv6_bounded(host, port, sa, err, 2000u)) {
            std::memcpy(ep.addr.data(), &sa.sin6_addr, 16u);
            ep.port = port;
            ep.valid = true;
            cf = is_cloudflare_proxy_ipv6(ep.addr);
        }
        {
            std::lock_guard lock(sh->mutex);
            if (sh->host == host && sh->port == port) {
                sh->server = ep;
                sh->cf_proxy = cf;
                sh->running = false;
                sh->done = true;
                sh->done_us = steady_now_us();
            }
        }
        sh->cv.notify_all();
    }).detach();
}

bool AsyncIpv6Discovery::poll_result(Ipv6Endpoint& out_server, bool* out_cloudflare_proxy) const {
    out_server = Ipv6Endpoint{};
    if (out_cloudflare_proxy) *out_cloudflare_proxy = false;
    if (!impl_) return false;
    std::lock_guard lock(impl_->shared->mutex);
    if (!impl_->shared->done || !impl_->shared->server.valid) return false;
    out_server = impl_->shared->server;
    if (out_cloudflare_proxy) *out_cloudflare_proxy = impl_->shared->cf_proxy;
    return true;
}

bool AsyncIpv6Discovery::wait_result(uint32_t timeout_ms,
                                     Ipv6Endpoint& out_server,
                                     bool* out_cloudflare_proxy) const {
    out_server = Ipv6Endpoint{};
    if (out_cloudflare_proxy) *out_cloudflare_proxy = false;
    if (!impl_) return false;
    std::unique_lock lock(impl_->shared->mutex);
    if (!impl_->shared->done && timeout_ms > 0u) {
        impl_->shared->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                   [&] { return impl_->shared->done; });
    }
    if (!impl_->shared->done || !impl_->shared->server.valid) return false;
    out_server = impl_->shared->server;
    if (out_cloudflare_proxy) *out_cloudflare_proxy = impl_->shared->cf_proxy;
    return true;
}

bool AsyncIpv6Discovery::is_done() const {
    if (!impl_) return true;
    std::lock_guard lock(impl_->shared->mutex);
    return impl_->shared->done;
}

struct Ipv6ProbeClient::Impl {
    UdpSock sock = kBadSock;
    sockaddr_in6 server_addr{};
    uint16_t bound_port = 0u;
    std::string bound_host;
    std::string token;
    bool cf_proxy = false;
};

Ipv6ProbeClient::Ipv6ProbeClient() : impl_(new Impl()) {}

Ipv6ProbeClient::~Ipv6ProbeClient() {
    close();
    delete impl_;
    impl_ = nullptr;
}

bool Ipv6ProbeClient::open(const std::string& server_host,
                           uint16_t server_port,
                           const std::string& token,
                           std::string& err,
                           uint16_t local_port,
                           const std::optional<NetworkAdapterInfo>& chosen_adapter) {
    close();
    ensure_wsa();
    if (!probe6_valid_token(token)) {
        err = "invalid SM46 probe token";
        return false;
    }
    if (server_host.empty() || server_port == 0u) {
        err = "missing SM46 probe server endpoint";
        return false;
    }
    if (!udp::resolve_ipv6_bounded(server_host, server_port, impl_->server_addr, err, 500u)) {
        return false;
    }

    std::array<uint8_t, 16> srv_bytes{};
    std::memcpy(srv_bytes.data(), &impl_->server_addr.sin6_addr, 16u);
    impl_->cf_proxy = is_cloudflare_proxy_ipv6(srv_bytes);
    const bool loopback_srv = is_ipv6_loopback(srv_bytes);

    UdpSock s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kBadSock) {
        err = "failed to create IPv6 UDP socket";
        return false;
    }
    int one = 1;
    setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
    udp::tune_realtime_udp_socket(s, true, 512 * 1024, false);
    if (!loopback_srv && chosen_adapter) {
        (void)apply_chosen_adapter(static_cast<uintptr_t>(s), *chosen_adapter, true);
    }
    if (!set_nonblocking(s)) {
        close_sock(s);
        err = "failed to set IPv6 probe socket non-blocking";
        return false;
    }

    // Bind explicitly to localRoute.addr:local_port to prevent RFC 4941 temporary-address
    // mismatch between SM46 probe and gameplay direct IPv6 packets, falling back cleanly to
    // [::]:local_port (or [::1]:local_port on loopback) and finally ephemeral port 0.
    Ipv6Endpoint local_route{};
    if (!loopback_srv) {
        Ipv6Endpoint srv_ep{};
        srv_ep.addr = srv_bytes;
        srv_ep.port = server_port;
        srv_ep.valid = true;
        (void)detect_local_ipv6_toward(srv_ep, local_route);
    }

    bool bound_ok = false;
    std::string chosen_bind_host = loopback_srv ? "::1" : "::";
    if (!loopback_srv && local_route.valid) {
        sockaddr_in6 exact{};
        exact.sin6_family = AF_INET6;
        exact.sin6_port = htons(local_port);
        std::memcpy(&exact.sin6_addr, local_route.addr.data(), 16u);
        if (bind(s, reinterpret_cast<const sockaddr*>(&exact), sizeof(exact)) == 0) {
            bound_ok = true;
            chosen_bind_host = format_ipv6_addr(local_route.addr);
        } else if (local_port != 0u) {
            exact.sin6_port = 0u;
            if (bind(s, reinterpret_cast<const sockaddr*>(&exact), sizeof(exact)) == 0) {
                bound_ok = true;
                chosen_bind_host = format_ipv6_addr(local_route.addr);
            }
        }
    }
    if (!bound_ok) {
        sockaddr_in6 local{};
        local.sin6_family = AF_INET6;
        local.sin6_port = htons(local_port);
        local.sin6_addr = loopback_srv ? in6addr_loopback : in6addr_any;
        if (bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0) {
            bound_ok = true;
        } else if (local_port != 0u) {
            local.sin6_port = 0u;
            if (bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0) {
                bound_ok = true;
            }
        }
    }
    if (!bound_ok) {
        close_sock(s);
        err = "failed to bind IPv6 probe UDP socket";
        return false;
    }
    sockaddr_in6 bound{};
    SockLen blen = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &blen) == 0) {
        impl_->bound_port = ntohs(bound.sin6_port);
    }
    impl_->bound_host = std::move(chosen_bind_host);

    impl_->sock = s;
    impl_->token = token;
    for (int i = 0; i < 3; ++i) send_probe();
    return true;
}

void Ipv6ProbeClient::send_probe() {
    if (!impl_ || impl_->sock == kBadSock) return;
    std::vector<uint8_t> req;
    if (!encode_probe6_request(impl_->token, req)) return;
    sendto(impl_->sock, reinterpret_cast<const char*>(req.data()), static_cast<int>(req.size()), kSendNoSigPipeFlags,
           reinterpret_cast<const sockaddr*>(&impl_->server_addr), sizeof(impl_->server_addr));
}

bool Ipv6ProbeClient::poll_reply(Ipv6Endpoint& out_reflexive) {
    out_reflexive = Ipv6Endpoint{};
    if (!impl_ || impl_->sock == kBadSock) return false;
    std::array<uint8_t, 64> buf{};
    for (int i = 0; i < 16; ++i) {
        sockaddr_in6 from{};
        SockLen flen = sizeof(from);
        const int n = static_cast<int>(recvfrom(impl_->sock, reinterpret_cast<char*>(buf.data()),
                                                static_cast<int>(buf.size()), 0,
                                                reinterpret_cast<sockaddr*>(&from), &flen));
        if (n < 0) {
            if (udp::is_connreset_err()) continue;
            return false;
        }
        if (n == 0) continue;
        if (from.sin6_family != AF_INET6 || from.sin6_port != impl_->server_addr.sin6_port ||
            std::memcmp(&from.sin6_addr, &impl_->server_addr.sin6_addr, 16u) != 0) {
            continue;
        }
        if (decode_probe6_reply(buf.data(), static_cast<size_t>(n), out_reflexive)) {
            return true;
        }
    }
    return false;
}

bool Ipv6ProbeClient::wait_reply(uint32_t timeout_ms, Ipv6Endpoint& out_reflexive) {
    const uint64_t deadline_us = steady_now_us() + uint64_t(timeout_ms) * 1000ull;
    uint64_t last_tx_us = steady_now_us();
    while (true) {
        if (poll_reply(out_reflexive)) return true;
        const uint64_t now = steady_now_us();
        if (now >= deadline_us) return false;
        if (now >= last_tx_us && (now - last_tx_us) >= 120'000ull) {
            send_probe();
            last_tx_us = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

void Ipv6ProbeClient::close() {
    if (!impl_) return;
    close_sock(impl_->sock);
    impl_->sock = kBadSock;
    impl_->bound_port = 0u;
    impl_->bound_host.clear();
    impl_->token.clear();
    impl_->cf_proxy = false;
}

bool Ipv6ProbeClient::is_open() const { return impl_ && impl_->sock != kBadSock; }
uint16_t Ipv6ProbeClient::bound_port() const { return impl_ ? impl_->bound_port : 0u; }
std::string Ipv6ProbeClient::bound_bind_host() const { return impl_ ? impl_->bound_host : std::string{}; }
const std::string& Ipv6ProbeClient::token() const { return impl_->token; }
bool Ipv6ProbeClient::server_is_cloudflare_proxy() const { return impl_ && impl_->cf_proxy; }

// ------------------------------------------------ Hole-Punch Planner & Happy-Eyeballs IPv4/IPv6 Failover

std::vector<uint16_t> predict_symmetric_nat_ports(uint16_t base_port,
                                                  int32_t observed_stride,
                                                  size_t max_candidates) {
    std::vector<uint16_t> out;
    if (base_port == 0u || max_candidates == 0u) return out;
    const size_t capped = std::min<size_t>(max_candidates, 32u);
    out.reserve(capped);

    auto push_offset = [&](int32_t delta) {
        if (out.size() >= capped || delta == 0) return;
        const int32_t p = static_cast<int32_t>(base_port) + delta;
        if (p < 1024 || p > 65535) return;
        const uint16_t port = static_cast<uint16_t>(p);
        if (port == base_port) return;
        if (std::find(out.begin(), out.end(), port) == out.end()) {
            out.push_back(port);
        }
    };

    if (observed_stride != 0) {
        const int32_t stride = std::clamp<int32_t>(observed_stride, -64, 64);
        push_offset(stride);
        push_offset(stride * 2);
        push_offset(stride * 3);
        push_offset(stride + 1);
        push_offset(stride - 1);
        push_offset(-stride);
    }

    // Covers +-1, +-2, +-4, +-8 in the first 8 slots (keeping +1, +2, -1 first for tight sequential NATs),
    // followed by odd/mid-range offsets for larger probe budgets.
    static constexpr std::array<int32_t, 14> kDefaultOffsets = {
        1, 2, -1, -2, 4, -4, 8, -8, 3, -3, 5, -5, 6, -6
    };
    for (int32_t d : kDefaultOffsets) {
        push_offset(d);
    }
    return out;
}

std::vector<uint16_t> predict_birthday_nat_ports(uint32_t peer_ipv4_be,
                                                 uint16_t base_port,
                                                 uint16_t attempt,
                                                 size_t max_candidates) {
    std::vector<uint16_t> out;
    if (base_port == 0u || max_candidates == 0u) return out;
    const size_t capped = std::min<size_t>(max_candidates, 16u);
    out.reserve(capped);

    // Deterministic SplitMix64 seeded per (peer IP, base port, attempt) covering [1024..65535].
    uint64_t s = (static_cast<uint64_t>(peer_ipv4_be) << 32) ^
                 (static_cast<uint64_t>(base_port) << 16) ^
                 static_cast<uint64_t>(attempt) ^ 0x9E3779B97F4A7C15ull;
    auto next_u64 = [&]() -> uint64_t {
        s += 0x9E3779B97F4A7C15ull;
        uint64_t z = s;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };

    for (size_t guard = 0u; out.size() < capped && guard < capped * 4u; ++guard) {
        const uint16_t port = static_cast<uint16_t>(1024u + (next_u64() % (65536u - 1024u)));
        if (port == base_port) continue;
        if (std::find(out.begin(), out.end(), port) == out.end()) {
            out.push_back(port);
        }
    }
    return out;
}

NatPunchPlan build_nat_punch_plan(uint32_t peer_ipv4_be,
                                  uint16_t peer_base_port,
                                  uint16_t attempt,
                                  bool low_ports_due,
                                  bool enable_ttl2,
                                  bool enable_low_ports,
                                  bool enable_stride_prediction,
                                  bool relay_only,
                                  int32_t observed_stride,
                                  bool allow_birthday_spray) {
    NatPunchPlan plan{};
    if (relay_only || peer_base_port == 0u || !is_valid_unicast_ipv4_addr(peer_ipv4_be) ||
        is_loopback_ipv4_addr(peer_ipv4_be) || is_rfc1918_lan_ipv4_addr(peer_ipv4_be)) {
        return plan;
    }

    plan.send_ttl2_opener = enable_ttl2 && (attempt == 0u);
    if (enable_low_ports && low_ports_due) {
        plan.send_low_ports = true;
        plan.low_ports.reserve(kPunchLowPortCount);
        for (uint16_t i = 0u; i < kPunchLowPortCount; ++i) {
            plan.low_ports.push_back(static_cast<uint16_t>(kPunchLowPortFirst + i));
        }
    }
    if (enable_stride_prediction && attempt >= 2u) {
        // Begin stride probing after initial direct punches (attempts 0..1) so cone NATs
        // connect cleanly on the primary port without extra packets.
        const size_t budget = (attempt < 6u) ? 4u : 8u;
        plan.predicted_ports = predict_symmetric_nat_ports(peer_base_port, observed_stride, budget);
        if (allow_birthday_spray && attempt >= 8u) {
            plan.birthday_ports = predict_birthday_nat_ports(peer_ipv4_be, peer_base_port, attempt, 4u);
        }
    }
    return plan;
}

bool DualStackPathState::update(uint64_t now_us, bool has_v6) {
    if (!has_v6) {
        const bool changed = via6;
        via6 = false;
        return changed;
    }

    const bool in4 = last_rx4_us != 0u && now_us >= last_rx4_us && (now_us - last_rx4_us) < kPathQuietUs;
    const bool in6 = last_rx6_us != 0u && now_us >= last_rx6_us && (now_us - last_rx6_us) < kPathQuietUs;
    const bool noted = last_note_rx_us != 0u && now_us >= last_note_rx_us && (now_us - last_note_rx_us) < kPathQuietUs;
    const bool good4 = in4 && noted && peer_hears4;
    const bool good6 = in6 && noted && peer_hears6;

    if (!good4) {
        good4_since_us = 0u;
    } else if (good4_since_us == 0u) {
        good4_since_us = now_us;
    }

    if (!via6 && !good4 && good6) {
        via6 = true;
        ++path_switches;
        return true;
    }
    if (via6 && good4 && good4_since_us != 0u && now_us >= good4_since_us &&
        (now_us - good4_since_us) >= switchback_hold_us()) {
        via6 = false;
        ++path_switches;
        return true;
    }
    return false;
}

DualStackWinner HappyEyeballsRace::select(uint64_t now_us, bool has_v4_cand, bool prefer_v6_failover) const {
    if (v4_ready && v6_ready) {
        return prefer_v6_failover ? DualStackWinner::kIpv6 : DualStackWinner::kIpv4;
    }
    if (v4_ready) {
        return DualStackWinner::kIpv4;
    }
    if (v6_ready) {
        const bool headstart_elapsed =
            (headstart_us == 0u) || (now_us >= start_us && (now_us - start_us) >= headstart_us);
        if (!has_v4_cand || headstart_elapsed) {
            return DualStackWinner::kIpv6;
        }
    }
    return DualStackWinner::kNone;
}

} // namespace wiiunet
