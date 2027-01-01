#pragma once

// Standalone NAT traversal, dual-stack IPv6 SM46 reflexive probing, DS-Lite
// carrier port-change detection, and zero-PII route diagnostic formatting for
// Cemu-Poyo's 4Glory online backend.
//
// Strictly skips all UPnP/PCP/NAT-PMP and WAN IPv6 discovery on loopback
// matchmaking hosts (127.0.0.0/8, ::1, localhost), relay-only IP privacy mode,
// or when NAT traversal is disabled via environment variables.

#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "smash4_online/matchmaking_client.h"
#include "wiiunet/nat_traversal.h"
#include "wiiunet/relay_client.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ForGloryOnline::CoreBackend::NatTraversal
{
	// ---- Loopback, Privacy, and Environment Guards ----

	bool IsLoopbackHostString(std::string_view rawHost) noexcept;
	bool IsIpv4LiteralHost(std::string_view rawHost) noexcept;
	bool IsNatTraversalEnvDisabled() noexcept;

	// Returns true only when mmHost is non-loopback, relayOnly is false,
	// NAT traversal is not disabled by env/config, and targetIpv4Be (if non-zero)
	// is a valid non-loopback unicast IPv4 address.
	bool ShouldEnableNatTraversalForHost(std::string_view mmHost,
	                                     uint32_t targetIpv4Be,
	                                     bool relayOnly,
	                                     bool explicitEnable = true) noexcept;

	// ---- DS-Lite Carrier Port-Change Detection ----

	struct DsLiteDetectionInput
	{
		wiiunet::NatMappingStatus natStatus{};
		uint16_t localUdpPort = 0u;
		uint32_t mmObservedIpv4Be = 0u;
		uint16_t mmObservedPort = 0u;
		bool relayOnly = false;
		bool isLoopback = false;
	};

	struct DsLiteDetectionResult
	{
		bool carrierChangedPortDslite = false;
		bool routerHasNoIpv4 = false;
		bool routerExternalIpPrivate = false;
		bool doubleNatDetected = false;
		bool observedPortChanged = false;
	};

	DsLiteDetectionResult EvaluateDsLiteCarrierPortChange(const DsLiteDetectionInput& in) noexcept;

	// ---- Failed-Connect P2P Order Reversal (Brawl Online ConnectOrder.h / bug #990) ----
	// When direct hole-punching between a peer pair fails (e.g. home router + carrier NAT),
	// reversing which peer initiates first on retry lets the carrier-NAT peer open its
	// outbound mapping before the other peer's packets hit it.

	inline constexpr uint32_t kConnectOrderPeerFirstWaitMs = 1000u;
	inline constexpr uint32_t kConnectFailedAfterMs = 4000u;
	inline constexpr uint32_t kPreMmNatHeadstartMs = 2000u;
	inline constexpr uint32_t kPreMmProbe6WaitCapMs = 400u;
	inline constexpr uint32_t kChosenAdapterProbeTimeoutMs = 3000u;
	inline constexpr uint64_t kChosenAdapterRetryIntervalMs = 60'000ull;

	// ---- PortBlock (#1095) & Pre-Close TTL=2 / Room Port Preservation Helpers ----

	struct ConnectOrderEndpoint;

	// Returns true when CGNAT 1024-port block opening should run for this remote peer:
	// peer's server-observed port differs from its local port, peer is on a non-loopback
	// non-LAN public IPv4 distinct from self's external IPv4, and DS-Lite / relayOnly /
	// NAT-disable env are all inactive.
	bool ShouldEnablePortBlockForPeer(const ConnectOrderEndpoint& peer,
	                                  uint32_t peerExtIpv4Be,
	                                  uint32_t selfExtIpv4Be,
	                                  bool dslite,
	                                  bool relayOnly,
	                                  bool envDisabled) noexcept;

	// Returns true when TakeCompletedMatch() may fire the pre-close IP_TTL=2 router pinhole
	// opener toward this peer (skipped on DS-Lite, ConnectOrder peer-first holdback, same-NAT,
	// loopback/LAN, relayOnly, or disabled NAT traversal).
	bool ShouldSendPreCloseTtl2Opener(uint32_t peerExtIpv4Be,
	                                  uint32_t selfExtIpv4Be,
	                                  bool dslite,
	                                  bool holdPeerFirstV4,
	                                  bool relayOnly,
	                                  bool envDisabled) noexcept;

	// Returns true when NotifyMatchSessionEnded() should preserve the shared UDP gameplay port
	// and UPnP lease across Private Room runbacks (only when staying in room and the finished
	// match connected over Direct IPv4/IPv6).
	bool ShouldPreserveRoomUdpPortOnMatchEnd(bool keepRoom,
	                                         uint16_t prevSharedPort,
	                                         bool lastMatchSucceededOnDirect) noexcept;

	// ---- ChosenAdapter (#1096) Reachability Probe Helpers ----

	// Returns true when the OS default route toward dstIpv4Be already originates from adapterIpv4Be.
	bool IsDefaultRouteUsingAdapterIpv4(uint32_t dstIpv4Be, uint32_t adapterIpv4Be) noexcept;

	// Probes whether sending SM4R kProbePing from `adapter` reaches `host:port` (receives matching
	// kProbePong) within `timeoutMs`. Aborts promptly if `cancelFlag` becomes true.
	// Production callers pass allowLoopbackForTest=false so localhost tests never route via NIC.
	bool ProbeAdapterReachesServer(const wiiunet::NetworkAdapterInfo& adapter,
	                               std::string_view host,
	                               uint16_t port,
	                               uint32_t timeoutMs,
	                               const std::atomic<bool>& cancelFlag,
	                               bool allowLoopbackForTest = false) noexcept;

	// ---- Manual Port Forwarding & Live SM4P UDP Reachability Check (BrawlOnline PortCheck parity) ----

	inline constexpr uint16_t kManualPortMin = 1024u;
	inline constexpr uint16_t kManualPortMax = 65535u;
	inline constexpr char kPortCheckMagic[4] = { 'S', 'M', '4', 'P' };
	inline constexpr uint8_t kPortCheckVersion = 1u;
	inline constexpr uint8_t kPortCheckAnswerKind = 0x81u;
	inline constexpr uint8_t kPortCheckProbeKind = 0x82u;
	inline constexpr size_t kPortCheckRequestLen = 128u;
	inline constexpr size_t kPortCheckTokenMin = 16u;
	inline constexpr size_t kPortCheckTokenMax = 32u;
	inline constexpr size_t kPortCheckAnswerTokenLen = 16u;
	inline constexpr uint32_t kPortCheckAnswerWaitMs = 2000u;
	inline constexpr uint32_t kPortCheckProbeWaitMs = 900u;
	inline constexpr uint32_t kPortCheckInUseWaitMs = 500u;

	enum class PortCheckResult : uint8_t
	{
		Open = 0,
		Closed = 1,
		InUse = 2,
		Unknown = 3,
	};

	const char* PortCheckResultName(PortCheckResult result) noexcept;

	// Validates a manual UDP port: 0 = automatic ephemeral, 1024..65535 = pinned UDP port.
	// Any invalid or privileged port (< 1024) normalizes to 0.
	uint16_t NormalizeManualPort(int64_t rawPort) noexcept;
	uint16_t ParseManualPort(std::string_view raw) noexcept;
	// Reads FORGLORY_MANUAL_PORT / FOURGLORY_MANUAL_PORT / SM4SHNET_MANUAL_PORT.
	uint16_t ResolveManualPortFromEnv() noexcept;

	// Exclusively probes whether `port` on `bindHost` ("" / "0.0.0.0" / "127.0.0.1" / "::" / "::1")
	// is currently free to bind (using SO_EXCLUSIVEADDRUSE on Windows and no SO_REUSEADDR on POSIX).
	// Returns false if another socket or process already holds the port (sets optional outOsError).
	bool IsLocalUdpPortAvailable(std::string_view bindHost,
	                             uint16_t port,
	                             int* outOsError = nullptr) noexcept;

	// Wire-identical SM4P v1 codecs matching server/crates/common/src/port_check.rs.
	bool IsValidPortCheckToken(std::string_view token) noexcept;
	bool EncodePortCheckRequest(uint16_t port, std::string_view token, std::vector<uint8_t>& out);
	bool ParsePortCheckRequest(const uint8_t* data, size_t len, uint16_t& outPort, std::string& outToken);
	std::vector<uint8_t> BuildPortCheckAnswer(std::string_view token);
	std::vector<uint8_t> BuildPortCheckProbe(std::string_view token);

	// Live SM4P UDP reachability check against `mmHost:mmPort` (IPv4 or IPv6):
	// Binds `port` silently without sending from it, asks `mm` from a separate ephemeral socket,
	// and waits for the nonce-matched unsolicited probe from `mm`'s dedicated prober port.
	PortCheckResult CheckManualPortReachability(
		uint16_t port,
		std::string_view mmHost,
		uint16_t mmPort,
		const std::atomic<bool>& cancelFlag,
		const std::optional<wiiunet::NetworkAdapterInfo>& chosenAdapter = std::nullopt,
		uint32_t answerWaitMs = kPortCheckAnswerWaitMs,
		uint32_t probeWaitMs = kPortCheckProbeWaitMs,
		uint32_t inUseWaitMs = kPortCheckInUseWaitMs) noexcept;

	// Formats canonical client-bound SM46 token matching server/crates/common/src/probe6.rs
	// ("cid_<16 lowercase hex>"), or returns empty string when clientId == 0.
	std::string FormatProbe6ClientToken(uint64_t clientId);

	// Resolves default SM46 IPv6 probe hostname for an MM server hostname:
	// "mm.4glory.gg" -> "mm6.4glory.gg" (parallel to BrawlOnline mm6.brawlonline.net),
	// with graceful runtime fallback to mmHost AAAA if mm6 has no AAAA record yet.
	std::string ResolveDefaultProbe6Host(std::string_view mmHost);

	// Chosen VPN network (ZeroTier / Tailscale) parser matching BrawlOnline OnlineSettings.cpp
	// (Tailscale /32 in 100.64.0.0/10 -> /10; home internet adapter guard #133).
	struct ChosenNetplayNetwork
	{
		std::string address;
		uint32_t addressBe = 0u;
		uint32_t networkHost = 0u;
		uint32_t maskHost = 0u;
		bool isHomeAdapter = false;

		bool Valid() const noexcept { return maskHost != 0u && addressBe != 0u && !isHomeAdapter; }
		bool Contains(uint32_t ipv4Be) const noexcept;
	};

	ChosenNetplayNetwork ParseNetplayNetworkCidr(std::string_view rawCidr,
	                                             uint32_t internetLocalIpv4Be = 0u) noexcept;

	// Pure pre-Frame-0 RTT wait budget and honest 2-leg vs 1-leg route RTT helpers.
	uint32_t ComputePreMatchRttWaitMs(uint16_t activeRelayRttMs) noexcept;
	int32_t ResolveRouteRttMs(wiiunet::RelayRouteKind route,
	                          uint16_t peerDirectRttMs,
	                          uint16_t peerRelayedRttMs,
	                          float fallbackRttMs) noexcept;
	int32_t ResolveRouteRelayLegMs(wiiunet::RelayRouteKind route,
	                               uint16_t activeRelayRttMs) noexcept;

	struct ConnectOrderEndpoint
	{
		std::string peerKey;        // Stable peer identifier (connect code, uid, or slot tag)
		uint16_t observedPort = 0u; // Server-observed external UDP port
		uint16_t localPort = 0u;    // Local/LAN UDP port
		int slot = -1;              // Optional match slot for per-peer hold_peer_first_v4 targeting

		bool PortChangedOnTheWay() const noexcept
		{
			return observedPort != 0u && localPort != 0u && observedPort != localPort;
		}
	};

	// String "host:port" variant matching Brawl Online's ConnectOrder::PortChangedOnTheWay.
	bool PortChangedOnTheWay(std::string_view seenAddrPort, std::string_view ownAddrPort) noexcept;

	// Returns true when `self` should hold its outbound direct IPv4 punches for `peer`
	// up to kConnectOrderPeerFirstWaitMs until `peer` is heard from:
	//   - failures == 0: false (first try is simultaneous as before)
	//   - failures == 1: the peer whose port was kept waits first
	//   - failures == 2: the other peer waits
	//   - failures >= 3: deterministic FNV-1a(matchId) parity (tolerates mismatched counts)
	bool LetsPeerSendFirst(std::string_view matchId,
	                       const ConnectOrderEndpoint& self,
	                       const ConnectOrderEndpoint& peer,
	                       uint32_t consecutiveFailures) noexcept;

	// Bounded per-peer consecutive direct-connect failure tracker (cleared on direct success).
	class ConnectFailureTracker
	{
	public:
		static constexpr size_t kMaxTrackedPeers = 512u;

		uint32_t ConsecutiveFailures(std::string_view peerKey) const;
		void NoteOutcome(std::string_view peerKey, bool directConnected);
		void Clear();
		size_t Size() const;

	private:
		mutable std::mutex m_mtx;
		std::unordered_map<std::string, uint32_t> m_failures;
	};

	// ---- Zero-PII Route Diagnostic Logging ----

	struct RouteDiagnosticSnapshot
	{
		wiiunet::RelayRouteKind route = wiiunet::RelayRouteKind::kUnconnected;
		int32_t rttMs = -1;       // < 0 means unmeasured ("na"); strictly 2-leg peer RTT
		int32_t relayLegRttMs = -1; // < 0 means omitted; 1-leg local->relay RTT on kRegionalRelay
		wiiunet::NatMappingStatus natStatus{};
		bool natSkipped = false;
		bool ipv6Ready = false;
		bool ipv6Pending = false;
		bool ipv6Skipped = false;
		bool ipv6CloudflareProxy = false;
		bool dslite = false;
		bool switched = false;
		bool peerHasIpv6 = false;
		bool peerHasIpv4Cand = false;
	};

	const char* RelayRouteKindTag(wiiunet::RelayRouteKind route) noexcept;

	// Formats a single-line diagnostic entry for cemu_log.txt:
	//   [4GloryNet] route=direct-v4|direct-v6|relay rtt=...ms upnp=... natpmp=... ipv6=... dslite=...
	// Guaranteed to emit ZERO raw IPv4 or IPv6 addresses.
	std::string FormatRouteDiagnosticLog(const RouteDiagnosticSnapshot& snap);

	// Returns true ONLY for genuine relay -> direct upgrades (never direct -> relay dead-peer demotions).
	inline constexpr bool IsRouteUpgradeToDirect(
		wiiunet::RelayRouteKind prev,
		wiiunet::RelayRouteKind next) noexcept
	{
		return prev == wiiunet::RelayRouteKind::kRegionalRelay &&
		       (next == wiiunet::RelayRouteKind::kDirectP2P ||
		        next == wiiunet::RelayRouteKind::kDirectIPv6);
	}

	// Preserve direct route attribution in telemetry when a live direct match fails over
	// to kRegionalRelay solely because the remote peer went silent (zero relayed peer RX).
	inline bool ShouldPreserveDirectRouteOnDeadPeerFailover(
		const std::string& prevRouteTag,
		wiiunet::RelayRouteKind curRoute,
		uint64_t matchRelayRxPackets) noexcept
	{
		return curRoute == wiiunet::RelayRouteKind::kRegionalRelay &&
		       matchRelayRxPackets == 0u &&
		       (prevRouteTag == "direct-v4" || prevRouteTag == "direct-v6");
	}

	// Lock-free route transition gate so PollNetwork() only emits logs on initial
	// connect and genuine mid-match route switches (direct <-> relay, v4 <-> v6).
	class RouteLogTracker
	{
	public:
		void Reset() noexcept;
		bool ShouldLogTransition(wiiunet::RelayRouteKind route,
		                         bool& outSwitched,
		                         wiiunet::RelayRouteKind* outPrevRoute = nullptr) noexcept;
		wiiunet::RelayRouteKind LastLoggedRoute() const noexcept;

	private:
		std::atomic<uint8_t> m_lastLogged{ static_cast<uint8_t>(wiiunet::RelayRouteKind::kUnconnected) };
	};

	// ---- NAT Traversal + IPv6 SM46 Manager ----

	struct NatTraversalConfig
	{
		std::string mmHost;
		uint16_t mmPort = 43113u;
		bool relayOnly = false;
		bool enableNatTraversal = true;
		// Optional explicit SM46 probe6 server (or FORGLORY_PROBE6_HOST/PORT env).
		// When empty, auto-discovers AAAA for mm6.4glory.gg (fallback mmHost) on non-loopback hostnames.
		std::string probe6Host;
		uint16_t probe6Port = 0u;
		uint16_t preferredProbe6LocalPort = 0u;
		uint64_t probe6ClientId = 0u;
		// Deterministic loopback-safe test overrides for NatPortMapper (zero LAN multicast).
		bool useTestNatOverrides = false;
		wiiunet::NatMapperTestOverrides testNatOverrides{};
		// Opt out of process-wide shared boot discovery (for isolated unit tests).
		bool disableSharedBootDiscovery = false;
	};

	struct Ipv6HandoverBinding
	{
		std::string bindHost6;
		uint16_t externalPort6 = 0u;
		wiiunet::Ipv6Endpoint reflexive{};
	};

	class NatTraversalManager
	{
	public:
		NatTraversalManager();
		~NatTraversalManager();

		NatTraversalManager(const NatTraversalManager&) = delete;
		NatTraversalManager& operator=(const NatTraversalManager&) = delete;

		// Initializes configuration, starts non-blocking boot UPnP/gateway discovery
		// and IPv6 AAAA pre-warm when target is non-loopback and relayOnly is false.
		void Init(const NatTraversalConfig& cfg);

		// Updates MM host/port/relayOnly (e.g. after user.json reload).
		void UpdateEndpoint(const std::string& mmHost, uint16_t mmPort, bool relayOnly);

		// Pre-MM UDP port mapping for the reserved/shared P2P+MM port.
		// Strictly no-op (returns false, zero LAN/WAN traffic) on loopback, relayOnly,
		// or disabled env unless useTestNatOverrides is active.
		bool MapUdpPort(uint16_t localPort, uint32_t targetIpv4Be, uint32_t waitHeadstartMs = 0u);

		// Non-blocking poll for async IPv6 AAAA discovery and SM46 probe6 replies.
		// Returns true when local_ipv6 newly becomes available or changes.
		bool Poll(uint64_t nowUs = 0u);

		// Bounded wait for an active SM46 probe6 reply (for pre-MM headstart or tests).
		bool WaitProbe6Reply(uint32_t timeoutMs);

		// Closes the active Ipv6ProbeClient socket right before RelayClient binds
		// externalPort6, returning the exact bound port and appropriate bindHost6.
		Ipv6HandoverBinding ReleaseIpv6PortForBind();

		// Re-arms SM46 probing when returning to matchmaking after a match ends.
		// When preferredLocalPort != 0, binds localRoute.addr:preferredLocalPort (shared v4 port).
		void EnsureProbe6Active(uint64_t nowUs = 0u, uint16_t preferredLocalPort = 0u);

		// Associates the active SM4M client_id with SM46 probes so mm server can record
		// server-verified ipv6_seen[cid_<16 hex>] (100% wire-compatible with 0.3.18 servers).
		void SetProbe6ClientId(uint64_t clientId);

		// Unmaps any active UPnP/PCP/NAT-PMP mapping and stops background workers.
		void UnmapUdpPort();

		// Full teardown on backend shutdown.
		void Shutdown();

		bool IsInitialized() const noexcept;
		bool IsLoopbackTarget() const noexcept;
		bool IsNatTraversalActive() const noexcept;
		bool IsBootDiscoveryStarted() const noexcept;
		bool HasMappedPort(uint16_t port) const noexcept;
		uint16_t MappedPort() const noexcept;
		wiiunet::NatMappingStatus NatStatus() const;
		wiiunet::Ipv6Endpoint LocalIpv6() const;
		smash4_online::MmIpv6Endpoint LocalIpv6ForMm() const;
		uint16_t Probe6BoundPort() const noexcept;
		bool Probe6IsPending() const noexcept;
		bool Probe6ServerIsCloudflareProxy() const noexcept;
		bool Probe6WasSkipped() const noexcept;
		bool Probe6ServerIsLoopback() const noexcept;

		DsLiteDetectionResult EvaluateDsLite(uint16_t localUdpPort,
		                                     uint32_t mmObservedIpv4Be,
		                                     uint16_t mmObservedPort) const;

		// Per-peer failed-connect tracking for ConnectOrder P2P order reversal (#990).
		uint32_t ConsecutiveDirectFailures(std::string_view peerKey) const;
		void NoteDirectConnectOutcome(std::string_view peerKey, bool directConnected);
		void ClearDirectConnectFailures();

		// Evaluates per-peer ConnectOrder across all remote peers and sets
		// target.hold_peer_first_v4 strictly on each failing pair (never freezing
		// unrelated peers in 3P/4P rooms, BrawlOnline #990).
		bool ApplyConnectOrderToRelayTargets(std::vector<wiiunet::RelayPeerTarget>& targets,
		                                     std::string_view matchId,
		                                     const ConnectOrderEndpoint& self,
		                                     const std::vector<ConnectOrderEndpoint>& remotes) const;

		// Evaluates ConnectOrder across all remote peers, populates per-peer
		// RelayPeerTarget::hold_peer_first_v4, and sets informational cfg.peerFirstHoldback.
		bool ApplyConnectOrderToWiiuNetConfig(Rollback::WiiuNetConfig& cfg,
		                                      std::string_view matchId,
		                                      const ConnectOrderEndpoint& self,
		                                      const std::vector<ConnectOrderEndpoint>& remotes) const;

		// Populates RelayPeerTarget::peer_port_changed and early_port_block (#1095) per peer.
		void ApplyPortBlockPolicyToRelayTargets(std::vector<wiiunet::RelayPeerTarget>& targets,
		                                        const std::vector<ConnectOrderEndpoint>& remotes,
		                                        uint32_t selfExtIpv4Be,
		                                        bool dslite,
		                                        bool relayOnly) const;

		// Configures the user-selected "Network for online games" CIDR (#1096), launching
		// a non-blocking 3s SM4R reachability probe against mmHost:mmPort when applicable.
		void SetChosenNetworkCidr(std::string_view rawCidr);

		// Returns the verified non-default adapter when it is confirmed to reach the server;
		// returns std::nullopt for Automatic, home-default, loopback, or unreachable VPNs.
		std::optional<wiiunet::NetworkAdapterInfo> ActiveChosenAdapter() const;

		// Test helper: checks whether a background ChosenAdapter probe is currently active.
		bool ChosenAdapterProbeInFlightForTest() const noexcept;

		// Enriches WiiuNetConfig with peer WAN/LAN/IPv6 targets, MM-observed reflexive
		// IPv4/port, IPv6 bindHost6/externalPort6, DS-Lite + ConnectOrder peer-first holdback,
		// and UPnP deduplication flag.
		void ApplyToWiiuNetConfig(Rollback::WiiuNetConfig& cfg,
		                          const smash4_online::MatchAssignment* assignment,
		                          uint16_t localUdpPort,
		                          bool releaseProbe6Socket = false);

		RouteDiagnosticSnapshot BuildRouteDiagnostic(wiiunet::RelayRouteKind route,
		                                             int32_t rttMs,
		                                             const wiiunet::NatMappingStatus* relayNatStatus,
		                                             bool dslite,
		                                             bool switched = false,
		                                             bool peerHasIpv6 = false,
		                                             bool peerHasIpv4Cand = false,
		                                             int32_t relayLegRttMs = -1) const;

	private:
		void StartDiscoveryLocked();
		void TryOpenProbe6Locked(uint64_t nowUs);
		void StopChosenAdapterProbeUnlocked() noexcept;
		void MaybeStartChosenAdapterProbeUnlocked(bool forceRestart = false);

		mutable std::mutex m_mtx;
		bool m_initialized = false;
		NatTraversalConfig m_cfg{};
		bool m_isLoopback = true;
		bool m_natActive = false;
		bool m_bootDiscoveryStarted = false;
		uint16_t m_mappedPort = 0u;

		wiiunet::NatPortMapper m_mapper;
		wiiunet::AsyncIpv6Discovery m_ipv6Discovery;
		wiiunet::Ipv6ProbeClient m_probe6;

		bool m_explicitProbe6 = false;
		std::string m_effectiveProbe6Host;
		std::string m_autoProbe6FallbackHost;
		bool m_autoProbe6TriedFallback = false;
		uint16_t m_effectiveProbe6Port = 0u;
		uint16_t m_preferredProbe6LocalPort = 0u;
		uint64_t m_probe6ClientId = 0u;
		bool m_probe6Skipped = true;
		bool m_autoProbe6Pending = false;
		bool m_probe6ServerCfProxy = false;
		bool m_probe6ServerLoopback = false;
		uint16_t m_lastProbe6BoundPort = 0u;
		std::string m_lastProbe6BindHost;
		wiiunet::Ipv6Endpoint m_localIpv6{};
		bool m_ipv6PortReleasedForMatch = false;
		uint64_t m_lastProbe6TxUs = 0u;
		ConnectFailureTracker m_connectFailures;

		// ChosenAdapter (#1096) background reachability probe state.
		std::string m_chosenNetworkCidr;
		std::string m_chosenAdapterIpv4;
		std::optional<wiiunet::NetworkAdapterInfo> m_activeChosenAdapter;
		std::optional<bool> m_chosenAdapterReaches;
		std::string m_chosenAdapterProbedHost;
		uint16_t m_chosenAdapterProbedPort = 0u;
		uint64_t m_chosenAdapterAskedMs = 0u;
		uint64_t m_chosenAdapterProbeGen = 0u;
		bool m_chosenAdapterProbing = false;
		std::atomic<bool> m_chosenAdapterCancel{ false };
		std::thread m_chosenAdapterThread;
	};

	NatTraversalManager& GlobalNatTraversal() noexcept;
} // namespace ForGloryOnline::CoreBackend::NatTraversal
