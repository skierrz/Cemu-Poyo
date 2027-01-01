#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"
#include "Cafe/Online/ForGlory/CoreBackendInternal.h"

#include "wiiunet/udp_socket.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

namespace ForGloryOnline::CoreBackend::NatTraversal
{
	namespace
	{
		std::string TrimAsciiCopy(std::string_view raw)
		{
			size_t b = 0u;
			size_t e = raw.size();
			while (b < e && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r' || raw[b] == '\n'))
				++b;
			while (e > b && (raw[e - 1u] == ' ' || raw[e - 1u] == '\t' || raw[e - 1u] == '\r' || raw[e - 1u] == '\n'))
				--e;
			return std::string(raw.substr(b, e - b));
		}

		std::string ToLowerAsciiCopy(std::string_view raw)
		{
			std::string out = TrimAsciiCopy(raw);
			for (char& c : out)
			{
				if (c >= 'A' && c <= 'Z')
					c = static_cast<char>(c - 'A' + 'a');
			}
			return out;
		}

		bool LookupEnvString(const char* name, std::string& out) noexcept
		{
			out.clear();
			if (!name || !name[0])
				return false;
#if defined(_WIN32)
			char* raw = nullptr;
			size_t len = 0u;
			if (_dupenv_s(&raw, &len, name) != 0 || !raw)
				return false;
			out.assign(raw);
			std::free(raw);
			return !out.empty();
#else
			const char* raw = std::getenv(name);
			if (!raw || !raw[0])
				return false;
			out.assign(raw);
			return true;
#endif
		}

		bool EnvFlagTruthy(const char* name) noexcept
		{
			std::string val;
			if (!LookupEnvString(name, val))
				return false;
			const std::string lower = ToLowerAsciiCopy(val);
			return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
		}

		bool LookupEnv4GloryString(const char* suffix, std::string& out) noexcept
		{
			if (!suffix || !suffix[0])
				return false;
			const std::string k1 = std::string("FORGLORY_") + suffix;
			if (LookupEnvString(k1.c_str(), out))
				return true;
			const std::string k2 = std::string("FOURGLORY_") + suffix;
			if (LookupEnvString(k2.c_str(), out))
				return true;
			const std::string k3 = std::string("SM4SHNET_") + suffix;
			if (LookupEnvString(k3.c_str(), out))
				return true;
			return false;
		}

		bool IsReservedInvalidTestHost(std::string_view rawHost) noexcept
		{
			const std::string s = ToLowerAsciiCopy(rawHost);
			return s == "invalid" || (s.size() > 8u && s.compare(s.size() - 8u, 8u, ".invalid") == 0);
		}

		bool Ipv6BytesNonZero(const std::array<uint8_t, 16>& a) noexcept
		{
			for (uint8_t b : a)
			{
				if (b != 0u)
					return true;
			}
			return false;
		}

		bool MergeNatStatusPreferMapped(const wiiunet::NatMappingStatus& primary,
		                                const wiiunet::NatMappingStatus* secondary,
		                                wiiunet::NatMappingStatus& out) noexcept
		{
			if (!secondary)
			{
				out = primary;
				return true;
			}
			if (primary.mapped)
			{
				out = primary;
				return true;
			}
			if (secondary->mapped)
			{
				out = *secondary;
				return true;
			}
			if (primary.router_has_no_ipv4 || primary.igd_found)
			{
				out = primary;
				return true;
			}
			if (secondary->router_has_no_ipv4 || secondary->igd_found || secondary->discovery_done)
			{
				out = *secondary;
				return true;
			}
			out = primary;
			return true;
		}

		wiiunet::RelayPeerTarget& FindOrAddRelayPeerTarget(std::vector<wiiunet::RelayPeerTarget>& targets, int slot)
		{
			for (auto& t : targets)
			{
				if (t.slot == slot)
					return t;
			}
			wiiunet::RelayPeerTarget added{};
			added.slot = slot;
			targets.push_back(std::move(added));
			return targets.back();
		}
	} // namespace

	bool IsLoopbackHostString(std::string_view rawHost) noexcept
	{
		std::string s = ToLowerAsciiCopy(rawHost);
		if (s.size() >= 2u && s.front() == '[' && s.back() == ']')
			s = s.substr(1u, s.size() - 2u);
		if (s.empty())
			return false;
		if (s == "localhost" || s == "::1" || s == "0:0:0:0:0:0:0:1")
			return true;
		if (s.size() > 10u && s.compare(s.size() - 10u, 10u, ".localhost") == 0)
			return true;
		if (wiiunet::is_loopback_host(s))
			return true;
		in_addr v4{};
		if (::inet_pton(AF_INET, s.c_str(), &v4) == 1)
			return wiiunet::is_loopback_ipv4_addr(v4.s_addr);
		in6_addr v6{};
		if (::inet_pton(AF_INET6, s.c_str(), &v6) == 1)
		{
			if (IN6_IS_ADDR_LOOPBACK(&v6) != 0)
				return true;
			const auto* b = reinterpret_cast<const uint8_t*>(&v6);
			bool ipv4Mapped = true;
			for (int i = 0; i < 10; ++i)
			{
				if (b[i] != 0u)
				{
					ipv4Mapped = false;
					break;
				}
			}
			if (ipv4Mapped && b[10] == 0xFFu && b[11] == 0xFFu && b[12] == 127u)
				return true;
		}
		return false;
	}

	bool IsIpv4LiteralHost(std::string_view rawHost) noexcept
	{
		const std::string s = TrimAsciiCopy(rawHost);
		if (s.empty())
			return false;
		in_addr a{};
		return ::inet_pton(AF_INET, s.c_str(), &a) == 1;
	}

	bool IsNatTraversalEnvDisabled() noexcept
	{
		return wiiunet::nat_traversal_env_disabled() ||
		       EnvFlagTruthy("FORGLORY_DISABLE_NAT_TRAVERSAL") ||
		       EnvFlagTruthy("FOURGLORY_DISABLE_NAT_TRAVERSAL") ||
		       EnvFlagTruthy("FORGLORY_LOOPBACK_BIND") ||
		       EnvFlagTruthy("FOURGLORY_LOOPBACK_BIND") ||
		       EnvFlagTruthy("SM4SHNET_LOOPBACK_BIND");
	}

	bool ShouldEnableNatTraversalForHost(std::string_view mmHost,
	                                     uint32_t targetIpv4Be,
	                                     bool relayOnly,
	                                     bool explicitEnable) noexcept
	{
		if (!explicitEnable || relayOnly || IsNatTraversalEnvDisabled())
			return false;
		if (mmHost.empty() || IsLoopbackHostString(mmHost) || IsReservedInvalidTestHost(mmHost))
			return false;
		if (targetIpv4Be != 0u)
			return wiiunet::should_enable_nat_traversal(targetIpv4Be, relayOnly, explicitEnable);
		return true;
	}

	DsLiteDetectionResult EvaluateDsLiteCarrierPortChange(const DsLiteDetectionInput& in) noexcept
	{
		DsLiteDetectionResult res{};
		if (in.relayOnly || in.isLoopback)
			return res;

		res.routerHasNoIpv4 = in.natStatus.router_has_no_ipv4;
		res.routerExternalIpPrivate = in.natStatus.external_ip_is_private;

		if (!in.natStatus.external_ip.empty())
		{
			in_addr routerExt{};
			if (::inet_pton(AF_INET, in.natStatus.external_ip.c_str(), &routerExt) == 1)
			{
				if (wiiunet::is_private_ipv4_addr(routerExt.s_addr))
					res.routerExternalIpPrivate = true;
				if (in.mmObservedIpv4Be != 0u &&
				    wiiunet::detect_double_nat(routerExt.s_addr, in.mmObservedIpv4Be))
				{
					res.doubleNatDetected = true;
				}
			}
		}

		const uint16_t expectedPort =
			(in.natStatus.mapped && in.natStatus.external_port != 0u)
				? in.natStatus.external_port
				: in.localUdpPort;
		res.observedPortChanged =
			(in.mmObservedPort != 0u && expectedPort != 0u && in.mmObservedPort != expectedPort);

		// Strict BrawlOnline #800 DS-Lite AFTR gate: ONLY when port mapping is NOT active
		// and the IGD confirmed router_has_no_ipv4 (DS-Lite / IPv6-only WAN). Never trigger
		// on generic double-NAT / private WAN IPv4, which would hold both peers silent 1000ms.
		res.carrierChangedPortDslite =
			!in.natStatus.mapped && res.routerHasNoIpv4 && res.observedPortChanged;
		return res;
	}

	std::string FormatProbe6ClientToken(uint64_t clientId)
	{
		if (clientId == 0u)
			return {};
		char buf[32]{};
		std::snprintf(buf, sizeof(buf), "cid_%016llx", static_cast<unsigned long long>(clientId));
		return std::string(buf);
	}

	std::string ResolveDefaultProbe6Host(std::string_view mmHost)
	{
		const std::string trimmed = TrimAsciiCopy(mmHost);
		if (trimmed.empty())
			return {};
		if (ToLowerAsciiCopy(trimmed) == "mm.4glory.gg")
			return "mm6.4glory.gg";
		return trimmed;
	}

	bool ChosenNetplayNetwork::Contains(uint32_t ipv4Be) const noexcept
	{
		if (maskHost == 0u || ipv4Be == 0u || isHomeAdapter)
			return false;
		const uint32_t ipHost = ntohl(ipv4Be);
		return (ipHost & maskHost) == networkHost;
	}

	ChosenNetplayNetwork ParseNetplayNetworkCidr(std::string_view rawCidr,
	                                             uint32_t internetLocalIpv4Be) noexcept
	{
		ChosenNetplayNetwork out{};
		const std::string trimmed = TrimAsciiCopy(rawCidr);
		if (trimmed.empty())
			return out;
		const size_t slash = trimmed.find('/');
		const std::string ipStr = (slash == std::string::npos) ? trimmed : TrimAsciiCopy(trimmed.substr(0u, slash));
		in_addr addr{};
		if (ipStr.empty() || ::inet_pton(AF_INET, ipStr.c_str(), &addr) != 1)
			return out;
		out.address = ipStr;
		out.addressBe = addr.s_addr;
		if (slash == std::string::npos)
			return out;
		const std::string prefixStr = TrimAsciiCopy(trimmed.substr(slash + 1u));
		if (prefixStr.empty() || prefixStr.size() > 2u)
			return out;
		for (char c : prefixStr)
		{
			if (c < '0' || c > '9')
				return out;
		}
		int prefix = std::atoi(prefixStr.c_str());
		const uint32_t ipHost = ntohl(addr.s_addr);
		// Tailscale's adapter reports a /32 inside 100.64.0.0/10; widen to /10 so all Tailscale peers match.
		if (prefix == 32 && (ipHost & 0xFFC00000u) == 0x64400000u)
			prefix = 10;
		if (prefix < 8 || prefix > 30)
			return out;
		// BrawlOnline #133 home-adapter guard: if the chosen adapter is the internet-facing home LAN,
		// behave identically to Automatic so non-VPN peers never bypass cross-LAN leak checks.
		if (internetLocalIpv4Be != 0u && out.addressBe == internetLocalIpv4Be)
		{
			out.isHomeAdapter = true;
			return out;
		}
		out.maskHost = ~uint32_t{ 0u } << (32 - prefix);
		out.networkHost = ipHost & out.maskHost;
		return out;
	}

	bool PortChangedOnTheWay(std::string_view seenAddrPort, std::string_view ownAddrPort) noexcept
	{
		const size_t seen = seenAddrPort.rfind(':');
		const size_t own = ownAddrPort.rfind(':');
		return seen != std::string_view::npos && own != std::string_view::npos &&
		       seenAddrPort.substr(seen) != ownAddrPort.substr(own);
	}

	bool LetsPeerSendFirst(std::string_view matchId,
	                       const ConnectOrderEndpoint& self,
	                       const ConnectOrderEndpoint& peer,
	                       uint32_t consecutiveFailures) noexcept
	{
		if (consecutiveFailures == 0u)
			return false;
		// First the peer whose port was kept holds back: the other peer's port changes
		// in a carrier NAT past its home router, which a low-TTL opener does not reach.
		const bool selfChanged = self.PortChangedOnTheWay();
		const bool peerChanged = peer.PortChangedOnTheWay();
		const bool selfFirst = (selfChanged != peerChanged)
			? !selfChanged
			: (self.peerKey < peer.peerKey);
		if (consecutiveFailures == 1u)
			return selfFirst;
		if (consecutiveFailures == 2u)
			return !selfFirst;
		uint32_t h = 2166136261u; // FNV-1a 32-bit
		for (const char c : matchId)
		{
			h ^= static_cast<uint8_t>(c);
			h *= 16777619u;
		}
		return (((h >> 16u) & 1u) != 0u) == selfFirst;
	}

	uint32_t ConnectFailureTracker::ConsecutiveFailures(std::string_view peerKey) const
	{
		if (peerKey.empty())
			return 0u;
		std::lock_guard lk(m_mtx);
		const auto it = m_failures.find(std::string(peerKey));
		return (it != m_failures.end()) ? it->second : 0u;
	}

	void ConnectFailureTracker::NoteOutcome(std::string_view peerKey, bool directConnected)
	{
		if (peerKey.empty())
			return;
		std::lock_guard lk(m_mtx);
		const std::string key(peerKey);
		if (directConnected)
		{
			m_failures.erase(key);
			return;
		}
		auto it = m_failures.find(key);
		if (it != m_failures.end())
		{
			if (it->second < UINT32_MAX)
				++it->second;
			return;
		}
		if (m_failures.size() >= kMaxTrackedPeers)
			m_failures.erase(m_failures.begin());
		m_failures.emplace(key, 1u);
	}

	void ConnectFailureTracker::Clear()
	{
		std::lock_guard lk(m_mtx);
		m_failures.clear();
	}

	size_t ConnectFailureTracker::Size() const
	{
		std::lock_guard lk(m_mtx);
		return m_failures.size();
	}

	uint32_t ComputePreMatchRttWaitMs(uint16_t activeRelayRttMs) noexcept
	{
		if (activeRelayRttMs == 0xFFFFu || activeRelayRttMs == 0u)
			return 600u;
		const uint32_t est = static_cast<uint32_t>(activeRelayRttMs) * 2u + 250u;
		return std::clamp<uint32_t>(est, 600u, 900u);
	}

	int32_t ResolveRouteRttMs(wiiunet::RelayRouteKind route,
	                          uint16_t peerDirectRttMs,
	                          uint16_t peerRelayedRttMs,
	                          float fallbackRttMs) noexcept
	{
		if (route == wiiunet::RelayRouteKind::kDirectP2P ||
		    route == wiiunet::RelayRouteKind::kDirectIPv6)
		{
			if (peerDirectRttMs != 0xFFFFu)
				return static_cast<int32_t>(peerDirectRttMs);
		}
		else if (route == wiiunet::RelayRouteKind::kRegionalRelay)
		{
			// Strictly 2-leg peer relayed RTT; NEVER report 1-leg ActiveRelayRttMs() as peer rtt=.
			if (peerRelayedRttMs != 0xFFFFu)
				return static_cast<int32_t>(peerRelayedRttMs);
		}
		if (fallbackRttMs > 0.0f && std::isfinite(fallbackRttMs))
		{
			const double rounded = std::round(static_cast<double>(fallbackRttMs));
			if (rounded >= 0.0 && rounded <= 65534.0)
				return static_cast<int32_t>(rounded);
		}
		return -1;
	}

	int32_t ResolveRouteRelayLegMs(wiiunet::RelayRouteKind route,
	                               uint16_t activeRelayRttMs) noexcept
	{
		if (route != wiiunet::RelayRouteKind::kRegionalRelay || activeRelayRttMs == 0xFFFFu)
			return -1;
		return static_cast<int32_t>(activeRelayRttMs);
	}

	const char* RelayRouteKindTag(wiiunet::RelayRouteKind route) noexcept
	{
		switch (route)
		{
		case wiiunet::RelayRouteKind::kDirectP2P:
			return "direct-v4";
		case wiiunet::RelayRouteKind::kDirectIPv6:
			return "direct-v6";
		case wiiunet::RelayRouteKind::kRegionalRelay:
			return "relay";
		case wiiunet::RelayRouteKind::kUnconnected:
		default:
			return "unconnected";
		}
	}

	std::string FormatRouteDiagnosticLog(const RouteDiagnosticSnapshot& snap)
	{
		const char* routeTag = RelayRouteKindTag(snap.route);
		const std::string rttStr = (snap.rttMs >= 0) ? (std::to_string(snap.rttMs) + "ms") : std::string("na");

		const char* upnpTag = "none";
		const char* natpmpTag = "none";
		if (snap.natSkipped)
		{
			upnpTag = "skip";
			natpmpTag = "skip";
		}
		else if (!snap.natStatus.discovery_done)
		{
			upnpTag = "pending";
			natpmpTag = "pending";
		}
		else
		{
			if (snap.natStatus.mapped && snap.natStatus.method == wiiunet::NatMappingMethod::kUpnpIgd)
				upnpTag = "ok";
			else if (snap.natStatus.router_has_no_ipv4)
				upnpTag = "no-v4";
			else if (snap.natStatus.igd_found)
				upnpTag = "fail";
			else
				upnpTag = "none";

			if (snap.natStatus.mapped && snap.natStatus.method == wiiunet::NatMappingMethod::kNatPmp)
				natpmpTag = "ok";
			else if (snap.natStatus.mapped && snap.natStatus.method == wiiunet::NatMappingMethod::kPcp)
				natpmpTag = "pcp";
			else
				natpmpTag = "none";
		}

		const char* ipv6Tag = "none";
		if (snap.ipv6Skipped)
			ipv6Tag = "skip";
		else if (snap.ipv6Ready)
			ipv6Tag = "ok";
		else if (snap.ipv6CloudflareProxy)
			ipv6Tag = "cf-proxy";
		else if (snap.ipv6Pending)
			ipv6Tag = "pending";

		std::string line;
		line.reserve(144u);
		line += "[4GloryNet] route=";
		line += routeTag;
		line += " rtt=";
		line += rttStr;
		if (snap.route == wiiunet::RelayRouteKind::kRegionalRelay && snap.relayLegRttMs >= 0)
		{
			line += " relay_leg=";
			line += std::to_string(snap.relayLegRttMs);
			line += "ms";
		}
		line += " upnp=";
		line += upnpTag;
		line += " natpmp=";
		line += natpmpTag;
		line += " ipv6=";
		line += ipv6Tag;
		line += " dslite=";
		line += snap.dslite ? "1" : "0";
		line += " peer_v6=";
		line += snap.peerHasIpv6 ? "1" : "0";
		line += " v4_cand=";
		line += snap.peerHasIpv4Cand ? "1" : "0";
		if (snap.switched)
			line += " switched=1";
		return line;
	}

	void RouteLogTracker::Reset() noexcept
	{
		m_lastLogged.store(static_cast<uint8_t>(wiiunet::RelayRouteKind::kUnconnected), std::memory_order_release);
	}

	bool RouteLogTracker::ShouldLogTransition(wiiunet::RelayRouteKind route,
	                                          bool& outSwitched,
	                                          wiiunet::RelayRouteKind* outPrevRoute) noexcept
	{
		outSwitched = false;
		if (outPrevRoute)
			*outPrevRoute = wiiunet::RelayRouteKind::kUnconnected;
		if (route == wiiunet::RelayRouteKind::kUnconnected)
			return false;
		const uint8_t nextVal = static_cast<uint8_t>(route);
		uint8_t prevVal = m_lastLogged.load(std::memory_order_acquire);
		while (prevVal != nextVal)
		{
			if (m_lastLogged.compare_exchange_weak(prevVal, nextVal, std::memory_order_acq_rel, std::memory_order_acquire))
			{
				outSwitched = (prevVal != static_cast<uint8_t>(wiiunet::RelayRouteKind::kUnconnected));
				if (outPrevRoute)
					*outPrevRoute = static_cast<wiiunet::RelayRouteKind>(prevVal);
				return true;
			}
		}
		return false;
	}

	wiiunet::RelayRouteKind RouteLogTracker::LastLoggedRoute() const noexcept
	{
		return static_cast<wiiunet::RelayRouteKind>(m_lastLogged.load(std::memory_order_acquire));
	}

	bool ShouldEnablePortBlockForPeer(const ConnectOrderEndpoint& peer,
	                                  uint32_t peerExtIpv4Be,
	                                  uint32_t selfExtIpv4Be,
	                                  bool dslite,
	                                  bool relayOnly,
	                                  bool envDisabled) noexcept
	{
		if (relayOnly || dslite || envDisabled)
			return false;
		if (!peer.PortChangedOnTheWay())
			return false;
		if (peerExtIpv4Be == 0u ||
		    !wiiunet::is_valid_unicast_ipv4_addr(peerExtIpv4Be) ||
		    wiiunet::is_loopback_ipv4_addr(peerExtIpv4Be) ||
		    wiiunet::is_rfc1918_lan_ipv4_addr(peerExtIpv4Be))
		{
			return false;
		}
		if (selfExtIpv4Be != 0u && selfExtIpv4Be == peerExtIpv4Be)
			return false;
		return true;
	}

	bool ShouldSendPreCloseTtl2Opener(uint32_t peerExtIpv4Be,
	                                  uint32_t selfExtIpv4Be,
	                                  bool dslite,
	                                  bool holdPeerFirstV4,
	                                  bool relayOnly,
	                                  bool envDisabled) noexcept
	{
		if (relayOnly || dslite || holdPeerFirstV4 || envDisabled)
			return false;
		if (peerExtIpv4Be == 0u ||
		    !wiiunet::is_valid_unicast_ipv4_addr(peerExtIpv4Be) ||
		    wiiunet::is_loopback_ipv4_addr(peerExtIpv4Be) ||
		    wiiunet::is_rfc1918_lan_ipv4_addr(peerExtIpv4Be))
		{
			return false;
		}
		if (selfExtIpv4Be != 0u && selfExtIpv4Be == peerExtIpv4Be)
			return false;
		return true;
	}

	bool ShouldPreserveRoomUdpPortOnMatchEnd(bool keepRoom,
	                                         uint16_t prevSharedPort,
	                                         bool lastMatchSucceededOnDirect) noexcept
	{
		return keepRoom && prevSharedPort != 0u && lastMatchSucceededOnDirect;
	}

	bool IsDefaultRouteUsingAdapterIpv4(uint32_t dstIpv4Be, uint32_t adapterIpv4Be) noexcept
	{
		if (dstIpv4Be == 0u || adapterIpv4Be == 0u)
			return false;
		wiiunet::udp::ensure_wsa();
		wiiunet::udp::UdpSock sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (sock == wiiunet::udp::kBadSock)
			return false;
		sockaddr_in dst{};
		dst.sin_family = AF_INET;
		dst.sin_addr.s_addr = dstIpv4Be;
		dst.sin_port = htons(43113u);
		uint32_t localBe = 0u;
		if (::connect(sock, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0)
		{
			sockaddr_in local{};
			wiiunet::udp::SockLen slen = static_cast<wiiunet::udp::SockLen>(sizeof(local));
			if (::getsockname(sock, reinterpret_cast<sockaddr*>(&local), &slen) == 0 &&
			    local.sin_family == AF_INET)
			{
				localBe = local.sin_addr.s_addr;
			}
		}
		wiiunet::udp::close_sock(sock);
		return localBe != 0u && localBe == adapterIpv4Be;
	}

	bool ProbeAdapterReachesServer(const wiiunet::NetworkAdapterInfo& adapter,
	                               std::string_view host,
	                               uint16_t port,
	                               uint32_t timeoutMs,
	                               const std::atomic<bool>& cancelFlag,
	                               bool allowLoopbackForTest) noexcept
	{
		if (host.empty() || port == 0u || timeoutMs == 0u || cancelFlag.load(std::memory_order_acquire))
			return false;
		std::string hostStr = TrimAsciiCopy(host);
		if (hostStr.size() >= 2u && hostStr.front() == '[' && hostStr.back() == ']')
			hostStr = hostStr.substr(1u, hostStr.size() - 2u);
		if (hostStr.empty())
			return false;

		wiiunet::udp::ensure_wsa();
		sockaddr_in dst{};
		dst.sin_family = AF_INET;
		dst.sin_port = htons(port);
		bool resolved = false;
		if (wiiunet::udp::is_localhost_name(hostStr))
		{
			dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			resolved = true;
		}
		else if (::inet_pton(AF_INET, hostStr.c_str(), &dst.sin_addr) == 1)
		{
			resolved = true;
		}
		else
		{
			addrinfo hints{};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_DGRAM;
			hints.ai_protocol = IPPROTO_UDP;
			addrinfo* res = nullptr;
			if (::getaddrinfo(hostStr.c_str(), nullptr, &hints, &res) == 0 && res)
			{
				if (res->ai_family == AF_INET && res->ai_addr && res->ai_addrlen >= sizeof(sockaddr_in))
				{
					dst.sin_addr = reinterpret_cast<const sockaddr_in*>(res->ai_addr)->sin_addr;
					resolved = true;
				}
				::freeaddrinfo(res);
			}
		}
		if (!resolved)
			return false;
		if (!allowLoopbackForTest && wiiunet::is_loopback_ipv4_addr(dst.sin_addr.s_addr))
			return false;
		if (cancelFlag.load(std::memory_order_acquire))
			return false;

		wiiunet::udp::UdpSock sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (sock == wiiunet::udp::kBadSock)
			return false;
		wiiunet::udp::set_nonblocking(sock);
		wiiunet::udp::disable_connreset(sock);
		wiiunet::udp::disable_sigpipe(sock);

		if (!(allowLoopbackForTest && adapter.if_index == 0u))
		{
			if (!wiiunet::apply_chosen_adapter(sock, adapter, /*ipv6=*/false))
			{
				wiiunet::udp::close_sock(sock);
				return false;
			}
		}

		sockaddr_in bindAddr{};
		bindAddr.sin_family = AF_INET;
		bindAddr.sin_addr.s_addr = htonl(allowLoopbackForTest && wiiunet::is_loopback_ipv4_addr(dst.sin_addr.s_addr)
			? INADDR_LOOPBACK
			: INADDR_ANY);
		bindAddr.sin_port = 0;
		if (::bind(sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) != 0)
		{
			wiiunet::udp::close_sock(sock);
			return false;
		}

		const uint64_t startUs = wiiunet::udp::steady_now_us();
		const uint64_t deadlineUs = startUs + static_cast<uint64_t>(timeoutMs) * 1000ull;
		const uint32_t probeId = static_cast<uint32_t>((startUs ^ (startUs >> 32)) | 1u);
		uint64_t lastTxUs = 0u;
		std::vector<uint8_t> txBuf;
		std::array<uint8_t, 512> rxBuf{};
		bool reached = false;

		while (!cancelFlag.load(std::memory_order_acquire))
		{
			const uint64_t nowUs = wiiunet::udp::steady_now_us();
			if (nowUs >= deadlineUs)
				break;
			if (lastTxUs == 0u || (nowUs >= lastTxUs && (nowUs - lastTxUs) >= 500'000ull))
			{
				wiiunet::RelayPacket ping{};
				ping.type = wiiunet::RelayMsgType::kProbePing;
				ping.probe_id = probeId;
				ping.client_send_us = nowUs;
				if (wiiunet::encode_relay_packet(ping, txBuf))
				{
					(void)::sendto(
						sock,
						reinterpret_cast<const char*>(txBuf.data()),
						static_cast<int>(txBuf.size()),
						wiiunet::udp::kSendNoSigPipeFlags,
						reinterpret_cast<const sockaddr*>(&dst),
						static_cast<wiiunet::udp::SockLen>(sizeof(dst)));
				}
				lastTxUs = nowUs;
			}

			const uint64_t remUs = (deadlineUs > nowUs) ? (deadlineUs - nowUs) : 0u;
			const int waitMs = static_cast<int>(std::min<uint64_t>(50ull, (remUs + 999ull) / 1000ull));
			fd_set rfds;
			FD_ZERO(&rfds);
			FD_SET(sock, &rfds);
			timeval tv{};
			tv.tv_sec = std::max(1, waitMs) / 1000;
			tv.tv_usec = (std::max(1, waitMs) % 1000) * 1000;
#if defined(_WIN32)
			const int ready = ::select(0, &rfds, nullptr, nullptr, &tv);
#else
			const int ready = ::select(sock + 1, &rfds, nullptr, nullptr, &tv);
#endif
			if (ready > 0 && FD_ISSET(sock, &rfds))
			{
				for (int i = 0; i < 8; ++i)
				{
					sockaddr_storage from{};
					wiiunet::udp::SockLen fromLen = static_cast<wiiunet::udp::SockLen>(sizeof(from));
					const int n = ::recvfrom(
						sock,
						reinterpret_cast<char*>(rxBuf.data()),
						static_cast<int>(rxBuf.size()),
						0,
						reinterpret_cast<sockaddr*>(&from),
						&fromLen);
					if (n <= 0)
						break;
					if (from.ss_family != AF_INET ||
					    fromLen < static_cast<wiiunet::udp::SockLen>(sizeof(sockaddr_in)))
					{
						continue;
					}
					const auto& fromIn = *reinterpret_cast<const sockaddr_in*>(&from);
					if (fromIn.sin_addr.s_addr != dst.sin_addr.s_addr || fromIn.sin_port != dst.sin_port)
						continue;
					wiiunet::RelayPacket pong{};
					if (wiiunet::decode_relay_packet(rxBuf.data(), static_cast<size_t>(n), pong) &&
					    pong.type == wiiunet::RelayMsgType::kProbePong &&
					    pong.probe_id == probeId)
					{
						reached = true;
						break;
					}
				}
				if (reached)
					break;
			}
		}

		wiiunet::udp::close_sock(sock);
		return reached;
	}

	const char* PortCheckResultName(PortCheckResult result) noexcept
	{
		switch (result)
		{
		case PortCheckResult::Open:    return "open";
		case PortCheckResult::Closed:  return "closed";
		case PortCheckResult::InUse:   return "inUse";
		case PortCheckResult::Unknown: return "unknown";
		}
		return "unknown";
	}

	uint16_t NormalizeManualPort(int64_t rawPort) noexcept
	{
		if (rawPort >= static_cast<int64_t>(kManualPortMin) &&
		    rawPort <= static_cast<int64_t>(kManualPortMax))
		{
			return static_cast<uint16_t>(rawPort);
		}
		return 0u;
	}

	uint16_t ParseManualPort(std::string_view raw) noexcept
	{
		const std::string s = TrimAsciiCopy(raw);
		if (s.empty() || s.size() > 5u)
			return 0u;
		for (char c : s)
		{
			if (c < '0' || c > '9')
				return 0u;
		}
		char* end = nullptr;
		const long long val = std::strtoll(s.c_str(), &end, 10);
		if (end != s.c_str() + s.size())
			return 0u;
		return NormalizeManualPort(static_cast<int64_t>(val));
	}

	uint16_t ResolveManualPortFromEnv() noexcept
	{
		static constexpr const char* kKeys[] = {
			"FORGLORY_MANUAL_PORT",
			"FOURGLORY_MANUAL_PORT",
			"SM4SHNET_MANUAL_PORT",
		};
		std::string val;
		for (const char* key : kKeys)
		{
			if (LookupEnvString(key, val))
				return ParseManualPort(val);
		}
		return 0u;
	}

	bool IsLocalUdpPortAvailable(std::string_view bindHost,
	                             uint16_t port,
	                             int* outOsError) noexcept
	{
		if (outOsError)
			*outOsError = 0;
		if (port < kManualPortMin)
			return false;
		wiiunet::udp::ensure_wsa();

		std::string host = TrimAsciiCopy(bindHost);
		if (host.size() >= 2u && host.front() == '[' && host.back() == ']')
			host = host.substr(1u, host.size() - 2u);

		in6_addr v6Addr{};
		const bool isV6 = !host.empty() && (::inet_pton(AF_INET6, host.c_str(), &v6Addr) == 1);
		wiiunet::udp::UdpSock s = ::socket(isV6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (s == wiiunet::udp::kBadSock)
		{
			if (outOsError)
			{
#if defined(_WIN32)
				*outOsError = ::WSAGetLastError();
#else
				*outOsError = errno;
#endif
			}
			return false;
		}
#if defined(_WIN32)
		const BOOL excl = TRUE;
		(void)::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
			reinterpret_cast<const char*>(&excl), sizeof(excl));
#endif
		int rc = -1;
		if (isV6)
		{
			const int one = 1;
			(void)::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY,
				reinterpret_cast<const char*>(&one), sizeof(one));
			sockaddr_in6 sa6{};
			sa6.sin6_family = AF_INET6;
			sa6.sin6_addr = v6Addr;
			sa6.sin6_port = htons(port);
			rc = ::bind(s, reinterpret_cast<const sockaddr*>(&sa6), sizeof(sa6));
		}
		else
		{
			sockaddr_in sa4{};
			sa4.sin_family = AF_INET;
			sa4.sin_port = htons(port);
			if (host.empty() || host == "0.0.0.0")
				sa4.sin_addr.s_addr = htonl(INADDR_ANY);
			else if (wiiunet::udp::is_localhost_name(host))
				sa4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			else if (::inet_pton(AF_INET, host.c_str(), &sa4.sin_addr) != 1)
				sa4.sin_addr.s_addr = htonl(INADDR_ANY);
			rc = ::bind(s, reinterpret_cast<const sockaddr*>(&sa4), sizeof(sa4));
		}
		if (rc != 0 && outOsError)
		{
#if defined(_WIN32)
			*outOsError = ::WSAGetLastError();
#else
			*outOsError = errno;
#endif
		}
		wiiunet::udp::close_sock(s);
		return rc == 0;
	}

	bool IsValidPortCheckToken(std::string_view token) noexcept
	{
		if (token.size() < kPortCheckTokenMin || token.size() > kPortCheckTokenMax)
			return false;
		for (unsigned char c : token)
		{
			const bool ok = (c >= '0' && c <= '9') ||
			                (c >= 'a' && c <= 'z') ||
			                (c >= 'A' && c <= 'Z') ||
			                c == '_' || c == '-';
			if (!ok)
				return false;
		}
		return true;
	}

	bool EncodePortCheckRequest(uint16_t port, std::string_view token, std::vector<uint8_t>& out)
	{
		out.clear();
		if (port < kManualPortMin || !IsValidPortCheckToken(token))
			return false;
		out.reserve(kPortCheckRequestLen);
		out.insert(out.end(), kPortCheckMagic, kPortCheckMagic + 4u);
		out.push_back(kPortCheckVersion);
		out.push_back(static_cast<uint8_t>((port >> 8) & 0xFFu));
		out.push_back(static_cast<uint8_t>(port & 0xFFu));
		out.push_back(static_cast<uint8_t>(token.size()));
		for (char c : token)
			out.push_back(static_cast<uint8_t>(c));
		if (out.size() < kPortCheckRequestLen)
			out.resize(kPortCheckRequestLen, 0u);
		return true;
	}

	bool ParsePortCheckRequest(const uint8_t* data, size_t len, uint16_t& outPort, std::string& outToken)
	{
		outPort = 0u;
		outToken.clear();
		if (!data || len < kPortCheckRequestLen)
			return false;
		if (std::memcmp(data, kPortCheckMagic, 4u) != 0 || data[4] != kPortCheckVersion)
			return false;
		const uint16_t port = static_cast<uint16_t>((static_cast<uint16_t>(data[5]) << 8) | data[6]);
		if (port < kManualPortMin)
			return false;
		const size_t tokLen = static_cast<size_t>(data[7]);
		if (tokLen < kPortCheckTokenMin || tokLen > kPortCheckTokenMax || 8u + tokLen > len)
			return false;
		const std::string_view tok(reinterpret_cast<const char*>(data + 8u), tokLen);
		if (!IsValidPortCheckToken(tok))
			return false;
		outPort = port;
		outToken.assign(tok);
		return true;
	}

	std::vector<uint8_t> BuildPortCheckAnswer(std::string_view token)
	{
		const size_t take = std::min<size_t>(token.size(), kPortCheckAnswerTokenLen);
		std::vector<uint8_t> out;
		out.reserve(5u + take);
		out.insert(out.end(), kPortCheckMagic, kPortCheckMagic + 4u);
		out.push_back(kPortCheckAnswerKind);
		for (size_t i = 0u; i < take; ++i)
			out.push_back(static_cast<uint8_t>(token[i]));
		return out;
	}

	std::vector<uint8_t> BuildPortCheckProbe(std::string_view token)
	{
		const size_t take = std::min<size_t>(token.size(), kPortCheckTokenMax);
		std::vector<uint8_t> out;
		out.reserve(5u + take);
		out.insert(out.end(), kPortCheckMagic, kPortCheckMagic + 4u);
		out.push_back(kPortCheckProbeKind);
		for (size_t i = 0u; i < take; ++i)
			out.push_back(static_cast<uint8_t>(token[i]));
		return out;
	}

	namespace
	{
		std::string GeneratePortCheckNonceHex()
		{
			static constexpr char kHex[] = "0123456789abcdef";
			uint8_t bytes[16]{};
			try
			{
				std::random_device rd;
				for (size_t i = 0u; i < 4u; ++i)
				{
					const uint32_t v = rd();
					bytes[i * 4u + 0u] = static_cast<uint8_t>(v & 0xFFu);
					bytes[i * 4u + 1u] = static_cast<uint8_t>((v >> 8) & 0xFFu);
					bytes[i * 4u + 2u] = static_cast<uint8_t>((v >> 16) & 0xFFu);
					bytes[i * 4u + 3u] = static_cast<uint8_t>((v >> 24) & 0xFFu);
				}
			}
			catch (...)
			{
				uint64_t seed = wiiunet::udp::steady_now_us() ^ 0x9E3779B97F4A7C15ull;
				for (uint8_t& b : bytes)
				{
					seed ^= seed >> 12;
					seed ^= seed << 25;
					seed ^= seed >> 27;
					b = static_cast<uint8_t>((seed * 2685821657736338717ull) >> 56);
				}
			}
			std::string tok;
			tok.resize(32u);
			for (size_t i = 0u; i < 16u; ++i)
			{
				tok[i * 2u] = kHex[(bytes[i] >> 4) & 0xFu];
				tok[i * 2u + 1u] = kHex[bytes[i] & 0xFu];
			}
			return tok;
		}

		bool SocketHasMatchingDatagram(wiiunet::udp::UdpSock sock,
		                               const std::vector<uint8_t>& want) noexcept
		{
			if (sock == wiiunet::udp::kBadSock || want.empty())
				return false;
			uint8_t buf[256]{};
			for (int i = 0; i < 64; ++i)
			{
				sockaddr_storage from{};
				wiiunet::udp::SockLen fromLen = static_cast<wiiunet::udp::SockLen>(sizeof(from));
				const int n = ::recvfrom(
					sock,
					reinterpret_cast<char*>(buf),
					static_cast<int>(sizeof(buf)),
					0,
					reinterpret_cast<sockaddr*>(&from),
					&fromLen);
				if (n <= 0)
					return false;
				if (static_cast<size_t>(n) == want.size() &&
				    std::memcmp(buf, want.data(), want.size()) == 0)
				{
					return true;
				}
			}
			return false;
		}
	} // namespace

	PortCheckResult CheckManualPortReachability(
		uint16_t port,
		std::string_view mmHost,
		uint16_t mmPort,
		const std::atomic<bool>& cancelFlag,
		const std::optional<wiiunet::NetworkAdapterInfo>& chosenAdapter,
		uint32_t answerWaitMs,
		uint32_t probeWaitMs,
		uint32_t inUseWaitMs) noexcept
	{
		if (port < kManualPortMin || mmHost.empty() || mmPort == 0u ||
		    cancelFlag.load(std::memory_order_acquire))
		{
			return PortCheckResult::Unknown;
		}

		std::string hostStr = TrimAsciiCopy(mmHost);
		if (hostStr.size() >= 2u && hostStr.front() == '[' && hostStr.back() == ']')
			hostStr = hostStr.substr(1u, hostStr.size() - 2u);
		if (hostStr.empty())
			return PortCheckResult::Unknown;

		wiiunet::udp::ensure_wsa();
		sockaddr_storage serverAddr{};
		wiiunet::udp::SockLen serverLen = 0;
		int family = AF_INET;
		bool resolved = false;
		bool isLoopback = false;

		sockaddr_in sin4{};
		sin4.sin_family = AF_INET;
		sin4.sin_port = htons(mmPort);
		sockaddr_in6 sin6{};
		sin6.sin6_family = AF_INET6;
		sin6.sin6_port = htons(mmPort);

		if (wiiunet::udp::is_localhost_name(hostStr))
		{
			sin4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			std::memcpy(&serverAddr, &sin4, sizeof(sin4));
			serverLen = static_cast<wiiunet::udp::SockLen>(sizeof(sin4));
			family = AF_INET;
			resolved = true;
			isLoopback = true;
		}
		else if (::inet_pton(AF_INET, hostStr.c_str(), &sin4.sin_addr) == 1)
		{
			std::memcpy(&serverAddr, &sin4, sizeof(sin4));
			serverLen = static_cast<wiiunet::udp::SockLen>(sizeof(sin4));
			family = AF_INET;
			resolved = true;
			isLoopback = wiiunet::is_loopback_ipv4_addr(sin4.sin_addr.s_addr);
		}
		else if (::inet_pton(AF_INET6, hostStr.c_str(), &sin6.sin6_addr) == 1)
		{
			std::memcpy(&serverAddr, &sin6, sizeof(sin6));
			serverLen = static_cast<wiiunet::udp::SockLen>(sizeof(sin6));
			family = AF_INET6;
			resolved = true;
			isLoopback = (IN6_IS_ADDR_LOOPBACK(&sin6.sin6_addr) != 0);
		}
		else
		{
			addrinfo hints{};
			hints.ai_family = AF_UNSPEC;
			hints.ai_socktype = SOCK_DGRAM;
			hints.ai_protocol = IPPROTO_UDP;
			addrinfo* res = nullptr;
			if (::getaddrinfo(hostStr.c_str(), nullptr, &hints, &res) == 0 && res)
			{
				addrinfo* chosen = nullptr;
				for (addrinfo* p = res; p; p = p->ai_next)
				{
					if (p->ai_family == AF_INET)
					{
						chosen = p;
						break;
					}
				}
				if (!chosen)
					chosen = res;
				if (chosen->ai_addr && chosen->ai_addrlen <= sizeof(serverAddr))
				{
					std::memcpy(&serverAddr, chosen->ai_addr, chosen->ai_addrlen);
					serverLen = static_cast<wiiunet::udp::SockLen>(chosen->ai_addrlen);
					family = chosen->ai_family;
					if (family == AF_INET)
					{
						auto* p4 = reinterpret_cast<sockaddr_in*>(&serverAddr);
						p4->sin_port = htons(mmPort);
						isLoopback = wiiunet::is_loopback_ipv4_addr(p4->sin_addr.s_addr);
						resolved = true;
					}
					else if (family == AF_INET6)
					{
						auto* p6 = reinterpret_cast<sockaddr_in6*>(&serverAddr);
						p6->sin6_port = htons(mmPort);
						isLoopback = (IN6_IS_ADDR_LOOPBACK(&p6->sin6_addr) != 0);
						resolved = true;
					}
				}
				::freeaddrinfo(res);
			}
		}
		if (!resolved || cancelFlag.load(std::memory_order_acquire))
			return PortCheckResult::Unknown;

		struct ScopedSock
		{
			wiiunet::udp::UdpSock s = wiiunet::udp::kBadSock;
			~ScopedSock() noexcept
			{
				if (s != wiiunet::udp::kBadSock)
					wiiunet::udp::close_sock(s);
			}
		};

		auto openBound = [&](uint16_t bindPort, bool exclusive) -> wiiunet::udp::UdpSock {
			wiiunet::udp::UdpSock s = ::socket(family, SOCK_DGRAM, IPPROTO_UDP);
			if (s == wiiunet::udp::kBadSock)
				return wiiunet::udp::kBadSock;
			wiiunet::udp::set_nonblocking(s);
			wiiunet::udp::disable_connreset(s);
			wiiunet::udp::disable_sigpipe(s);
#if defined(_WIN32)
			if (exclusive)
			{
				const BOOL excl = TRUE;
				(void)::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
					reinterpret_cast<const char*>(&excl), sizeof(excl));
			}
#else
			(void)exclusive;
#endif
			if (family == AF_INET)
			{
				sockaddr_in b4{};
				b4.sin_family = AF_INET;
				b4.sin_addr.s_addr = htonl(isLoopback ? INADDR_LOOPBACK : INADDR_ANY);
				b4.sin_port = htons(bindPort);
				if (::bind(s, reinterpret_cast<const sockaddr*>(&b4), sizeof(b4)) != 0)
				{
					wiiunet::udp::close_sock(s);
					return wiiunet::udp::kBadSock;
				}
			}
			else
			{
				const int one = 1;
				(void)::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY,
					reinterpret_cast<const char*>(&one), sizeof(one));
				sockaddr_in6 b6{};
				b6.sin6_family = AF_INET6;
				b6.sin6_addr = isLoopback ? in6addr_loopback : in6addr_any;
				b6.sin6_port = htons(bindPort);
				if (::bind(s, reinterpret_cast<const sockaddr*>(&b6), sizeof(b6)) != 0)
				{
					wiiunet::udp::close_sock(s);
					return wiiunet::udp::kBadSock;
				}
			}
			return s;
		};

		ScopedSock forwarded;
		const uint64_t bindStartUs = wiiunet::udp::steady_now_us();
		while (true)
		{
			forwarded.s = openBound(port, /*exclusive=*/true);
			if (forwarded.s != wiiunet::udp::kBadSock)
				break;
			if (cancelFlag.load(std::memory_order_acquire))
				return PortCheckResult::Unknown;
			const uint64_t elapsedMs = (wiiunet::udp::steady_now_us() - bindStartUs) / 1000ull;
			if (elapsedMs >= static_cast<uint64_t>(inUseWaitMs))
				return PortCheckResult::InUse;
			// TIMING-CONTRACT: bounded 5ms poll while waiting up to inUseWaitMs for just-ended session to release port
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}

		ScopedSock asks;
		asks.s = openBound(0u, /*exclusive=*/false);
		if (asks.s == wiiunet::udp::kBadSock)
			return PortCheckResult::Unknown;
		if (!isLoopback && chosenAdapter.has_value())
			(void)wiiunet::apply_chosen_adapter(asks.s, *chosenAdapter, family == AF_INET6);

		const std::string token = GeneratePortCheckNonceHex();
		std::vector<uint8_t> req;
		if (!EncodePortCheckRequest(port, token, req))
			return PortCheckResult::Unknown;
		const std::vector<uint8_t> expectedProbe = BuildPortCheckProbe(token);
		const std::vector<uint8_t> expectedAnswer = BuildPortCheckAnswer(token);

		const std::array<uint64_t, 4> askAtMs{ 0ull, 250ull, 500ull, 1000ull };
		const uint64_t startUs = wiiunet::udp::steady_now_us();
		size_t asked = 0u;
		std::optional<uint64_t> answeredMs;

		while (!cancelFlag.load(std::memory_order_acquire))
		{
			const uint64_t nowMs = (wiiunet::udp::steady_now_us() - startUs) / 1000ull;
			if (asked < askAtMs.size() && nowMs >= askAtMs[asked])
			{
				++asked;
				(void)::sendto(
					asks.s,
					reinterpret_cast<const char*>(req.data()),
					static_cast<int>(req.size()),
					wiiunet::udp::kSendNoSigPipeFlags,
					reinterpret_cast<const sockaddr*>(&serverAddr),
					serverLen);
			}
			if (SocketHasMatchingDatagram(forwarded.s, expectedProbe))
				return PortCheckResult::Open;
			if (!answeredMs.has_value() && SocketHasMatchingDatagram(asks.s, expectedAnswer))
				answeredMs = nowMs;
			if (answeredMs.has_value())
			{
				if (nowMs >= *answeredMs + static_cast<uint64_t>(probeWaitMs))
					return PortCheckResult::Closed;
			}
			else if (nowMs >= static_cast<uint64_t>(answerWaitMs))
			{
				return PortCheckResult::Unknown;
			}
			// TIMING-CONTRACT: bounded 5ms non-blocking UDP poll cadence matching BrawlOnline PortCheck.cpp
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return PortCheckResult::Unknown;
	}

	NatTraversalManager::NatTraversalManager() = default;

	NatTraversalManager::~NatTraversalManager()
	{
		Shutdown();
	}

	void NatTraversalManager::Init(const NatTraversalConfig& cfg)
	{
		Shutdown();

		bool startSharedBoot = false;
		{
			std::lock_guard lk(m_mtx);
			m_cfg = cfg;
			m_cfg.mmHost = TrimAsciiCopy(cfg.mmHost);
			m_cfg.probe6Host = TrimAsciiCopy(cfg.probe6Host);
			m_preferredProbe6LocalPort = cfg.preferredProbe6LocalPort;
			m_probe6ClientId = cfg.probe6ClientId;
			m_initialized = true;

			m_isLoopback = m_cfg.mmHost.empty() || IsLoopbackHostString(m_cfg.mmHost);
			const bool isInvalidTestHost = IsReservedInvalidTestHost(m_cfg.mmHost);
			const bool envDisabled = IsNatTraversalEnvDisabled();
			m_natActive =
				m_cfg.useTestNatOverrides
					? (m_cfg.enableNatTraversal && !m_cfg.relayOnly)
					: (m_cfg.enableNatTraversal && !m_cfg.relayOnly && !m_isLoopback && !isInvalidTestHost && !envDisabled);

			m_bootDiscoveryStarted = false;
			if (m_natActive && !m_cfg.useTestNatOverrides && !m_cfg.disableSharedBootDiscovery)
			{
				m_bootDiscoveryStarted = true;
				startSharedBoot = true;
			}

			StartDiscoveryLocked();
		}

		if (startSharedBoot)
			wiiunet::NatPortMapper::shared_boot_mapper().start_boot_discovery_async();
		MaybeStartChosenAdapterProbeUnlocked(/*forceRestart=*/true);
	}

	void NatTraversalManager::UpdateEndpoint(const std::string& mmHost, uint16_t mmPort, bool relayOnly)
	{
		NatTraversalConfig nextCfg{};
		{
			std::lock_guard lk(m_mtx);
			if (!m_initialized)
			{
				nextCfg.mmHost = mmHost;
				nextCfg.mmPort = mmPort;
				nextCfg.relayOnly = relayOnly;
			}
			else
			{
				const std::string trimmed = TrimAsciiCopy(mmHost);
				if (m_cfg.mmHost == trimmed && m_cfg.mmPort == mmPort && m_cfg.relayOnly == relayOnly)
					return;
				nextCfg = m_cfg;
				nextCfg.mmHost = trimmed;
				nextCfg.mmPort = mmPort;
				nextCfg.relayOnly = relayOnly;
			}
		}
		Init(nextCfg);
	}

	void NatTraversalManager::StartDiscoveryLocked()
	{
		m_probe6.close();
		m_localIpv6 = {};
		m_lastProbe6BoundPort = 0u;
		m_lastProbe6BindHost.clear();
		m_lastProbe6TxUs = 0u;
		m_autoProbe6Pending = false;
		m_autoProbe6FallbackHost.clear();
		m_autoProbe6TriedFallback = false;
		m_probe6ServerCfProxy = false;
		m_probe6ServerLoopback = false;
		m_explicitProbe6 = false;
		m_effectiveProbe6Host.clear();
		m_effectiveProbe6Port = 0u;
		m_probe6Skipped = true;

		if (m_cfg.relayOnly)
			return;

		std::string explicitHost = m_cfg.probe6Host;
		uint16_t explicitPort = m_cfg.probe6Port;
		if (explicitHost.empty())
		{
			std::string envHost;
			if (LookupEnv4GloryString("PROBE6_HOST", envHost))
				explicitHost = TrimAsciiCopy(envHost);
		}
		if (explicitPort == 0u)
		{
			std::string envPort;
			if (LookupEnv4GloryString("PROBE6_PORT", envPort))
			{
				const unsigned long p = std::strtoul(envPort.c_str(), nullptr, 10);
				if (p >= 1ul && p <= 65535ul)
					explicitPort = static_cast<uint16_t>(p);
			}
		}

		if (!explicitHost.empty())
		{
			const uint16_t effPort = (explicitPort != 0u) ? explicitPort : m_cfg.mmPort;
			if (effPort != 0u)
			{
				m_explicitProbe6 = true;
				m_effectiveProbe6Host = explicitHost;
				m_effectiveProbe6Port = effPort;
				m_probe6ServerLoopback = IsLoopbackHostString(explicitHost);
				m_probe6Skipped = false;
				TryOpenProbe6Locked(wiiunet::udp::steady_now_us());
			}
			return;
		}

		// Auto-enable SM46 probe6 against dedicated mm6.4glory.gg (for mm.4glory.gg) with
		// graceful fallback to mmHost AAAA if mm6 has no DNS AAAA record yet.
		if (m_natActive && !m_cfg.useTestNatOverrides && !m_cfg.mmHost.empty() && m_cfg.mmPort != 0u &&
		    !IsIpv4LiteralHost(m_cfg.mmHost) && !IsLoopbackHostString(m_cfg.mmHost))
		{
			const uint16_t effPort = (explicitPort != 0u) ? explicitPort : m_cfg.mmPort;
			const std::string primaryHost = ResolveDefaultProbe6Host(m_cfg.mmHost);
			m_effectiveProbe6Host = primaryHost;
			m_autoProbe6FallbackHost = (primaryHost != m_cfg.mmHost) ? m_cfg.mmHost : std::string{};
			m_autoProbe6TriedFallback = false;
			m_effectiveProbe6Port = effPort;
			m_probe6Skipped = false;
			m_autoProbe6Pending = true;
			m_ipv6Discovery.start(primaryHost, effPort);
			TryOpenProbe6Locked(wiiunet::udp::steady_now_us());
		}
	}

	void NatTraversalManager::TryOpenProbe6Locked(uint64_t nowUs)
	{
		if (m_cfg.relayOnly || m_probe6.is_open())
			return;

		if (m_explicitProbe6)
		{
			if (m_effectiveProbe6Host.empty() || m_effectiveProbe6Port == 0u)
				return;
			std::string err;
			const std::string cidTok = FormatProbe6ClientToken(m_probe6ClientId);
			const std::string token = !cidTok.empty() ? cidTok : wiiunet::probe6_generate_token();
			if (m_probe6.open(m_effectiveProbe6Host, m_effectiveProbe6Port, token, err,
			                  m_preferredProbe6LocalPort, m_activeChosenAdapter))
			{
				const uint16_t bound = m_probe6.bound_port();
				if (m_ipv6PortReleasedForMatch || (m_localIpv6.valid && m_localIpv6.port != bound))
					m_localIpv6 = {};
				m_ipv6PortReleasedForMatch = false;
				m_lastProbe6BoundPort = bound;
				m_lastProbe6BindHost = m_probe6.bound_bind_host();
				m_probe6ServerCfProxy = m_probe6.server_is_cloudflare_proxy();
				m_lastProbe6TxUs = nowUs;
			}
			return;
		}

		if (!m_autoProbe6Pending || !m_ipv6Discovery.is_done())
			return;

		m_autoProbe6Pending = false;
		wiiunet::Ipv6Endpoint v6Srv{};
		bool cfProxy = false;
		bool gotSrv = m_ipv6Discovery.poll_result(v6Srv, &cfProxy);
		m_probe6ServerCfProxy = cfProxy;
		if (!gotSrv || !v6Srv.valid || v6Srv.port == 0u || cfProxy)
		{
			if (!m_autoProbe6TriedFallback && !m_autoProbe6FallbackHost.empty() && m_effectiveProbe6Port != 0u)
			{
				m_autoProbe6TriedFallback = true;
				m_autoProbe6Pending = true;
				m_effectiveProbe6Host = m_autoProbe6FallbackHost;
				m_ipv6Discovery.start(m_autoProbe6FallbackHost, m_effectiveProbe6Port);
				return;
			}
			// DNS fallback (<onlineDir>/server-address.json, BrawlOnline #1047): if both primary
			// (mm6.4glory.gg) and fallback (mm.4glory.gg) AAAA lookups failed, reuse the last
			// verified non-Cloudflare IPv6 address persisted on disk.
			if (!cfProxy && m_effectiveProbe6Port != 0u)
			{
				const std::string primaryHost = ResolveDefaultProbe6Host(m_cfg.mmHost);
				uint64_t ageSecs = 0ull;
				if (Detail::LookupCachedServerIpv6(primaryHost, m_effectiveProbe6Port, v6Srv, &ageSecs) &&
				    v6Srv.valid && !wiiunet::is_cloudflare_proxy_ipv6(v6Srv.addr))
				{
					gotSrv = true;
				}
				else if (!m_autoProbe6FallbackHost.empty() &&
				         Detail::LookupCachedServerIpv6(m_autoProbe6FallbackHost, m_effectiveProbe6Port, v6Srv, &ageSecs) &&
				         v6Srv.valid && !wiiunet::is_cloudflare_proxy_ipv6(v6Srv.addr))
				{
					gotSrv = true;
				}
			}
			if (!gotSrv || !v6Srv.valid || v6Srv.port == 0u)
				return;
		}
		else if (!wiiunet::is_ipv6_loopback(v6Srv.addr) && !m_effectiveProbe6Host.empty())
		{
			sockaddr_storage ss6{};
			auto* sin6 = reinterpret_cast<sockaddr_in6*>(&ss6);
			sin6->sin6_family = AF_INET6;
			std::memcpy(&sin6->sin6_addr, v6Srv.addr.data(), 16u);
			Detail::RecordResolvedServerAddress(m_effectiveProbe6Host, AF_INET6, ss6);
		}

		wiiunet::Ipv6Endpoint localRoute{};
		if (!wiiunet::detect_local_ipv6_toward(v6Srv, localRoute))
			return;

		m_probe6ServerLoopback = wiiunet::is_ipv6_loopback(v6Srv.addr);
		std::string err;
		const std::string cidTok = FormatProbe6ClientToken(m_probe6ClientId);
		const std::string token = !cidTok.empty() ? cidTok : wiiunet::probe6_generate_token();
		if (m_probe6.open(wiiunet::format_ipv6_addr(v6Srv.addr), v6Srv.port, token, err,
		                  m_preferredProbe6LocalPort, m_activeChosenAdapter))
		{
			const uint16_t bound = m_probe6.bound_port();
			if (m_ipv6PortReleasedForMatch || (m_localIpv6.valid && m_localIpv6.port != bound))
				m_localIpv6 = {};
			m_ipv6PortReleasedForMatch = false;
			m_lastProbe6BoundPort = bound;
			m_lastProbe6BindHost = m_probe6.bound_bind_host();
			m_lastProbe6TxUs = nowUs;
		}
	}

	bool NatTraversalManager::MapUdpPort(uint16_t localPort, uint32_t targetIpv4Be, uint32_t waitHeadstartMs)
	{
		if (localPort == 0u)
			return false;

		bool useOverrides = false;
		wiiunet::NatMapperTestOverrides overrides{};
		uint32_t effTargetBe = targetIpv4Be;

		bool alreadyMapped = false;
		{
			std::lock_guard lk(m_mtx);
			if (!m_initialized || !m_natActive || m_cfg.relayOnly)
				return false;
			if (m_mappedPort == localPort)
			{
				alreadyMapped = true;
			}
			else
			{
				useOverrides = m_cfg.useTestNatOverrides;
				if (useOverrides)
				{
					overrides = m_cfg.testNatOverrides;
				}
				else
				{
					if (effTargetBe == 0u && IsIpv4LiteralHost(m_cfg.mmHost))
					{
						in_addr a{};
						if (::inet_pton(AF_INET, m_cfg.mmHost.c_str(), &a) == 1)
							effTargetBe = a.s_addr;
					}
					if (effTargetBe == 0u ||
					    !ShouldEnableNatTraversalForHost(m_cfg.mmHost, effTargetBe, m_cfg.relayOnly, m_cfg.enableNatTraversal))
					{
						return false;
					}
				}
			}
		}

		if (!alreadyMapped)
		{
			if (useOverrides)
				m_mapper.map_udp_port_with_overrides_async(localPort, overrides);
			else
				m_mapper.map_udp_port_async(localPort, effTargetBe, false);

			std::lock_guard lk(m_mtx);
			m_mappedPort = localPort;
		}

		if (waitHeadstartMs > 0u)
		{
			// Smart Pre-MM Wait: 0ms immediate return if boot cache already confirmed no
			// UPnP IGD / PCP / NAT-PMP exists; otherwise wait up to 2500ms ONLY while
			// boot_discovery or MapUdpPort is actively in flight (wakes immediately on completion).
			if (!useOverrides && m_mapper.boot_confirmed_no_mapper())
			{
				(void)Poll(wiiunet::udp::steady_now_us());
				return true;
			}
			const uint32_t boundedWait = std::min<uint32_t>(waitHeadstartMs, 2500u);
			if (!m_mapper.status().discovery_done)
				(void)m_mapper.wait_done(boundedWait);
			(void)Poll(wiiunet::udp::steady_now_us());
		}
		return true;
	}

	bool NatTraversalManager::Poll(uint64_t nowUs)
	{
		if (nowUs == 0u)
			nowUs = wiiunet::udp::steady_now_us();

		bool retryChosenProbe = false;
		bool updated = false;
		{
			std::lock_guard lk(m_mtx);
			if (!m_initialized || m_cfg.relayOnly)
				return false;

			if (!m_chosenAdapterIpv4.empty() && !m_chosenAdapterProbing &&
			    m_chosenAdapterReaches.has_value() && !*m_chosenAdapterReaches)
			{
				const uint64_t nowMs = nowUs / 1000ull;
				if (nowMs >= m_chosenAdapterAskedMs &&
				    (nowMs - m_chosenAdapterAskedMs) >= kChosenAdapterRetryIntervalMs)
				{
					retryChosenProbe = true;
				}
			}

			TryOpenProbe6Locked(nowUs);
			if (m_probe6.is_open())
			{
				wiiunet::Ipv6Endpoint seen{};
				while (m_probe6.poll_reply(seen))
				{
					if (seen.valid && seen.port != 0u && Ipv6BytesNonZero(seen.addr) && !(seen == m_localIpv6))
					{
						m_localIpv6 = seen;
						m_ipv6PortReleasedForMatch = false;
						updated = true;
					}
				}

				if (m_lastProbe6TxUs == 0u ||
				    (nowUs >= m_lastProbe6TxUs && (nowUs - m_lastProbe6TxUs) >= 20'000'000ull))
				{
					m_probe6.send_probe();
					m_lastProbe6TxUs = nowUs;
				}
			}
		}
		if (retryChosenProbe)
			MaybeStartChosenAdapterProbeUnlocked(/*forceRestart=*/false);
		return updated;
	}

	bool NatTraversalManager::WaitProbe6Reply(uint32_t timeoutMs)
	{
		{
			std::lock_guard lk(m_mtx);
			if (!m_initialized || m_cfg.relayOnly)
				return false;
			TryOpenProbe6Locked(wiiunet::udp::steady_now_us());
			if (!m_ipv6PortReleasedForMatch && m_localIpv6.valid && m_localIpv6.port != 0u)
				return true;
			if (!m_probe6.is_open())
				return false;
		}

		wiiunet::Ipv6Endpoint seen{};
		if (!m_probe6.wait_reply(timeoutMs, seen))
			return false;
		if (!seen.valid || seen.port == 0u || !Ipv6BytesNonZero(seen.addr))
			return false;

		std::lock_guard lk(m_mtx);
		m_localIpv6 = seen;
		m_ipv6PortReleasedForMatch = false;
		return true;
	}

	Ipv6HandoverBinding NatTraversalManager::ReleaseIpv6PortForBind()
	{
		std::lock_guard lk(m_mtx);
		Ipv6HandoverBinding out{};
		if (m_cfg.relayOnly)
			return out;

		if (m_probe6.is_open())
		{
			wiiunet::Ipv6Endpoint seen{};
			while (m_probe6.poll_reply(seen))
			{
				if (seen.valid && seen.port != 0u && Ipv6BytesNonZero(seen.addr))
					m_localIpv6 = seen;
			}
			const uint16_t bound = m_probe6.bound_port();
			if (bound != 0u)
				m_lastProbe6BoundPort = bound;
			const std::string bh = m_probe6.bound_bind_host();
			if (!bh.empty())
				m_lastProbe6BindHost = bh;
			m_probe6.close();
		}

		out.reflexive = m_localIpv6;
		out.externalPort6 = m_lastProbe6BoundPort;
		if (out.externalPort6 != 0u)
		{
			if (!m_lastProbe6BindHost.empty())
			{
				out.bindHost6 = m_lastProbe6BindHost;
			}
			else
			{
				const bool isLoopbackV6 =
					m_probe6ServerLoopback ||
					(m_localIpv6.valid && wiiunet::is_ipv6_loopback(m_localIpv6.addr));
				out.bindHost6 = isLoopbackV6 ? "::1" : "::";
			}
		}
		// Mark released so Match 2+ never advertises Match 1's closed ephemeral port to mm.4glory.gg,
		// while preserving m_localIpv6 for Match 1's active [4GloryNet] route diagnostic until re-armed.
		m_ipv6PortReleasedForMatch = true;
		return out;
	}

	void NatTraversalManager::EnsureProbe6Active(uint64_t nowUs, uint16_t preferredLocalPort)
	{
		if (nowUs == 0u)
			nowUs = wiiunet::udp::steady_now_us();

		std::lock_guard lk(m_mtx);
		if (preferredLocalPort != 0u)
			m_preferredProbe6LocalPort = preferredLocalPort;
		if (!m_initialized || m_cfg.relayOnly || m_probe6Skipped || m_probe6.is_open())
			return;
		// Clear stale Match 1 IPv6 cache so Match 2+ always refreshes SM46 on its new port.
		m_localIpv6 = {};
		m_lastProbe6BoundPort = 0u;
		m_lastProbe6BindHost.clear();
		m_ipv6PortReleasedForMatch = false;
		if (!m_explicitProbe6 && !m_autoProbe6Pending)
			m_autoProbe6Pending = true;
		TryOpenProbe6Locked(nowUs);
	}

	void NatTraversalManager::SetProbe6ClientId(uint64_t clientId)
	{
		std::lock_guard lk(m_mtx);
		if (m_probe6ClientId == clientId)
			return;
		m_probe6ClientId = clientId;
		if (!m_initialized || m_cfg.relayOnly || m_probe6Skipped || !m_probe6.is_open())
			return;
		const std::string expected = FormatProbe6ClientToken(clientId);
		if (!expected.empty() && m_probe6.token() != expected)
		{
			const uint16_t prevPort = m_probe6.bound_port();
			if (m_preferredProbe6LocalPort == 0u && prevPort != 0u)
				m_preferredProbe6LocalPort = prevPort;
			m_probe6.close();
			TryOpenProbe6Locked(wiiunet::udp::steady_now_us());
		}
	}

	void NatTraversalManager::UnmapUdpPort()
	{
		{
			std::lock_guard lk(m_mtx);
			m_mappedPort = 0u;
		}
		m_mapper.unmap_and_stop();
	}

	void NatTraversalManager::StopChosenAdapterProbeUnlocked() noexcept
	{
		m_chosenAdapterCancel.store(true, std::memory_order_release);
		for (;;)
		{
			std::thread t;
			{
				std::lock_guard lk(m_mtx);
				++m_chosenAdapterProbeGen;
				m_chosenAdapterProbing = false;
				if (!m_chosenAdapterThread.joinable())
					break;
				t = std::move(m_chosenAdapterThread);
			}
			if (t.joinable())
				t.join();
		}
	}

	void NatTraversalManager::MaybeStartChosenAdapterProbeUnlocked(bool forceRestart)
	{
		for (;;)
		{
			std::thread oldThread;
			{
				std::lock_guard lk(m_mtx);
				if (!m_initialized || m_cfg.relayOnly || m_isLoopback ||
				    m_cfg.mmHost.empty() || m_cfg.mmPort == 0u ||
				    m_chosenAdapterIpv4.empty() || IsReservedInvalidTestHost(m_cfg.mmHost))
				{
					return;
				}
				if (!forceRestart && m_chosenAdapterProbing)
					return;
				if (!forceRestart && m_chosenAdapterReaches.has_value() && *m_chosenAdapterReaches &&
				    m_chosenAdapterProbedHost == m_cfg.mmHost && m_chosenAdapterProbedPort == m_cfg.mmPort)
				{
					return;
				}
				if (m_chosenAdapterThread.joinable())
				{
					m_chosenAdapterCancel.store(true, std::memory_order_release);
					oldThread = std::move(m_chosenAdapterThread);
				}
				else
				{
					m_chosenAdapterCancel.store(false, std::memory_order_release);
					m_chosenAdapterProbing = true;
					m_chosenAdapterProbedHost = m_cfg.mmHost;
					m_chosenAdapterProbedPort = m_cfg.mmPort;
					const uint64_t gen = ++m_chosenAdapterProbeGen;
					const std::string ipv4Str = m_chosenAdapterIpv4;
					const std::string host = m_cfg.mmHost;
					const uint16_t port = m_cfg.mmPort;
					const bool disableSharedBoot = m_cfg.disableSharedBootDiscovery;
					m_chosenAdapterThread = std::thread([this, ipv4Str, host, port, gen, disableSharedBoot]() {
						auto adapter = wiiunet::find_network_adapter_by_ipv4(ipv4Str);
						bool reaches = false;
						if (adapter.has_value() && !m_chosenAdapterCancel.load(std::memory_order_acquire))
						{
							in_addr adapterIn{};
							in_addr dstIn{};
							bool dstResolved = false;
							if (::inet_pton(AF_INET, host.c_str(), &dstIn) == 1)
							{
								dstResolved = true;
							}
							else
							{
								wiiunet::udp::ensure_wsa();
								addrinfo hints{};
								hints.ai_family = AF_INET;
								hints.ai_socktype = SOCK_DGRAM;
								addrinfo* res = nullptr;
								if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res)
								{
									if (res->ai_family == AF_INET && res->ai_addr && res->ai_addrlen >= sizeof(sockaddr_in))
									{
										dstIn = reinterpret_cast<const sockaddr_in*>(res->ai_addr)->sin_addr;
										dstResolved = true;
									}
									::freeaddrinfo(res);
								}
							}
							const bool alreadyDefault =
								dstResolved &&
								(::inet_pton(AF_INET, adapter->address.c_str(), &adapterIn) == 1) &&
								IsDefaultRouteUsingAdapterIpv4(dstIn.s_addr, adapterIn.s_addr);
							if (!alreadyDefault && !m_chosenAdapterCancel.load(std::memory_order_acquire))
							{
								reaches = ProbeAdapterReachesServer(
									*adapter, host, port, kChosenAdapterProbeTimeoutMs, m_chosenAdapterCancel,
									/*allowLoopbackForTest=*/false);
							}
						}

						if (m_chosenAdapterCancel.load(std::memory_order_acquire))
							return;

						const uint64_t nowUs = wiiunet::udp::steady_now_us();
						std::optional<wiiunet::NetworkAdapterInfo> publishedAdapter;
						bool shouldPublish = false;
						{
							std::lock_guard lk(m_mtx);
							if (gen != m_chosenAdapterProbeGen)
								return;
							m_chosenAdapterProbing = false;
							m_chosenAdapterReaches = reaches;
							m_chosenAdapterAskedMs = nowUs / 1000ull;
							if (reaches && adapter.has_value())
							{
								m_activeChosenAdapter = *adapter;
								publishedAdapter = *adapter;
								shouldPublish = true;
								if (m_probe6.is_open())
								{
									const uint16_t prevPort = m_probe6.bound_port();
									if (m_preferredProbe6LocalPort == 0u && prevPort != 0u)
										m_preferredProbe6LocalPort = prevPort;
									m_probe6.close();
									TryOpenProbe6Locked(nowUs);
								}
							}
							else
							{
								m_activeChosenAdapter.reset();
								publishedAdapter.reset();
								shouldPublish = true;
							}
						}
						if (shouldPublish)
						{
							m_mapper.set_chosen_adapter(publishedAdapter);
							if (!disableSharedBoot)
								wiiunet::NatPortMapper::shared_boot_mapper().set_chosen_adapter(publishedAdapter);
						}
					});
					return;
				}
			}
			if (oldThread.joinable())
				oldThread.join();
		}
	}

	void NatTraversalManager::SetChosenNetworkCidr(std::string_view rawCidr)
	{
		const std::string trimmed = TrimAsciiCopy(rawCidr);
		const std::string nextIpv4 = wiiunet::extract_ipv4_from_cidr(trimmed);
		bool changed = false;
		bool disableSharedBoot = false;
		{
			std::lock_guard lk(m_mtx);
			if (m_chosenNetworkCidr == trimmed && m_chosenAdapterIpv4 == nextIpv4)
				return;
			m_chosenNetworkCidr = trimmed;
			m_chosenAdapterIpv4 = nextIpv4;
			m_activeChosenAdapter.reset();
			m_chosenAdapterReaches.reset();
			m_chosenAdapterProbedHost.clear();
			m_chosenAdapterProbedPort = 0u;
			m_chosenAdapterAskedMs = 0u;
			disableSharedBoot = m_cfg.disableSharedBootDiscovery;
			changed = true;
		}
		if (!changed)
			return;
		StopChosenAdapterProbeUnlocked();
		m_mapper.set_chosen_adapter(std::nullopt);
		if (!disableSharedBoot)
			wiiunet::NatPortMapper::shared_boot_mapper().set_chosen_adapter(std::nullopt);
		if (!nextIpv4.empty())
			MaybeStartChosenAdapterProbeUnlocked(/*forceRestart=*/true);
	}

	std::optional<wiiunet::NetworkAdapterInfo> NatTraversalManager::ActiveChosenAdapter() const
	{
		std::lock_guard lk(m_mtx);
		return m_activeChosenAdapter;
	}

	bool NatTraversalManager::ChosenAdapterProbeInFlightForTest() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_chosenAdapterProbing;
	}

	void NatTraversalManager::Shutdown()
	{
		bool disableSharedBoot = false;
		{
			std::lock_guard lk(m_mtx);
			disableSharedBoot = m_cfg.disableSharedBootDiscovery;
			m_initialized = false;
		}
		StopChosenAdapterProbeUnlocked();
		UnmapUdpPort();
		{
			std::lock_guard lk(m_mtx);
			m_probe6.close();
			m_initialized = false;
			m_cfg = {};
			m_isLoopback = true;
			m_natActive = false;
			m_bootDiscoveryStarted = false;
			m_mappedPort = 0u;
			m_explicitProbe6 = false;
			m_effectiveProbe6Host.clear();
			m_effectiveProbe6Port = 0u;
			m_probe6Skipped = true;
			m_autoProbe6Pending = false;
			m_probe6ServerCfProxy = false;
			m_probe6ServerLoopback = false;
			m_lastProbe6BoundPort = 0u;
			m_localIpv6 = {};
			m_ipv6PortReleasedForMatch = false;
			m_lastProbe6TxUs = 0u;
			m_activeChosenAdapter.reset();
			m_chosenAdapterReaches.reset();
			m_chosenAdapterProbedHost.clear();
			m_chosenAdapterProbedPort = 0u;
			m_chosenAdapterAskedMs = 0u;
		}
		m_mapper.set_chosen_adapter(std::nullopt);
		if (!disableSharedBoot)
			wiiunet::NatPortMapper::shared_boot_mapper().set_chosen_adapter(std::nullopt);
	}

	bool NatTraversalManager::IsInitialized() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_initialized;
	}

	bool NatTraversalManager::IsLoopbackTarget() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_isLoopback;
	}

	bool NatTraversalManager::IsNatTraversalActive() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_natActive;
	}

	bool NatTraversalManager::IsBootDiscoveryStarted() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_bootDiscoveryStarted;
	}

	bool NatTraversalManager::HasMappedPort(uint16_t port) const noexcept
	{
		if (port == 0u)
			return false;
		std::lock_guard lk(m_mtx);
		return m_mappedPort == port;
	}

	uint16_t NatTraversalManager::MappedPort() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_mappedPort;
	}

	wiiunet::NatMappingStatus NatTraversalManager::NatStatus() const
	{
		return m_mapper.status();
	}

	wiiunet::Ipv6Endpoint NatTraversalManager::LocalIpv6() const
	{
		std::lock_guard lk(m_mtx);
		if (m_ipv6PortReleasedForMatch)
			return {};
		return m_localIpv6;
	}

	smash4_online::MmIpv6Endpoint NatTraversalManager::LocalIpv6ForMm() const
	{
		std::lock_guard lk(m_mtx);
		smash4_online::MmIpv6Endpoint out{};
		if (!m_cfg.relayOnly && !m_ipv6PortReleasedForMatch && m_localIpv6.valid && m_localIpv6.port != 0u &&
		    Ipv6BytesNonZero(m_localIpv6.addr))
		{
			out.addr = m_localIpv6.addr;
			out.port = m_localIpv6.port;
			out.valid = true;
		}
		return out;
	}

	uint16_t NatTraversalManager::Probe6BoundPort() const noexcept
	{
		std::lock_guard lk(m_mtx);
		if (m_probe6.is_open())
		{
			const uint16_t p = m_probe6.bound_port();
			if (p != 0u)
				return p;
		}
		return m_lastProbe6BoundPort;
	}

	bool NatTraversalManager::Probe6IsPending() const noexcept
	{
		std::lock_guard lk(m_mtx);
		if (m_probe6Skipped || m_cfg.relayOnly)
			return false;
		if (m_localIpv6.valid && m_localIpv6.port != 0u)
			return false;
		return m_autoProbe6Pending || m_probe6.is_open();
	}

	bool NatTraversalManager::Probe6ServerIsCloudflareProxy() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_probe6ServerCfProxy;
	}

	bool NatTraversalManager::Probe6WasSkipped() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_probe6Skipped;
	}

	bool NatTraversalManager::Probe6ServerIsLoopback() const noexcept
	{
		std::lock_guard lk(m_mtx);
		return m_probe6ServerLoopback;
	}

	DsLiteDetectionResult NatTraversalManager::EvaluateDsLite(uint16_t localUdpPort,
	                                                          uint32_t mmObservedIpv4Be,
	                                                          uint16_t mmObservedPort) const
	{
		DsLiteDetectionInput in{};
		in.natStatus = m_mapper.status();
		in.localUdpPort = localUdpPort;
		in.mmObservedIpv4Be = mmObservedIpv4Be;
		in.mmObservedPort = mmObservedPort;
		{
			std::lock_guard lk(m_mtx);
			in.relayOnly = m_cfg.relayOnly;
			in.isLoopback = m_isLoopback && !m_cfg.useTestNatOverrides;
		}
		return EvaluateDsLiteCarrierPortChange(in);
	}

	uint32_t NatTraversalManager::ConsecutiveDirectFailures(std::string_view peerKey) const
	{
		return m_connectFailures.ConsecutiveFailures(peerKey);
	}

	void NatTraversalManager::NoteDirectConnectOutcome(std::string_view peerKey, bool directConnected)
	{
		m_connectFailures.NoteOutcome(peerKey, directConnected);
	}

	void NatTraversalManager::ClearDirectConnectFailures()
	{
		m_connectFailures.Clear();
	}

	bool NatTraversalManager::ApplyConnectOrderToRelayTargets(
		std::vector<wiiunet::RelayPeerTarget>& targets,
		std::string_view matchId,
		const ConnectOrderEndpoint& self,
		const std::vector<ConnectOrderEndpoint>& remotes) const
	{
		for (auto& t : targets)
			t.hold_peer_first_v4 = false;

		bool anyHeld = false;
		for (const auto& peer : remotes)
		{
			const uint32_t failures = m_connectFailures.ConsecutiveFailures(peer.peerKey);
			if (failures == 0u || !LetsPeerSendFirst(matchId, self, peer, failures))
				continue;
			anyHeld = true;
			if (peer.slot >= 0)
			{
				for (auto& t : targets)
				{
					if (t.slot == peer.slot)
					{
						t.hold_peer_first_v4 = true;
						break;
					}
				}
			}
		}
		return anyHeld;
	}

	bool NatTraversalManager::ApplyConnectOrderToWiiuNetConfig(
		Rollback::WiiuNetConfig& cfg,
		std::string_view matchId,
		const ConnectOrderEndpoint& self,
		const std::vector<ConnectOrderEndpoint>& remotes) const
	{
		if (cfg.relayOnly)
		{
			cfg.peerFirstHoldback = false;
			for (auto& t : cfg.relayPeerTargets)
				t.hold_peer_first_v4 = false;
			return false;
		}
		const bool shouldHold = ApplyConnectOrderToRelayTargets(cfg.relayPeerTargets, matchId, self, remotes);
		cfg.peerFirstHoldback = shouldHold;
		if (cfg.peerFirstWaitMs == 0u)
			cfg.peerFirstWaitMs = kConnectOrderPeerFirstWaitMs;
		return shouldHold;
	}

	void NatTraversalManager::ApplyPortBlockPolicyToRelayTargets(
		std::vector<wiiunet::RelayPeerTarget>& targets,
		const std::vector<ConnectOrderEndpoint>& remotes,
		uint32_t selfExtIpv4Be,
		bool dslite,
		bool relayOnly) const
	{
		const bool envDisabled = IsNatTraversalEnvDisabled();
		for (auto& t : targets)
		{
			t.peer_port_changed = false;
			t.early_port_block = false;
		}
		if (relayOnly || dslite || envDisabled)
			return;
		for (const auto& peer : remotes)
		{
			if (peer.slot < 0)
				continue;
			for (auto& t : targets)
			{
				if (t.slot != peer.slot)
					continue;
				uint32_t peerExtBe = 0u;
				if (!t.external_host.empty())
				{
					in_addr a{};
					if (::inet_pton(AF_INET, t.external_host.c_str(), &a) == 1)
						peerExtBe = a.s_addr;
				}
				if (ShouldEnablePortBlockForPeer(peer, peerExtBe, selfExtIpv4Be, dslite, relayOnly, envDisabled))
				{
					t.peer_port_changed = true;
					t.early_port_block = (m_connectFailures.ConsecutiveFailures(peer.peerKey) > 0u);
				}
				break;
			}
		}
	}

	void NatTraversalManager::ApplyToWiiuNetConfig(Rollback::WiiuNetConfig& cfg,
	                                               const smash4_online::MatchAssignment* assignment,
	                                               uint16_t localUdpPort,
	                                               bool releaseProbe6Socket)
	{
		const bool effectiveRelayOnly = cfg.relayOnly || (assignment && assignment->relay_only);
		cfg.relayOnly = effectiveRelayOnly;

		if (effectiveRelayOnly)
		{
			cfg.peers.clear();
			cfg.relayPeerTargets.clear();
			cfg.bindHost6.clear();
			cfg.externalPort6 = 0u;
			cfg.mmObservedIpv4Be = 0u;
			cfg.mmObservedPort = 0u;
			cfg.carrierChangedPortDslite = false;
			cfg.peerFirstHoldback = false;
			cfg.enableUpnpNatpmp = false;
			cfg.enableLowTtlOpener = false;
			cfg.enableLowPortPunch = false;
			cfg.enablePortStridePrediction = false;
			return;
		}

		if (assignment)
		{
			uint32_t selfMmIpv4 = assignment->self_observed_ext_ipv4_be;
			uint16_t selfMmPort = assignment->self_observed_ext_port;
			if (selfMmIpv4 == 0u || selfMmPort == 0u)
			{
				for (const auto& peer : assignment->peers)
				{
					if (peer.slot == assignment->local_slot)
					{
						if (selfMmIpv4 == 0u && peer.ext_ipv4_be != 0u)
							selfMmIpv4 = peer.ext_ipv4_be;
						if (selfMmPort == 0u && peer.ext_port != 0u)
							selfMmPort = peer.ext_port;
						break;
					}
				}
			}
			if (selfMmIpv4 != 0u)
				cfg.mmObservedIpv4Be = selfMmIpv4;
			if (selfMmPort != 0u)
				cfg.mmObservedPort = selfMmPort;

			for (const auto& peer : assignment->peers)
			{
				if (peer.slot == assignment->local_slot || peer.slot >= assignment->num_players)
					continue;
				auto& tgt = FindOrAddRelayPeerTarget(cfg.relayPeerTargets, static_cast<int>(peer.slot));
				if (peer.ext_ipv4_be != 0u && peer.ext_port != 0u)
				{
					tgt.external_host = smash4_online::FormatIpv4Be(peer.ext_ipv4_be);
					tgt.external_port = peer.ext_port;
				}
				if (peer.lan_ipv4_be != 0u && peer.lan_port != 0u)
				{
					tgt.lan_host = smash4_online::FormatIpv4Be(peer.lan_ipv4_be);
					tgt.lan_port = peer.lan_port;
				}
				if (peer.ipv6.valid && peer.ipv6.port != 0u && Ipv6BytesNonZero(peer.ipv6.addr))
				{
					tgt.ipv6_host = smash4_online::format_ipv6_bytes(peer.ipv6.addr.data());
					tgt.ipv6_port = peer.ipv6.port;
				}
			}
		}

		// Populate IPv6 bindHost6 and externalPort6 from active SM46 probe6 socket.
		Ipv6HandoverBinding v6Bind{};
		if (releaseProbe6Socket)
		{
			v6Bind = ReleaseIpv6PortForBind();
		}
		else
		{
			std::lock_guard lk(m_mtx);
			v6Bind.reflexive = m_localIpv6;
			v6Bind.externalPort6 = m_probe6.is_open() ? m_probe6.bound_port() : m_lastProbe6BoundPort;
			if (v6Bind.externalPort6 != 0u)
			{
				const std::string bh = m_probe6.is_open() ? m_probe6.bound_bind_host() : m_lastProbe6BindHost;
				if (!bh.empty())
				{
					v6Bind.bindHost6 = bh;
				}
				else
				{
					const bool isLoopbackV6 =
						m_probe6ServerLoopback ||
						(m_localIpv6.valid && wiiunet::is_ipv6_loopback(m_localIpv6.addr));
					v6Bind.bindHost6 = isLoopbackV6 ? "::1" : "::";
				}
			}
		}
		if (v6Bind.externalPort6 != 0u)
		{
			cfg.externalPort6 = v6Bind.externalPort6;
			if (cfg.bindHost6.empty())
				cfg.bindHost6 = v6Bind.bindHost6;
		}

		const uint16_t effectiveLocalPort = (localUdpPort != 0u) ? localUdpPort : cfg.listenPort;
		const DsLiteDetectionResult dslite =
			EvaluateDsLite(effectiveLocalPort, cfg.mmObservedIpv4Be, cfg.mmObservedPort);
		cfg.carrierChangedPortDslite = dslite.carrierChangedPortDslite;
		cfg.peerFirstWaitMs = kConnectOrderPeerFirstWaitMs;

		// Apply ConnectOrder failed-connect P2P order reversal (#990) per peer and populate
		// deterministic pairwise peer_connect_tokens (#109) when assignment metadata is present.
		if (assignment)
		{
			const uint64_t baseTok = (cfg.connectToken != 0u) ? cfg.connectToken : assignment->connect_token;
			const uint32_t tokMatchId = (assignment->match_id != 0u) ? assignment->match_id : cfg.sessionId;
			if (tokMatchId != 0u && baseTok != 0u)
			{
				const uint32_t selfIpEff = (cfg.mmObservedIpv4Be != 0u && cfg.mmObservedPort != 0u) ? cfg.mmObservedIpv4Be : 0u;
				const uint16_t selfPortEff = (cfg.mmObservedIpv4Be != 0u && cfg.mmObservedPort != 0u) ? cfg.mmObservedPort : 0u;
				for (const auto& peer : assignment->peers)
				{
					if (peer.slot == assignment->local_slot || peer.slot >= assignment->num_players ||
					    peer.slot >= wiiunet::kMaxPlayers)
					{
						continue;
					}
					const bool hasV4 = (peer.ext_ipv4_be != 0u && peer.ext_port != 0u);
					const bool hasLan = (peer.lan_ipv4_be != 0u && peer.lan_port != 0u);
					const bool hasV6 = (peer.ipv6.valid && peer.ipv6.port != 0u);
					if (hasV4 || hasLan || hasV6)
					{
						cfg.peerConnectTokens[peer.slot] = wiiunet::derive_peer_connect_token(
							tokMatchId, baseTok,
							assignment->local_slot, selfIpEff, selfPortEff,
							peer.slot,
							hasV4 ? peer.ext_ipv4_be : 0u,
							hasV4 ? peer.ext_port : 0u);
					}
				}
			}

			ConnectOrderEndpoint selfEp{};
			selfEp.peerKey = cfg.localPeerKey;
			selfEp.observedPort = cfg.mmObservedPort;
			selfEp.localPort = effectiveLocalPort;
			selfEp.slot = static_cast<int>(assignment->local_slot);
			std::vector<ConnectOrderEndpoint> remoteEps;
			for (const auto& peer : assignment->peers)
			{
				if (peer.slot == assignment->local_slot)
				{
					if (selfEp.peerKey.empty() && !peer.player_tag.empty())
						selfEp.peerKey = peer.player_tag;
					if (selfEp.localPort == 0u && peer.lan_port != 0u)
						selfEp.localPort = peer.lan_port;
					if (selfEp.observedPort == 0u && peer.ext_port != 0u)
						selfEp.observedPort = peer.ext_port;
					continue;
				}
				if (peer.slot >= assignment->num_players)
					continue;
				ConnectOrderEndpoint rep{};
				rep.peerKey = !peer.player_tag.empty()
					? peer.player_tag
					: ("slot:" + std::to_string(peer.slot));
				rep.observedPort = peer.ext_port;
				rep.localPort = peer.lan_port;
				rep.slot = static_cast<int>(peer.slot);
				remoteEps.push_back(std::move(rep));
			}
			if (selfEp.peerKey.empty())
				selfEp.peerKey = "slot:" + std::to_string(assignment->local_slot);
			const std::string matchIdStr = !cfg.matchIdStr.empty()
				? cfg.matchIdStr
				: std::to_string(assignment->match_id);
			(void)ApplyConnectOrderToWiiuNetConfig(cfg, matchIdStr, selfEp, remoteEps);
			ApplyPortBlockPolicyToRelayTargets(
				cfg.relayPeerTargets, remoteEps, cfg.mmObservedIpv4Be,
				cfg.carrierChangedPortDslite, effectiveRelayOnly);
		}

		cfg.chosenAdapter = ActiveChosenAdapter();
		const bool envDisabled = IsNatTraversalEnvDisabled();
		const bool alreadyMappedThisPort = HasMappedPort(effectiveLocalPort);
		const bool allowUpnp = !envDisabled && !IsLoopbackTarget() && !alreadyMappedThisPort;
		cfg.enableUpnpNatpmp = allowUpnp;
		cfg.enableLowTtlOpener = !envDisabled;
		cfg.enableLowPortPunch = !envDisabled;
		cfg.enablePortStridePrediction = !envDisabled;
	}

	RouteDiagnosticSnapshot NatTraversalManager::BuildRouteDiagnostic(
		wiiunet::RelayRouteKind route,
		int32_t rttMs,
		const wiiunet::NatMappingStatus* relayNatStatus,
		bool dslite,
		bool switched,
		bool peerHasIpv6,
		bool peerHasIpv4Cand,
		int32_t relayLegRttMs) const
	{
		RouteDiagnosticSnapshot snap{};
		snap.route = route;
		snap.rttMs = rttMs;
		snap.relayLegRttMs = (route == wiiunet::RelayRouteKind::kRegionalRelay) ? relayLegRttMs : -1;
		snap.dslite = dslite;
		snap.switched = switched;
		snap.peerHasIpv6 = peerHasIpv6;
		snap.peerHasIpv4Cand = peerHasIpv4Cand;

		const wiiunet::NatMappingStatus preMmStatus = m_mapper.status();
		(void)MergeNatStatusPreferMapped(preMmStatus, relayNatStatus, snap.natStatus);

		std::lock_guard lk(m_mtx);
		snap.natSkipped = !m_natActive || m_cfg.relayOnly;
		snap.ipv6Skipped = m_probe6Skipped || m_cfg.relayOnly;
		snap.ipv6Ready = !snap.ipv6Skipped && m_localIpv6.valid && m_localIpv6.port != 0u;
		snap.ipv6CloudflareProxy = !snap.ipv6Skipped && m_probe6ServerCfProxy;
		snap.ipv6Pending = !snap.ipv6Skipped && !snap.ipv6Ready && (m_autoProbe6Pending || m_probe6.is_open());
		return snap;
	}

	NatTraversalManager& GlobalNatTraversal() noexcept
	{
		static NatTraversalManager instance;
		return instance;
	}
} // namespace ForGloryOnline::CoreBackend::NatTraversal
