#pragma once

// Regional UDP relay, parallel multi-region probing & midpoint selection,
// seamless mid-match backup relay failover, simultaneous NAT hole-punching,
// and local per-slot UDP bridge for Sm4shNet rollback netplay.
//
// Exposes one local loopback UDP port per remote peer slot so RollbackTransport
// and live_rollback can send and receive standard S4NT rollback datagrams
// transparently over Direct IPv4/IPv6 P2P or an authenticated Regional Relay
// (supporting strict IP privacy when RelayPolicy::kRelayOnly is requested).

#include "wiiunet/loop_watch.h"
#include "wiiunet/nat_traversal.h"
#include "wiiunet/transport.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace wiiunet {

constexpr uint32_t kRelayMagic = 0x52344D53u; // "SM4R" little-endian
constexpr uint8_t kRelayVersion = 1;
constexpr size_t kRelayHeaderBytes = 12;
constexpr size_t kRelayMaxDatagramBytes = 1200;
constexpr size_t kRelayMaxPayloadBytes = 1024;
constexpr size_t kRegionNameMax = 16;
constexpr size_t kProbePingBodyBytes = 36; // probe_id(4) + client_send_us(8) + pad(24)
constexpr size_t kProbePingWireBytes = kRelayHeaderBytes + kProbePingBodyBytes; // 48B (> 44B kProbePong)
constexpr size_t kRelayRegisterBodyBytes = 20; // match_id(4) + token(8) + slot(1) + num_players(1) + flags(2) + expiry_s(4)
constexpr uint32_t kRelayTokenMaxSkewSeconds = 3600u;

constexpr uint16_t kRelayFlagPrivacyOnly = 1u << 0;
constexpr uint8_t kRelayBroadcastSlot = 0xFFu;

enum class RelayMsgType : uint8_t {
    kProbePing = 0x01,
    kProbePong = 0x02,
    kRelayRegister = 0x10,
    kRelayRegisterAck = 0x11,
    kRelayData = 0x12,
    kPunch = 0x20,
    kPunchAck = 0x21,
    kDirectData = 0x22,
    kKeepalive = 0x23,
    kPathProbe = 0x24,
};

enum class RelayPolicy : uint8_t {
    kAuto = 0,        // Give direct IPv4/IPv6 hole-punch a direct_prefer_ms head start; fall back to relay & upgrade mid-match
    kDirectOnly = 1,  // Direct P2P hole-punch only (LAN or direct testing)
    kRelayOnly = 2,   // Strict IP privacy: never punch peer IPs, always forward through regional relay
    kPreferRelay = 3, // Prefer regional relay whenever available; fall back to direct P2P if no relay
};

enum class RelayRouteKind : uint8_t {
    kUnconnected = 0,
    kDirectP2P = 1,
    kRegionalRelay = 2,
    kDirectIPv6 = 3,
};

struct RelayRegionEndpoint {
    std::string region_id;
    std::string host;
    uint16_t port = 0;
    bool standby = false;
};

struct RegionProbeResult {
    std::string region_id;
    std::string host;
    uint16_t port = 0;
    bool reachable = false;
    uint16_t rtt_ms = 0xFFFFu;
    uint8_t load_pct = 0;
    // Multi-sample telemetry (default-initialized for backward compatibility):
    uint16_t min_rtt_ms = 0xFFFFu;
    uint16_t smoothed_rtt_ms = 0xFFFFu;
    uint16_t jitter_ms = 0;
    uint8_t probes_sent = 0;
    uint8_t probes_received = 0;
};

struct RelayProbeConfig {
    uint32_t timeout_ms = 600u;       // Total wall-clock probe budget across all bursts
    uint8_t samples_per_relay = 4u;   // Multi-sample bursts for EWMA RTT + RFC 3550 jitter
    uint32_t sample_interval_ms = 35u;// Spacing between probe bursts
    uint32_t dns_timeout_ms = 250u;   // Bounded non-blocking DNS timeout per hostname
};

// Parallel multi-region UDP relay prober computing smoothed EWMA RTT, RFC 3550
// jitter, minimum RTT, packet loss, and server load per candidate relay.
// Auto-binds 127.0.0.1 when all candidates are loopback (zero firewall prompts).
struct RelayProbeList {
    std::vector<RelayRegionEndpoint> candidates;
    RelayProbeConfig config{};

    std::vector<RegionProbeResult> probe() const;
};

struct PeerRegionRtt {
    std::string region_id;
    uint16_t rtt_ms = 0xFFFFu;
    uint16_t jitter_ms = 0;
    uint8_t load_pct = 0;
    bool reachable = false;
};

struct MidpointRelayChoice {
    bool found = false;
    std::string region_id;
    uint32_t estimated_pair_rtt_ms = 0xFFFFFFFFu; // Worst-pair end-to-end RTT (RTT_i + RTT_j) through relay
    uint16_t max_leg_rtt_ms = 0xFFFFu;            // Worst single player->relay leg RTT
    uint16_t leg_imbalance_ms = 0xFFFFu;          // max_leg - min_leg RTT across participants
    uint32_t composite_score = 0xFFFFFFFFu;
};

struct RelayPacket {
    RelayMsgType type = RelayMsgType::kProbePing;

    // Probe fields
    uint32_t probe_id = 0;
    uint64_t client_send_us = 0;
    std::string region_id;
    uint8_t load_pct = 0;

    // Match/auth fields
    uint32_t match_id = 0;
    uint64_t token = 0; // relay_token (relay msgs) or connect_token (direct msgs)
    uint32_t relay_expiry_s = 0; // Unix epoch seconds (kRelayRegister)
    uint8_t slot = 0;
    uint8_t dst_slot = 0;
    uint8_t num_players = 0;
    uint8_t status = 0;
    uint16_t flags = 0;
    uint16_t attempt = 0;

    // Observed reflexive IPv4 address (network byte order IPv4, host byte order port)
    uint32_t observed_ipv4_be = 0;
    uint16_t observed_port = 0;

    // Optional return-routability challenge echoed by kKeepalive on kRelayRegisterAck (0 = legacy 12B/16B)
    uint64_t challenge = 0;

    // Inner opaque rollback datagram bytes (kRelayData / kDirectData)
    std::vector<uint8_t> payload;
};

// Computes standard IEEE CRC-32 (used by SM4R and SM4M wire codecs).
uint32_t wire_crc32(const uint8_t* data, size_t len);

// Computes stateless SM4R HMAC-SHA256 relay token:
//   mac = HMAC-SHA256(secret, "sm4r-tok/v1|" || le32(match_id) || u8(slot) ||
//                     u8(num_players) || le16(flags) || le32(expiry_s))
//   token = le64(mac[0..8]) (clamped to 1 if 0).
uint64_t compute_sm4r_relay_token(std::string_view secret,
                                  uint32_t match_id,
                                  uint8_t slot,
                                  uint8_t num_players,
                                  uint16_t flags,
                                  uint32_t expiry_s);

// Verifies expiry window (now_s <= expiry_s <= now_s + 3600) and constant-time
// HMAC token against current_secret (and optional prev_secret during key rotation).
bool verify_sm4r_relay_token(uint64_t presented_token,
                             uint32_t expiry_s,
                             uint32_t now_s,
                             uint32_t match_id,
                             uint8_t slot,
                             uint8_t num_players,
                             uint16_t flags,
                             std::string_view current_secret,
                             std::string_view prev_secret = {});

// Deterministically derives a non-zero 64-bit pairwise ConnectToken for a slot pair
// from MatchFound fields (FNV-1a 64-bit, symmetric in (slot_a, slot_b), clamped >= 1).
uint64_t derive_peer_connect_token(uint32_t match_id,
                                   uint64_t match_connect_token,
                                   uint8_t slot_a,
                                   uint32_t ext_ipv4_a_be,
                                   uint16_t ext_port_a,
                                   uint8_t slot_b,
                                   uint32_t ext_ipv4_b_be,
                                   uint16_t ext_port_b);

// Binary SM4R wire codec (little-endian, strictly bounds- and CRC-checked).
bool encode_relay_packet(const RelayPacket& pkt, std::vector<uint8_t>& out);
bool decode_relay_packet(const uint8_t* data, size_t len, RelayPacket& out);

// Computes composite quality score for a single probed relay (lower is better;
// incorporates smoothed RTT, jitter, packet loss, and >80% overload penalty).
uint32_t relay_selection_score(const RegionProbeResult& r);

// Selects the lowest-score reachable single-player nearest relay.
bool select_nearest_relay(const std::vector<RegionProbeResult>& results, RegionProbeResult& out);

// Selects the optimal midpoint relay across 2..8 players' regional RTT tables,
// minimizing worst-pair end-to-end RTT (RTT_i + RTT_j) with jitter, overload,
// and leg-imbalance tie-breaking so cross-coast pairs pick a fast midpoint.
MidpointRelayChoice select_midpoint_relay(const std::vector<std::vector<PeerRegionRtt>>& player_probes);

// Convenience 2-player midpoint selector from local probe results + remote peer RTTs.
MidpointRelayChoice select_midpoint_relay_2p(const std::vector<RegionProbeResult>& local_probes,
                                             const std::vector<PeerRegionRtt>& peer_probes);

// Probes candidate regional relays in parallel and returns results sorted by
// reachability and ascending composite quality score (smoothed RTT + jitter).
std::vector<RegionProbeResult> probe_regional_relays(const std::vector<RelayRegionEndpoint>& regions,
                                                     uint32_t timeout_ms = 500);

struct RelayPeerTarget {
    int slot = -1;
    std::string external_host;
    uint16_t external_port = 0;
    std::string lan_host;
    uint16_t lan_port = 0;
    std::string ipv6_host;
    uint16_t ipv6_port = 0;
    // Optional signaled remote peer NAT port stride (0 = unknown; never inferred from local router).
    int32_t peer_port_stride = 0;
    // Per-peer IPv4 peer-first holdback (BrawlOnline #800 DS-Lite / #990 ConnectOrder).
    // Held peers wait up to peer_first_wait_ms for inbound peer traffic without freezing other slots.
    bool hold_peer_first_v4 = false;
    // Direct/Room overlay VPN peer inside chosen netplayNetwork CIDR (ZeroTier/Tailscale, BrawlOnline #133).
    bool allow_vpn_lan = false;
    // BrawlOnline #1095: peer's carrier NAT changed its UDP port (ext_port != lan_port).
    bool peer_port_changed = false;
    // BrawlOnline #1095 + #325: previous connect to this port-changing peer failed -> drain 1024-port
    // block opener during open_router_lead_ms BEFORE first kPunch.
    bool early_port_block = false;
};

struct RelayConfig {
    std::string bind_host = "0.0.0.0";
    uint16_t external_port = 0; // 0 = ephemeral
    std::string bind_host6;     // empty = auto (::1 for loopback-only IPv6 targets, :: for WAN IPv6 targets)
    uint16_t external_port6 = 0;
    std::string relay_host;
    uint16_t relay_port = 0;

    uint32_t match_id = 0;
    uint64_t relay_token = 0;
    uint32_t relay_expiry_s = 0;
    uint64_t connect_token = 0;
    int local_slot = 0;
    int num_players = 2;

    RelayPolicy policy = RelayPolicy::kAuto;
    uint32_t direct_prefer_ms = 3500;           // In kAuto, hold kUnconnected up to this window so asymmetric PC load skew (desktop vs laptop) + WAN direct punches succeed before relay fallback
    uint32_t direct_failover_quiet_ms = 1500;   // In kAuto, fail over to warm regional relay if direct path goes silent > this window (>1000ms IPv4->IPv6 failover)
    uint32_t punch_timeout_ms = 4000;           // Must be >= direct_prefer_ms so initial punching never goes dark before relay fallback or during CoW load skew
    uint32_t upgrade_punch_initial_ms = 500;    // Mid-match background upgrade punch initial interval (doubles up to upgrade_punch_max_ms)
    uint32_t upgrade_punch_max_ms = 10000;      // Mid-match background upgrade punch max backoff interval
    uint32_t direct_rtt_hysteresis_ms = 15;     // Prefer Direct P2P on ties/near-ties: allow upgrade whenever direct RTT <= relayed e2e RTT + margin
    uint32_t direct_reupgrade_cooldown_ms = 1500; // Anti-flap cooldown after a direct blackout failover before re-upgrading to direct
    uint32_t ipv4_first_ms = 2000;
    bool enable_low_ttl_opener = true;          // IP_TTL=2 router pinhole opener (disabled on loopback/relay-only)
    bool enable_low_port_punch = true;          // PunchLowPorts 1024..1031 (disabled on loopback/relay-only)
    bool enable_port_stride_prediction = true;  // Symmetric-NAT port stride probing (disabled on loopback/relay-only)
    bool enable_upnp_natpmp = true;             // Background UPnP IGD / PCP / NAT-PMP (disabled on loopback/relay-only)
    bool enable_qos = true;                     // Windows qWave Voice DSCP + MediaStreamingMode (WAN only; auto-unmarks after 3s silence)
    bool enable_midmatch_upgrade = true;        // Mid-match relay -> direct background upgrade (overridable via SM4SHNET_P2P_MIDMATCH_UPGRADE=0)
    uint32_t mm_observed_ipv4_be = 0;           // MM-observed reflexive public IPv4 (gates RFC1918 LAN punching to same-NAT peers)
    uint16_t mm_observed_port = 0;              // MM-observed reflexive UDP port (compared with relay ack to measure local router stride)
    int32_t observed_port_stride = 0;           // Local router observed port stride (telemetry only; never applied to remote peer punch plans)
    std::vector<RelayPeerTarget> peers;
    // Optional per-slot direct P2P authentication tokens (0 = fall back to match connect_token).
    std::array<uint64_t, kMaxPlayers> peer_connect_tokens{};

    // Multi-region backup failover & Happy-Eyeballs tuning (all default-initialized):
    std::string relay_region;                   // Optional label for primary relay
    std::vector<RelayRegionEndpoint> backup_relays; // Ordered backup relays for seamless mid-match failover
    uint32_t relay_failover_quiet_ms = 1200;    // Fail over to next warm backup relay if active relay goes silent > this window
    uint32_t relay_register_timeout_ms = 600;   // Promote backup relay if primary fails to ACK registration within this window
    uint32_t happy_eyeballs_v4_headstart_ms = 250; // RFC 8305 IPv4 headstart when IPv6 connects first in kAuto
    // DS-Lite AFTR peer-first holdback (BrawlOnline #800): when true, suppress outbound IPv4
    // punches to WAN peers until any peer packet arrives or peer_first_wait_ms elapses
    // (strictly inside direct_prefer_ms=1200ms; 0 ms added to relay fallback; IPv6 unaffected).
    bool carrier_changed_port_dslite = false;
    uint32_t peer_first_wait_ms = 1000u;
    // Mandatory lead gap after IP_TTL=2 router-opener before first real WAN IPv4 kPunch (BrawlOnline #739).
    // Strictly skipped on loopback, RFC1918 LAN, and IPv6.
    uint32_t open_router_lead_ms = 100u;
    // Optional steady_now_us() timestamp when TakeCompletedMatch already fired IP_TTL=2 openers on g_mmSock.
    uint64_t pre_opened_router_us = 0u;
    // Optional OS adapter override (BrawlOnline #1096) applied via IP_UNICAST_IF / IPV6_UNICAST_IF.
    std::optional<NetworkAdapterInfo> chosen_adapter;
    // Loopback test override enabling PortBlockOpener on 127.0.0.1 in deterministic unit tests.
    bool allow_loopback_port_block_for_test = false;
};

struct RelayStats {
    uint64_t relay_tx_packets = 0;
    uint64_t relay_broadcast_tx_packets = 0;
    uint64_t relay_rx_packets = 0;
    uint64_t direct_tx_packets = 0;
    uint64_t direct_rx_packets = 0;
    uint64_t ipv6_direct_tx_packets = 0;
    uint64_t ipv6_direct_rx_packets = 0;
    uint64_t ipv6_path_switches = 0;
    uint64_t mid_match_direct_upgrades = 0;
    uint64_t direct_failovers_to_relay = 0;
    uint64_t punch_tx_packets = 0;
    uint64_t punch_rx_packets = 0;
    uint64_t low_port_punch_packets = 0;
    uint64_t stride_punch_packets = 0;
    uint64_t dropped_invalid = 0;
    uint64_t bridge_tx_packets = 0;
    uint64_t bridge_rx_packets = 0;
    bool relay_registered = false;
    bool nat_port_mapped = false;
    // Multi-relay failover & token refresh telemetry:
    uint64_t relay_failovers = 0;
    uint64_t relay_token_refreshes = 0;
    uint32_t active_relay_index = 0;
    // NAT-punching diagnostics (ConnectToken multi-IP CGNAT & TTL=2 router opener):
    uint64_t cgnat_ip_change_accepts = 0;
    uint64_t ttl2_opener_packets = 0;
    uint64_t port_block_packets = 0;
    uint64_t port_block_runs = 0;
    uint64_t relay_register_tx_packets = 0;
};

class RelayClient {
public:
    RelayClient();
    ~RelayClient();

    RelayClient(const RelayClient&) = delete;
    RelayClient& operator=(const RelayClient&) = delete;

    // Pure symmetric Direct-over-Relay route decision helper (unit-testable).
    // Never estimates 2-leg relay RTT from 1-leg RTT; when relayed_e2e_rtt_us == 0,
    // allows direct upgrade immediately, and prefers Direct P2P on ties/near-ties.
    static bool should_prefer_direct_over_relay(uint64_t direct_rtt_us,
                                                uint64_t relayed_e2e_rtt_us,
                                                uint32_t direct_prefer_margin_ms = 15u) noexcept {
        if (direct_rtt_us == 0u || relayed_e2e_rtt_us == 0u) return true;
        const uint64_t margin_us = uint64_t(direct_prefer_margin_ms) * 1000ull;
        return direct_rtt_us <= (relayed_e2e_rtt_us + margin_us);
    }

    // Computes the effective initial aggressive hole-punching window in ms.
    // Guarantees:
    //   1. Never shorter than direct_prefer_ms (eliminates any zero-punch blackout
    //      while peers are still kUnconnected awaiting direct_prefer_ms expiry).
    //   2. When peer-first holdback (DS-Lite AFTR or ConnectOrder retry) delays
    //      outbound IPv4 punches by peer_first_wait_ms, extends the punch window
    //      by peer_first_wait_ms so the peer still receives the full punch budget.
    static uint32_t effective_punch_timeout_ms(const RelayConfig& cfg) noexcept {
        uint32_t base_ms = std::max<uint32_t>(cfg.punch_timeout_ms, cfg.direct_prefer_ms);
        bool any_hold = cfg.carrier_changed_port_dslite;
        if (!any_hold) {
            for (const auto& p : cfg.peers) {
                if (p.hold_peer_first_v4) {
                    any_hold = true;
                    break;
                }
            }
        }
        if (any_hold && cfg.peer_first_wait_ms > 0u) {
            const uint64_t extended = uint64_t(base_ms) + uint64_t(cfg.peer_first_wait_ms);
            base_ms = static_cast<uint32_t>(std::min<uint64_t>(extended, 60'000ull));
        }
        return base_ms;
    }

    // Opens the external UDP socket and allocates one local loopback UDP bridge
    // socket (127.0.0.1:ephemeral) per remote peer slot.
    bool open(const RelayConfig& cfg, std::string& err);

    // Starts the background I/O pump thread. Safe to call after open().
    bool start(std::string& err);

    // Stops the background pump thread and closes all sockets cleanly.
    void close();

    // Runs one non-blocking I/O & timer tick (usable directly in single-thread tests).
    void poll_once(uint64_t now_us);

    // Optional non-owning LoopWatch polled on the RelayClient I/O thread every 100 ms
    // and notified on valid remote network RX (pass nullptr to detach before destroying watch).
    void attach_loop_watch(LoopWatch* watch);

    // Deterministic single-threaded test helper: injects one raw SM4R IPv4 datagram
    // from an explicit (src_ipv4_be, src_port) through the exact production RX & route path.
    void inject_inbound_v4_for_test(const uint8_t* data,
                                    size_t len,
                                    uint32_t src_ipv4_be,
                                    uint16_t src_port,
                                    uint64_t now_us);
    void inject_inbound_v6_for_test(const uint8_t* data,
                                    size_t len,
                                    const uint8_t src_ipv6[16],
                                    uint16_t src_port,
                                    uint64_t now_us);

    using V4TxHookFn = std::function<void(uint32_t dst_ipv4_be, uint16_t dst_port, const uint8_t* data, size_t len)>;
    void set_v4_tx_hook_for_test(V4TxHookFn hook);
    void set_wall_epoch_s_override_for_test(uint32_t epoch_s);

    // Widens direct_failover_quiet_ms (1500ms -> 4000ms) across inter-game menu/Victory/SSS/BattleScene
    // load pauses so slow loads do not trigger asymmetric direct->relay failovers at Game 2 Frame 0.
    void set_menu_load_grace(bool active);
    bool menu_load_grace() const;

    // Refreshes direct RX timestamps for already-ready peers on ResetForNextMatchPreserveTransport
    // so a transient load pause right before Game 2 does not immediately trip blackout failover.
    void refresh_direct_liveness_for_next_match(uint64_t now_us = 0u);

    // Returns the most recent steady_now_us() timestamp of authenticated direct/relay traffic from
    // `remote_slot` (0 if never heard), used by Frame0Barrier transport-liveness extension.
    uint64_t peer_last_liveness_rx_us(int remote_slot) const;

    uint64_t opened_at_us() const;

    // Waits until every remote peer slot has an active route (Direct P2P or Regional Relay).
    bool wait_ready(uint32_t timeout_ms);

    bool is_open() const;
    uint16_t external_bound_port() const;
    uint32_t external_bound_ipv4_be() const;
    uint16_t external_bound_port6() const;
    uint16_t bridge_port(int remote_slot) const;
    std::vector<PeerEndpoint> bridge_endpoints() const;

    // Optional hint if the caller already knows RollbackTransport's local bound port
    // before its first outbound packet arrives at the bridge.
    void set_local_transport_port(uint16_t port);

    // Detaches the local loopback phase socket (e.g. S4CP -> S4SS -> S4MS -> BattleScene)
    // while keeping external v4/v6 UDP sockets, NAT pinholes, and relay warm with zero unbind gap.
    void detach_local_transport(bool clear_early_inbound = true);

    // Returns true if this open RelayClient already matches the requested session identity.
    bool matches_session(uint32_t match_id,
                         int local_slot,
                         int num_players,
                         RelayPolicy policy) const;

    // Sends a raw application payload burst (e.g. S4NT kDisconnect on pre-match cancel, #831)
    // directly to every active remote peer over direct/relay without requiring a bridge socket.
    size_t send_raw_payload_to_all_peers(const uint8_t* data, size_t len, uint32_t repeat_count = 1u);

    // Downgrades all active QoS flows to BestEffort and clears DSCP markings (BrawlOnline #770).
    void downgrade_qos();
    // Temporarily toggles bulk-data mode (BestEffort while true, restores Voice when false
    // unless permanently downgraded by silence/policing unmark; BrawlOnline MatchQoS::SetBulk).
    void set_qos_bulk(bool bulk);
    bool qos_is_active() const;
    bool qos_is_bulk() const;
    uint32_t qos_tracked_dest_count() const;
    uint32_t qos_qwave_flow_count() const;

    // Seamless mid-match relay switching (keeps local bridge sockets and session alive).
    bool switch_relay(const std::string& host, uint16_t port, const std::string& region_id, std::string& err);
    size_t active_relay_index() const;
    std::string active_relay_region() const;
    uint16_t active_relay_port() const;

    // Stateless HMAC relay token lifecycle: refresh before expiry without dropping in-flight packets.
    bool relay_token_needs_refresh(uint32_t now_s, uint32_t lead_s = 120u) const;
    bool refresh_relay_token(uint64_t new_token, uint32_t new_expiry_s);
    bool update_relay_token(uint64_t new_token, uint32_t new_expiry_s);

    RelayRouteKind peer_route(int remote_slot) const;
    bool peer_using_ipv6(int remote_slot) const;
    uint16_t peer_direct_rtt_ms(int remote_slot) const;  // 0xFFFF if unmeasured
    uint16_t peer_relayed_rtt_ms(int remote_slot) const; // End-to-end 2-leg relayed RTT; 0xFFFF if unmeasured
    uint16_t active_relay_rtt_ms() const;                // 1-leg local->relay RTT; 0xFFFF if unmeasured
    bool all_peers_routable() const;
    bool relay_registered() const;
    NatMappingStatus nat_mapping_status() const;
    std::string observed_external_ip() const;
    uint16_t observed_external_port() const;
    int32_t observed_port_stride() const;
    RelayStats stats() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace wiiunet
