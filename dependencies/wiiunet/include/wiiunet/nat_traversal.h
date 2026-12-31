#pragma once

// Multi-layer P2P NAT traversal and dual-stack IPv6 reflexive probing for
// Sm4shNet rollback netplay:
// - Pure lightweight C++ UPnP IGD (SSDP M-SEARCH + device XML + SOAP
//   AddPortMapping / DeletePortMapping / GetExternalIPAddress) with short
//   bounded timeouts, SSRF guards, and fast abort on a background thread.
// - RFC 6886 NAT-PMP and RFC 6887 PCP UDP port-mapping codecs and true 3-way
//   parallel race (UPnP IGD + PCP + NAT-PMP) with duplicate-mapping cleanup.
// - RFC 5389 STUN Binding request/response codec (IPv4/IPv6 MAPPED-ADDRESS
//   and XOR-MAPPED-ADDRESS) with strict WireReader bounds verification.
// - Strict loopback / IP-privacy / test disable guard so loopback sockets and
//   unit tests emit zero LAN multicast or firewall prompts.
// - Client-side SM46 dual-stack IPv6 reflexive probe (matching
//   server/crates/common/src/probe6.rs 48B+ request -> 23B reply verbatim),
//   non-blocking background AAAA discovery, and local IPv6 route check.
// - Multi-layer UDP hole-punch planner (IP_TTL=2 router pinhole opener,
//   PunchLowPorts 1024..1031, symmetric-NAT +-1/+-2/+-4/+-8 stride + birthday
//   probing, and RFC1918 LAN-over-hairpin route priority pinning).
// - RFC 8305 Happy-Eyeballs dual-stack IPv4 <-> IPv6 race and mid-match
//   failover state machine.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wiiunet {

// ------------------------------------------------ Loopback, Privacy & Route Priority Guards

bool is_loopback_ipv4_addr(uint32_t ipv4_be);
bool is_rfc1918_lan_ipv4_addr(uint32_t ipv4_be);
bool is_cgnat_ipv4_addr(uint32_t ipv4_be);
bool is_private_ipv4_addr(uint32_t ipv4_be);
bool is_allowed_igd_ipv4_addr(uint32_t ipv4_be);
bool is_valid_unicast_ipv4_addr(uint32_t ipv4_be);
bool is_loopback_host(std::string_view host);
bool nat_traversal_env_disabled();

// Ranks IPv4 direct routes for pinning:
//   3 = loopback (127.0.0.0/8)
//   2 = RFC1918 / link-local LAN (10/8, 172.16/12, 192.168/16, 169.254/16)
//   1 = RFC6598 overlay / CGNAT (100.64/10)
//   0 = public WAN / hairpin
uint8_t ipv4_route_priority(uint32_t ipv4_be);

// Returns true when `candidate_ipv4_be` may replace `current_ipv4_be` as the active
// direct IPv4 peer endpoint. Pins proven RFC1918 LAN / loopback routes over public-IP
// hairpin WAN packets (and over overlay VPNs) while the higher-priority route is fresh.
bool should_prefer_ipv4_direct_addr(uint32_t current_ipv4_be,
                                    uint32_t candidate_ipv4_be,
                                    uint64_t last_rx_us,
                                    uint64_t now_us,
                                    uint64_t pin_window_us = 1'000'000ull);

// Detects double-NAT / CGNAT / upstream VPN: returns true if the router's reported
// external IPv4 is private/CGNAT or differs from the server-observed reflexive IPv4.
bool detect_double_nat(uint32_t router_external_ipv4_be, uint32_t reflexive_external_ipv4_be);

// Strictly disables UPnP/NAT-PMP/PCP/WAN probing for loopback targets,
// kRelayOnly IP-privacy mode, or when SM4SHNET_DISABLE_NAT_TRAVERSAL=1.
bool should_enable_nat_traversal(uint32_t target_ipv4_be, bool relay_only, bool explicit_enable = true);
bool should_enable_nat_traversal_for_targets(const std::vector<uint32_t>& targets_ipv4_be,
                                             bool relay_only,
                                             bool explicit_enable = true);

// ------------------------------------------------ Chosen Network Adapter (BrawlOnline #1096)

struct NetworkAdapterInfo {
    std::string address; // IPv4 address used to locate this adapter ("a.b.c.d")
    std::string name;    // OS interface / friendly name (and Linux SO_BINDTODEVICE target)
    uint32_t if_index = 0u;
    uint32_t if_index6 = 0u;

    bool operator==(const NetworkAdapterInfo& other) const = default;
};

// Extracts a validated IPv4 literal ("a.b.c.d") from "a.b.c.d/prefix" or "a.b.c.d".
std::string extract_ipv4_from_cidr(std::string_view cidr_or_ip);

// Locates an active (IFF_UP / IfOperStatusUp) OS network adapter owning `address` ("a.b.c.d").
std::optional<NetworkAdapterInfo> find_network_adapter_by_ipv4(std::string_view address);

// Routes outbound datagrams on `native_sock` through `adapter`:
// Windows: IP_UNICAST_IF (network byte order) / IPV6_UNICAST_IF (host byte order).
// Linux:   SO_BINDTODEVICE (with IP_UNICAST_IF / IPV6_UNICAST_IF fallback).
// macOS:   IP_BOUND_IF / IPV6_BOUND_IF.
bool apply_chosen_adapter(uintptr_t native_sock, const NetworkAdapterInfo& adapter, bool ipv6 = false);

// ------------------------------------------------ Aligned 1024-Port CGNAT Block Opener (BrawlOnline #1095)

constexpr uint32_t kPortBlockSize = 1024u;
constexpr uint32_t kPortBlockPart = 128u;
constexpr int kPortBlockTtl = 3;
constexpr uint32_t kPortBlockAfterMs = 700u;

inline constexpr uint32_t port_block_start(uint16_t seen_port) noexcept {
    return static_cast<uint32_t>(seen_port) & ~(kPortBlockSize - 1u);
}

// Opens our own local NAT toward every port in a peer's aligned 1024-port carrier NAT block
// using 1-byte zero datagrams with IP_TTL=3 (past home router + modem, never reaching peer).
// Paced 128 ports per call so home router queues hold the burst; always restores original IP_TTL.
struct PortBlockOpener {
    uint32_t peer_ipv4_be = 0u;
    uint16_t seen_port = 0u;
    uint32_t sent = 0u;
    bool allow_loopback_for_test = false;

    void reset(uint32_t ipv4_be, uint16_t port, bool allow_loopback_test = false) noexcept {
        peer_ipv4_be = ipv4_be;
        seen_port = port;
        sent = 0u;
        allow_loopback_for_test = allow_loopback_test;
    }

    void clear() noexcept { *this = PortBlockOpener{}; }

    bool active() const noexcept { return peer_ipv4_be != 0u && seen_port != 0u; }
    bool done() const noexcept { return !active() || sent >= kPortBlockSize; }

    // Sends up to kPortBlockPart (128) 1-byte IP_TTL=3 probes from `native_sock`.
    // Returns number of probes transmitted and sets `out_done` when all 1024 ports have been covered.
    // Never invokes QoS destination tracking.
    uint32_t send_part(uintptr_t native_sock,
                       bool& out_done,
                       const std::function<void(uint32_t dst_ipv4_be, uint16_t dst_port)>& tx_observer = {});
};

// ------------------------------------------------ UPnP IGD (SSDP + SOAP)

struct ParsedHttpUrl {
    std::string host;
    uint16_t port = 80;
    std::string path = "/";
    bool is_ipv6 = false;
};

struct SsdpResponse {
    std::string location;
    std::string st;
    std::string usn;
};

struct IgdServiceInfo {
    std::string service_type;
    std::string control_url;
    std::string external_ip;
};

struct SoapHttpRequest {
    std::string soap_action;
    std::string xml_body;
    std::string http_request;
};

struct SoapResponse {
    int http_status = 0;
    bool ok = false;
    int error_code = 0;
    std::string error_desc;
    std::string external_ip;
};

bool parse_http_url(std::string_view url, ParsedHttpUrl& out);
std::string build_ssdp_msearch(std::string_view search_target, int mx_seconds = 1);
bool parse_ssdp_response(std::string_view raw, SsdpResponse& out);
bool parse_igd_description_xml(std::string_view xml, std::string_view base_url, IgdServiceInfo& out);

SoapHttpRequest build_soap_add_port_mapping(const ParsedHttpUrl& ctrl,
                                            std::string_view service_type,
                                            uint16_t external_port,
                                            uint16_t internal_port,
                                            std::string_view internal_client,
                                            std::string_view description,
                                            uint32_t lease_duration_s);
SoapHttpRequest build_soap_delete_port_mapping(const ParsedHttpUrl& ctrl,
                                               std::string_view service_type,
                                               uint16_t external_port);
SoapHttpRequest build_soap_get_external_ip(const ParsedHttpUrl& ctrl, std::string_view service_type);
bool parse_soap_response(std::string_view http_raw, SoapResponse& out);

inline constexpr uint32_t kDefaultUpnpSsdpDiscoveryTimeoutMs = 2000u;

inline constexpr std::array<const char*, 6> kUpnpSsdpSearchTargets = {
    "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
    "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
    "urn:schemas-upnp-org:service:WANIPConnection:1",
    "urn:schemas-upnp-org:service:WANIPConnection:2",
    "urn:schemas-upnp-org:service:WANPPPConnection:1",
    "upnp:rootdevice",
};

// Sets IP_MULTICAST_IF on an IPv4 UDP socket to steer SSDP multicast out the
// active LAN adapter toward the gateway (prevents WSL2/Hyper-V/Docker/VPN misrouting).
// Takes native socket handle cast to uintptr_t so nat_traversal.h stays Winsock-header-free.
bool set_ipv4_multicast_interface(uintptr_t native_sock, uint32_t local_ipv4_be);
// Enumerates active local RFC1918 LAN IPv4 addresses (network byte order).
std::vector<uint32_t> enumerate_rfc1918_ipv4_interfaces();
// Builds ordered unique outbound SSDP interface list: gateway-facing local IPv4 first,
// followed by remaining active RFC1918 LAN interfaces for multi-NIC fallback.
std::vector<uint32_t> build_upnp_ssdp_interface_plan(uint32_t local_toward_gw_be,
                                                     const std::vector<uint32_t>& active_rfc1918_be);

// Live bounded-timeout UPnP IGD operations (never call on loopback/test targets).
bool upnp_discover_igd(IgdServiceInfo& out_service,
                       std::string& out_lan_ip,
                       uint32_t timeout_ms = kDefaultUpnpSsdpDiscoveryTimeoutMs);
// Loopback-safe SSDP + HTTP XML discovery helper for live-socket tests (sends the exact
// production SSDP M-SEARCH targets to a local loopback test responder).
bool upnp_discover_igd_for_test(uint32_t ssdp_dst_ipv4_be,
                                uint16_t ssdp_dst_port,
                                IgdServiceInfo& out_service,
                                std::string& out_lan_ip,
                                uint32_t timeout_ms = 0u,
                                const std::atomic<bool>* abort_flag = nullptr);
bool upnp_add_udp_mapping(const IgdServiceInfo& svc,
                          std::string_view lan_ip,
                          uint16_t port,
                          uint32_t lease_s,
                          std::string_view desc,
                          uint32_t timeout_ms = 750);
bool upnp_delete_udp_mapping(const IgdServiceInfo& svc, uint16_t port, uint32_t timeout_ms = 500);
bool upnp_get_external_ip(const IgdServiceInfo& svc, std::string& out_ip, uint32_t timeout_ms = 600);

// ------------------------------------------------ RFC 5389 STUN Binding Codec

constexpr uint32_t kStunMagicCookie = 0x2112A442u;
constexpr size_t kStunHeaderBytes = 20u;
constexpr uint16_t kStunMethodBindingRequest = 0x0001u;
constexpr uint16_t kStunMethodBindingResponse = 0x0101u;
constexpr uint16_t kStunAttrMappedAddress = 0x0001u;
constexpr uint16_t kStunAttrXorMappedAddress = 0x0020u;

struct StunBindingResponse {
    bool ok = false;
    bool is_ipv6 = false;
    bool from_xor_mapped = false;
    uint32_t mapped_ipv4_be = 0;
    std::array<uint8_t, 16> mapped_ipv6{};
    uint16_t mapped_port = 0;
    std::array<uint8_t, 12> tx_id{};
};

std::array<uint8_t, kStunHeaderBytes> encode_stun_binding_request(const std::array<uint8_t, 12>& tx_id);
std::vector<uint8_t> encode_stun_binding_response_v4(const std::array<uint8_t, 12>& tx_id,
                                                     uint32_t mapped_ipv4_be,
                                                     uint16_t mapped_port,
                                                     bool xor_mapped = true);
std::vector<uint8_t> encode_stun_binding_response_v6(const std::array<uint8_t, 12>& tx_id,
                                                     const std::array<uint8_t, 16>& mapped_ipv6,
                                                     uint16_t mapped_port);
bool decode_stun_binding_response(const uint8_t* data,
                                  size_t len,
                                  const std::array<uint8_t, 12>& expected_tx_id,
                                  StunBindingResponse& out);

// ------------------------------------------------ RFC 6886 NAT-PMP & RFC 6887 PCP

constexpr uint16_t kNatPmpPort = 5351u;
constexpr uint8_t kNatPmpVersion = 0u;
constexpr uint8_t kPcpVersion = 2u;
constexpr uint8_t kPcpOpcodeMap = 1u;
constexpr uint8_t kPcpProtoUdp = 17u;
constexpr size_t kPcpMapPacketBytes = 60u;

struct NatPmpExternalAddrResponse {
    uint16_t result_code = 0;
    uint32_t epoch_s = 0;
    uint32_t external_ipv4_be = 0;
};

struct NatPmpMapResponse {
    uint16_t result_code = 0;
    uint32_t epoch_s = 0;
    uint16_t internal_port = 0;
    uint16_t external_port = 0;
    uint32_t lifetime_s = 0;
};

struct PcpMapResponse {
    uint8_t result_code = 0;
    uint32_t lifetime_s = 0;
    uint32_t epoch_s = 0;
    std::array<uint8_t, 12> nonce{};
    uint8_t protocol = 0;
    uint16_t internal_port = 0;
    uint16_t external_port = 0;
    std::array<uint8_t, 16> external_ip{};
    bool is_ipv4_mapped = false;
    uint32_t external_ipv4_be = 0;
};

std::array<uint8_t, 2> encode_natpmp_external_address_request();
bool decode_natpmp_external_address_response(const uint8_t* data, size_t len, NatPmpExternalAddrResponse& out);
std::array<uint8_t, 12> encode_natpmp_map_udp_request(uint16_t internal_port,
                                                      uint16_t external_port,
                                                      uint32_t lifetime_s);
bool decode_natpmp_map_udp_response(const uint8_t* data, size_t len, NatPmpMapResponse& out);
const char* natpmp_result_text(uint16_t result_code);

std::array<uint8_t, kPcpMapPacketBytes> encode_pcp_map_udp_request(uint32_t client_ipv4_be,
                                                                   const std::array<uint8_t, 12>& nonce,
                                                                   uint16_t internal_port,
                                                                   uint16_t external_port,
                                                                   uint32_t lifetime_s);
bool decode_pcp_map_udp_response(const uint8_t* data,
                                 size_t len,
                                 const std::array<uint8_t, 12>& expected_nonce,
                                 PcpMapResponse& out);

bool detect_default_gateway_ipv4(uint32_t& out_gateway_ipv4_be, uint32_t if_index = 0u);

bool natpmp_get_external_address(uint32_t gateway_ipv4_be,
                                 NatPmpExternalAddrResponse& out,
                                 int tries = 3,
                                 uint32_t first_wait_ms = 200,
                                 uint16_t server_port = kNatPmpPort);
bool natpmp_map_udp(uint32_t gateway_ipv4_be,
                    uint16_t internal_port,
                    uint16_t external_port,
                    uint32_t lifetime_s,
                    NatPmpMapResponse& out,
                    int tries = 3,
                    uint32_t first_wait_ms = 200,
                    uint16_t server_port = kNatPmpPort);
bool pcp_map_udp(uint32_t gateway_ipv4_be,
                 uint32_t client_ipv4_be,
                 uint16_t internal_port,
                 uint16_t external_port,
                 uint32_t lifetime_s,
                 PcpMapResponse& out,
                 int tries = 2,
                 uint32_t first_wait_ms = 200,
                 uint16_t server_port = kNatPmpPort);

// ------------------------------------------------ Async Background Port Mapper

enum class NatMappingMethod : uint8_t {
    kNone = 0,
    kUpnpIgd = 1,
    kPcp = 2,
    kNatPmp = 3,
};

struct NatMappingStatus {
    bool discovery_done = false;
    bool mapped = false;
    NatMappingMethod method = NatMappingMethod::kNone;
    uint16_t internal_port = 0;
    uint16_t external_port = 0;
    std::string external_ip;
    bool external_ip_is_private = false;
    bool igd_found = false;
    bool router_has_no_ipv4 = false;
};

// Optional loopback-safe endpoint overrides for deterministic unit testing of the
// 3-way parallel UPnP IGD + RFC 6887 PCP + RFC 6886 NAT-PMP race without LAN multicast.
struct NatMapperTestOverrides {
    bool enable_upnp = false;
    IgdServiceInfo upnp_service{};
    std::string upnp_lan_ip;
    // Optional loopback SSDP responder endpoint for full live SSDP -> XML -> SOAP tests.
    uint32_t upnp_ssdp_ipv4_be = 0;
    uint16_t upnp_ssdp_port = 0;

    bool enable_pcp = false;
    uint32_t pcp_gateway_be = 0;
    uint32_t pcp_client_be = 0;
    uint16_t pcp_server_port = 0;

    bool enable_natpmp = false;
    uint32_t natpmp_gateway_be = 0;
    uint16_t natpmp_server_port = 0;

    uint32_t op_timeout_ms = 300;
};

class NatPortMapper {
public:
    NatPortMapper();
    ~NatPortMapper();

    NatPortMapper(const NatPortMapper&) = delete;
    NatPortMapper& operator=(const NatPortMapper&) = delete;

    // Process-wide shared NatPortMapper used to pre-warm SSDP / gateway discovery
    // once at process startup so subsequent MatchmakingClient / RelayClient mappers
    // reuse the cached IGD & gateway without paying cold SSDP latency.
    static NatPortMapper& shared_boot_mapper();

    // Optional non-blocking boot pre-discovery of UPnP IGD and default gateway so
    // subsequent map_udp_port_async calls skip SSDP discovery latency. Strictly no-op
    // when NAT traversal is disabled via environment.
    void start_boot_discovery_async();
    bool boot_discovery_done() const;
    // Returns true once boot discovery finished AND confirmed neither UPnP IGD nor
    // gateway UDP 5351 (PCP/NAT-PMP) is present (enables 0ms immediate pre-MM return).
    bool boot_confirmed_no_mapper() const;

    // Scopes UPnP SSDP (IP_MULTICAST_IF), default-gateway lookup, PCP, and NAT-PMP to
    // the chosen adapter (BrawlOnline #1096). Clears cached discovery if adapter changes.
    void set_chosen_adapter(const std::optional<NetworkAdapterInfo>& adapter);
    std::optional<NetworkAdapterInfo> chosen_adapter() const;

    // Loopback-safe test helpers for shared boot discovery cache isolation.
    static void reset_shared_boot_cache_for_test();
    static void set_shared_boot_cache_no_mapper_for_test(bool no_mapper);

    // Launches non-blocking 3-way parallel UPnP IGD + PCP + NAT-PMP discovery and maps
    // `internal_port` (UDP). Strictly no-op if `target_ipv4_be` is loopback,
    // `relay_only` is true, or NAT traversal is disabled via environment.
    void map_udp_port_async(uint16_t internal_port,
                            uint32_t target_ipv4_be,
                            bool relay_only,
                            uint32_t lease_s = 7200u);

    // Runs the exact same 3-way parallel UPnP IGD + PCP + NAT-PMP race against explicit
    // local/loopback mock servers (emits zero LAN multicast or WAN traffic).
    void map_udp_port_with_overrides_async(uint16_t internal_port,
                                           const NatMapperTestOverrides& overrides,
                                           uint32_t lease_s = 7200u);

    // Waits up to `timeout_ms` for background mapping to complete (non-blocking if timeout_ms == 0).
    bool wait_done(uint32_t timeout_ms, NatMappingStatus* out = nullptr) const;
    NatMappingStatus status() const;

    // Cleanly aborts in-flight discovery, removes any active mapping, and joins background workers.
    void unmap_and_stop();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

// ------------------------------------------------ SM46 Dual-Stack IPv6 Probe & Async Discovery

constexpr size_t kProbe6RequestMin = 48u;
constexpr size_t kProbe6ReplyLen = 23u;
constexpr uint8_t kProbe6Version = 1u;
constexpr uint8_t kProbe6ReplyKind = 0x81u;
constexpr size_t kProbe6TokenMin = 8u;
constexpr size_t kProbe6TokenMax = 64u;

struct Ipv6Endpoint {
    std::array<uint8_t, 16> addr{};
    uint16_t port = 0;
    bool valid = false;

    bool operator==(const Ipv6Endpoint& other) const {
        return valid == other.valid && port == other.port && addr == other.addr;
    }
};

bool probe6_valid_token(std::string_view token);
std::string probe6_generate_token();

// Matches server/crates/common/src/probe6.rs verbatim:
//   Request: "SM46" || u8(1) || u8(token.len()) || token || zero-pad to >= 48B
//   Reply:   "SM46" || u8(0x81) || [u8; 16](ipv6) || be16(port) == 23B
bool encode_probe6_request(std::string_view token, std::vector<uint8_t>& out);
bool decode_probe6_request(const uint8_t* data, size_t len, std::string& out_token);
bool encode_probe6_reply(const Ipv6Endpoint& seen, std::array<uint8_t, kProbe6ReplyLen>& out);
bool decode_probe6_reply(const uint8_t* data, size_t len, Ipv6Endpoint& out);

bool is_ipv6_loopback(const std::array<uint8_t, 16>& addr);
bool is_reachable_ipv6(const std::array<uint8_t, 16>& addr, bool allow_loopback = false);
bool is_cloudflare_proxy_ipv6(const std::array<uint8_t, 16>& addr);
std::string format_ipv6_addr(const std::array<uint8_t, 16>& addr);
std::string format_ipv6_endpoint(const Ipv6Endpoint& ep);
bool parse_ipv6_endpoint(std::string_view text, Ipv6Endpoint& out);

// Non-sending UDP connect() route probe matching BrawlOnline Ipv6::LocalAddressToward:
// determines the local IPv6 source address toward `server` and validates reachability.
bool detect_local_ipv6_toward(const Ipv6Endpoint& server, Ipv6Endpoint& out_local, std::string* why = nullptr);

// Non-blocking background IPv6 AAAA resolver with 60-second failure retry backoff
// and Cloudflare proxy detection (never blocks the main/game thread on broken DNS).
class AsyncIpv6Discovery {
public:
    AsyncIpv6Discovery();
    ~AsyncIpv6Discovery();

    AsyncIpv6Discovery(const AsyncIpv6Discovery&) = delete;
    AsyncIpv6Discovery& operator=(const AsyncIpv6Discovery&) = delete;

    void start(const std::string& host, uint16_t port);
    bool poll_result(Ipv6Endpoint& out_server, bool* out_cloudflare_proxy = nullptr) const;
    bool wait_result(uint32_t timeout_ms, Ipv6Endpoint& out_server, bool* out_cloudflare_proxy = nullptr) const;
    bool is_done() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

class Ipv6ProbeClient {
public:
    Ipv6ProbeClient();
    ~Ipv6ProbeClient();

    Ipv6ProbeClient(const Ipv6ProbeClient&) = delete;
    Ipv6ProbeClient& operator=(const Ipv6ProbeClient&) = delete;

    // Opens a non-blocking IPV6_V6ONLY UDP socket (auto-binding ::1 for loopback
    // probe servers so Windows Firewall never prompts) and transmits 3 initial
    // SM46 probe requests. Uses bounded DNS resolution so open() never hangs.
    bool open(const std::string& server_host,
              uint16_t server_port,
              const std::string& token,
              std::string& err,
              uint16_t local_port = 0,
              const std::optional<NetworkAdapterInfo>& chosen_adapter = std::nullopt);

    void send_probe();
    bool poll_reply(Ipv6Endpoint& out_reflexive);
    bool wait_reply(uint32_t timeout_ms, Ipv6Endpoint& out_reflexive);
    void close();

    bool is_open() const;
    uint16_t bound_port() const;
    // Exact local IPv6 address bound by open() (e.g. localRoute.addr, "::1", or "::")
    // so RelayClient binds the exact same source IPv6 address (prevents RFC 4941 mismatch).
    std::string bound_bind_host() const;
    const std::string& token() const;
    bool server_is_cloudflare_proxy() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

// ------------------------------------------------ Hole-Punch Planner & Happy-Eyeballs IPv4/IPv6 Failover

constexpr uint16_t kPunchLowPortFirst = 1024u;
constexpr uint16_t kPunchLowPortCount = 8u; // 1024..1031
constexpr int kRouterOpenerTtl = 2;

struct NatPunchPlan {
    bool send_ttl2_opener = false;
    bool send_low_ports = false;
    std::vector<uint16_t> low_ports;
    std::vector<uint16_t> predicted_ports;
    std::vector<uint16_t> birthday_ports;
};

// Generates bounded symmetric-NAT candidate ports around `base_port`.
// When `observed_stride` is non-zero (e.g. delta between MM and relay reflexive
// ports), prioritizes multiples of that stride before +-1, +-2, +-4, +-8 neighbors.
std::vector<uint16_t> predict_symmetric_nat_ports(uint16_t base_port,
                                                  int32_t observed_stride = 0,
                                                  size_t max_candidates = 8u);

// Generates deterministic bounded birthday-paradox probe ports in [1024..65535]
// for late hole-punch attempts against randomizing symmetric NATs.
std::vector<uint16_t> predict_birthday_nat_ports(uint32_t peer_ipv4_be,
                                                 uint16_t base_port,
                                                 uint16_t attempt,
                                                 size_t max_candidates = 8u);

// Computes the exact hole-punch packet plan for one peer attempt.
// Strictly disables TTL=2 opener, low-port sweep, stride, and birthday probing
// for loopback, RFC1918 LAN, invalid unicast targets, or kRelayOnly IP-privacy mode.
NatPunchPlan build_nat_punch_plan(uint32_t peer_ipv4_be,
                                  uint16_t peer_base_port,
                                  uint16_t attempt,
                                  bool low_ports_due,
                                  bool enable_ttl2,
                                  bool enable_low_ports,
                                  bool enable_stride_prediction,
                                  bool relay_only,
                                  int32_t observed_stride = 0,
                                  bool allow_birthday_spray = true);

// Mid-match IPv4 <-> IPv6 dual-stack failover state machine (BrawlOnline UpdatePaths):
// - Both peers exchange periodic path-health notes (every 250 ms) carrying
//   which paths they heard from the peer within kPathQuietUs (1000 ms).
// - If bidirectional IPv4 goes quiet while bidirectional IPv6 is healthy,
//   immediately fails over to IPv6.
// - Switches back to IPv4 once bidirectional IPv4 stays healthy for
//   kPathBackBaseUs * 2^(min(path_switches / 2, 5)) (capped at 60 s).
struct DualStackPathState {
    static constexpr uint64_t kPathNoteIntervalUs = 250'000ull;
    static constexpr uint64_t kPathQuietUs = 1'000'000ull;
    static constexpr uint64_t kPathBackBaseUs = 3'000'000ull;
    static constexpr uint64_t kPathBackMaxUs = 60'000'000ull;

    bool via6 = false;
    uint64_t last_rx4_us = 0;
    uint64_t last_rx6_us = 0;
    uint64_t last_note_rx_us = 0;
    uint64_t good4_since_us = 0;
    bool peer_hears4 = false;
    bool peer_hears6 = false;
    uint32_t path_switches = 0;

    void reset() { *this = DualStackPathState{}; }
    void on_rx4(uint64_t now_us) { last_rx4_us = now_us; }
    void on_rx6(uint64_t now_us) { last_rx6_us = now_us; }
    void on_path_note(bool hears4, bool hears6, uint64_t now_us) {
        peer_hears4 = hears4;
        peer_hears6 = hears6;
        last_note_rx_us = now_us;
    }

    uint8_t local_hears_mask(uint64_t now_us) const {
        const bool in4 = last_rx4_us != 0 && now_us >= last_rx4_us && (now_us - last_rx4_us) < kPathQuietUs;
        const bool in6 = last_rx6_us != 0 && now_us >= last_rx6_us && (now_us - last_rx6_us) < kPathQuietUs;
        return static_cast<uint8_t>((in4 ? 1u : 0u) | (in6 ? 2u : 0u));
    }

    uint64_t switchback_hold_us() const {
        const uint32_t shift = std::min<uint32_t>(path_switches / 2u, 5u);
        const uint64_t hold = kPathBackBaseUs << shift;
        return hold > kPathBackMaxUs ? kPathBackMaxUs : hold;
    }

    // Updates `via6` according to path health; returns true if the active path switched.
    bool update(uint64_t now_us, bool has_v6);
};

// RFC 8305 Happy-Eyeballs dual-stack IPv4 vs IPv6 initial race evaluator.
enum class DualStackWinner : uint8_t {
    kNone = 0,
    kIpv4 = 1,
    kIpv6 = 2,
};

struct HappyEyeballsRace {
    static constexpr uint64_t kDefaultHeadstartUs = 250'000ull; // RFC 8305 250 ms IPv4 headstart

    uint64_t start_us = 0;
    uint64_t headstart_us = kDefaultHeadstartUs;
    bool v4_ready = false;
    bool v6_ready = false;
    uint64_t v4_ready_us = 0;
    uint64_t v6_ready_us = 0;

    void reset(uint64_t now_us, uint64_t v4_headstart_us = kDefaultHeadstartUs) {
        start_us = now_us;
        headstart_us = v4_headstart_us;
        v4_ready = false;
        v6_ready = false;
        v4_ready_us = 0;
        v6_ready_us = 0;
    }

    void note_v4_ready(uint64_t now_us) {
        if (!v4_ready) v4_ready_us = now_us;
        v4_ready = true;
    }

    void note_v6_ready(uint64_t now_us) {
        if (!v6_ready) v6_ready_us = now_us;
        v6_ready = true;
    }

    DualStackWinner select(uint64_t now_us, bool has_v4_cand, bool prefer_v6_failover) const;
};

} // namespace wiiunet
