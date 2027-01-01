#pragma once

// Non-blocking cross-platform UDP transport for libwiiunet rollback netplay:
// - Binds an IPv4 UDP socket (supporting ephemeral port 0) and resolves peer slot endpoints
// - Symmetric pre-match handshake verifying 32-byte content_manifest_hash + session config
//   and exchanging opaque per-player peer_app_blobs (<= 256 bytes each)
// - Optional deterministic network impairment queue (simulated RTT, jitter, packet loss) for
//   loopback soak testing (zero-overhead direct sendto() when disabled)

#include "wiiunet/rollback_core.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace wiiunet {

template <size_t MaxBytes>
struct FixedBlob {
    std::array<uint8_t, MaxBytes> data{};
    uint16_t len = 0u;

    constexpr bool empty() const noexcept { return len == 0u; }
    constexpr size_t size() const noexcept { return static_cast<size_t>(len); }
    constexpr size_t capacity() const noexcept { return MaxBytes; }
    constexpr void clear() noexcept { len = 0u; }

    std::span<const uint8_t> span() const noexcept {
        return std::span<const uint8_t>(data.data(), static_cast<size_t>(len));
    }

    bool assign(const uint8_t* src, size_t n) noexcept {
        if (n > MaxBytes) return false;
        if (n > 0u && src == nullptr) return false;
        if (n > 0u) std::memcpy(data.data(), src, n);
        len = static_cast<uint16_t>(n);
        return true;
    }

    bool assign(std::span<const uint8_t> src) noexcept {
        return assign(src.data(), src.size());
    }

    bool operator==(const FixedBlob& o) const noexcept {
        return len == o.len && (len == 0u || std::memcmp(data.data(), o.data.data(), len) == 0);
    }
    bool operator!=(const FixedBlob& o) const noexcept { return !(*this == o); }
};

using AppBlob = FixedBlob<kMaxHandshakeAppBlobBytes>;

struct PeerEndpoint {
    int slot = -1;
    std::string host;
    uint16_t port = 0;
};

struct NetImpairmentConfig {
    bool enabled = false;
    float rtt_ms = 0.0f;    // simulated round-trip time (each direction adds rtt_ms * 0.5)
    float jitter_ms = 0.0f; // uniform +/- one-way jitter in milliseconds
    float loss_pct = 0.0f;  // [0..50] deterministic packet drop probability
    uint32_t seed = 0x53344E54u;
};

struct HandshakeConfig {
    uint32_t session_id = 0;
    int local_slot = 0;
    int num_players = 2;
    int local_delay = 0;
    int max_rollback = 8;
    std::array<uint8_t, 32> content_manifest_hash{};
    uint32_t timeout_ms = 10000;
    uint8_t local_caps = kWireCapAll;
    uint64_t local_session_seed = 0;
    bool explicit_session_seed = false;
    uint32_t local_sim_version = 0;
    uint8_t local_render_skip_mode = 0;
    uint8_t local_checksum_mode = kChecksumModeFullRam;
    AppBlob local_app_blob{};
    const std::atomic<bool>* stop_requested = nullptr;
};

struct HandshakeResult {
    bool ok = false;
    bool manifest_mismatch = false;
    bool config_mismatch = false;
    bool timed_out = false;
    bool canceled = false;
    bool peer_disconnected = false;
    int mismatch_slot = -1;
    uint8_t negotiated_caps = 0u;
    std::array<uint8_t, kMaxPlayers> peer_caps{};
    bool has_session_seed = false;
    uint64_t negotiated_session_seed = 0;
    bool has_ext_negotiation = false;
    uint32_t negotiated_sim_version = 0;
    uint8_t negotiated_render_skip_mode = 0;
    uint8_t negotiated_checksum_mode = kChecksumModeFullRam;
    std::array<AppBlob, kMaxPlayers> peer_app_blobs{};
    std::string error;
    std::string remote_manifest_hex;
};

struct TransportStats {
    uint64_t datagrams_tx = 0;
    uint64_t datagrams_rx = 0;
    uint64_t bytes_tx = 0;
    uint64_t bytes_rx = 0;
    uint64_t datagrams_dropped_sim = 0;
    uint64_t send_errors = 0;
};

// Returns true if network-byte-order IPv4 address is in 127.0.0.0/8.
bool is_loopback_ipv4_be(uint32_t ip_be);

// Parse "slot=host:port" or "host:port" (with implicit slot) helper.
bool parse_peer_endpoint(const std::string& spec, int default_slot, PeerEndpoint& out);

// Lowercase hex encoder for 32-byte content manifest hashes.
std::string manifest_hash_to_hex(const std::array<uint8_t, 32>& hash);

class RollbackTransport {
public:
    RollbackTransport();
    ~RollbackTransport();

    RollbackTransport(const RollbackTransport&) = delete;
    RollbackTransport& operator=(const RollbackTransport&) = delete;

    // Opens and binds the non-blocking UDP socket (`bind_host` empty = INADDR_ANY; `listen_port == 0` = ephemeral).
    bool open(const std::string& bind_host, uint16_t listen_port,
              const std::vector<PeerEndpoint>& peers,
              const NetImpairmentConfig& impairment,
              std::string& err);

    void close();
    bool is_open() const;
    uint16_t bound_port() const { return bound_port_; }
    uint32_t bound_ipv4_be() const { return bound_ipv4_be_; }

    // Updates or adds a peer endpoint after open (useful in tests with ephemeral ports).
    bool set_peer(const PeerEndpoint& ep, std::string& err);

    // Performs symmetric pre-match handshake with all configured remote slots.
    // Verifies 32-byte content_manifest_hash and rollback config, negotiates wire capabilities
    // (XOR-RLE compression, kBundle, early piggyback), propagates canonical 64-bit session_seed
    // (slot 0 authority when guests use auto), and exchanges opaque peer_app_blobs (<= 256 B).
    HandshakeResult perform_handshake(const HandshakeConfig& cfg);

    HandshakeResult perform_handshake(uint32_t session_id, int local_slot, int num_players,
                                      int local_delay, int max_rollback,
                                      const std::array<uint8_t, 32>& content_manifest_hash,
                                      uint32_t timeout_ms = 10000,
                                      uint8_t local_caps = kWireCapAll,
                                      uint64_t local_session_seed = 0,
                                      bool explicit_session_seed = false,
                                      uint32_t local_sim_version = 0,
                                      uint8_t local_render_skip_mode = 0,
                                      uint8_t local_checksum_mode = kChecksumModeFullRam,
                                      std::span<const uint8_t> local_app_blob = {});

    // Sends a datagram to `target_slot`. When impairment is disabled, calls sendto() directly.
    bool send_to_slot(int target_slot, const uint8_t* data, size_t len, uint64_t now_us,
                      bool bypass_impairment = false);

    // Flushes any due delayed packets from the impairment queue.
    void flush_outgoing(uint64_t now_us);

    // Non-blocking receive of one UDP datagram. Returns true if a datagram was read into `out`.
    bool recv_packet(std::vector<uint8_t>& out, int* out_from_slot = nullptr);

    // Zero-allocation non-blocking receive of one UDP datagram into a caller-supplied buffer.
    bool recv_packet_into(uint8_t* dst, size_t cap, size_t& out_len, int* out_from_slot = nullptr);

    using RecvPacketCallback = void (*)(void* ctx, const uint8_t* data, size_t len, int from_slot);

    // Non-blocking burst drain: reads all immediately ready valid datagrams (up to max_packets)
    // without sleeping or heap-allocating, invoking `cb` for each datagram.
    size_t drain_recv_cb(void* ctx, RecvPacketCallback cb, size_t max_packets = 256u);

    template <typename Fn>
    size_t drain_recv(Fn&& fn, size_t max_packets = 256u) {
        struct Adapter {
            Fn* fn_ptr;
            static void call(void* ctx, const uint8_t* data, size_t len, int from_slot) {
                (*static_cast<Adapter*>(ctx)->fn_ptr)(data, len, from_slot);
            }
        } adapter{&fn};
        return drain_recv_cb(&adapter, &Adapter::call, max_packets);
    }

    // Waits up to `timeout_ms` for the UDP socket to become readable via WSAPoll/poll.
    bool wait_readable(int timeout_ms);

    // Replies to a late retransmitted kHandshake that arrives after handshake completed.
    void maybe_reply_late_handshake(const uint8_t* data, size_t len,
                                    uint32_t session_id, int local_slot, int num_players,
                                    int local_delay, int max_rollback,
                                    const std::array<uint8_t, 32>& content_manifest_hash,
                                    uint64_t now_us,
                                    uint8_t local_caps = kWireCapAll,
                                    uint64_t negotiated_session_seed = 0,
                                    int from_slot = -1);

    TransportStats stats() const { return stats_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    uint16_t bound_port_ = 0;
    uint32_t bound_ipv4_be_ = 0;
    TransportStats stats_{};
};

} // namespace wiiunet
