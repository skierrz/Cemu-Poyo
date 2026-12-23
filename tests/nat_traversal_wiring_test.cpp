// Unit & integration wiring tests for Cemu-Poyo 4Glory NAT traversal,
// dual-stack IPv6 SM46 probing, DS-Lite carrier port-change detection,
// WiiuNetAdapter relay/IPv6/DS-Lite forwarding, and zero-PII [4GloryNet]
// route diagnostic logging.
//
// Strictly loopback-safe: emits ZERO LAN multicast, ZERO WAN packets, and
// ZERO Windows Firewall prompts.

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"

#include "smash4_online/matchmaking_client.h"
#include "wiiunet/nat_traversal.h"
#include "wiiunet/relay_client.h"
#include "wiiunet/udp_socket.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <vector>

namespace
{
	int g_failures = 0;

#define NAT_CHECK(cond)                                                                                   \
	do                                                                                                    \
	{                                                                                                     \
		if (!(cond))                                                                                      \
		{                                                                                                 \
			std::fprintf(stderr, "NAT_CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
			++g_failures;                                                                                 \
		}                                                                                                 \
	} while (false)

	uint32_t MakeIpv4Be(uint8_t a, uint8_t b, uint8_t c, uint8_t d) noexcept
	{
		return static_cast<uint32_t>(a) |
		       (static_cast<uint32_t>(b) << 8) |
		       (static_cast<uint32_t>(c) << 16) |
		       (static_cast<uint32_t>(d) << 24);
	}

	std::string GetEnvCopy(const char* key)
	{
#if defined(_WIN32)
		char* buf = nullptr;
		size_t len = 0u;
		if (_dupenv_s(&buf, &len, key) != 0 || !buf)
			return {};
		std::string s(buf);
		std::free(buf);
		return s;
#else
		const char* v = std::getenv(key);
		return v ? std::string(v) : std::string{};
#endif
	}

	void SetEnvStr(const char* key, const std::string& val)
	{
#if defined(_WIN32)
		_putenv_s(key, val.c_str());
#else
		if (val.empty())
			unsetenv(key);
		else
			setenv(key, val.c_str(), 1);
#endif
	}

	struct ScopedEnvOverride
	{
		std::string key;
		std::string prev;
		ScopedEnvOverride(const char* k, const char* v) : key(k), prev(GetEnvCopy(k))
		{
			SetEnvStr(key.c_str(), v ? std::string(v) : std::string{});
		}
		~ScopedEnvOverride()
		{
			SetEnvStr(key.c_str(), prev);
		}
	};

	struct MockUpnpIgdServer
	{
		bool failAddMapping = false;
		std::string externalIp;
		std::atomic<int> addCalls{ 0 };
		std::atomic<int> deleteCalls{ 0 };
		std::atomic<int> getExtIpCalls{ 0 };
		std::atomic<bool> stop{ false };
		wiiunet::udp::UdpSock srv = wiiunet::udp::kBadSock;
		uint16_t port = 0u;
		std::thread worker;

		bool Start()
		{
			wiiunet::udp::ensure_wsa();
			srv = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (srv == wiiunet::udp::kBadSock)
				return false;
			int one = 1;
			::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			addr.sin_port = 0;
			if (::bind(srv, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
				return false;
			if (::listen(srv, 16) != 0)
				return false;
			wiiunet::udp::SockLen sl = sizeof(addr);
			if (::getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &sl) != 0)
				return false;
			port = ntohs(addr.sin_port);
			wiiunet::udp::set_nonblocking(srv);

			worker = std::thread([this] {
				while (!stop.load(std::memory_order_acquire))
				{
					sockaddr_in cli{};
					wiiunet::udp::SockLen cl = sizeof(cli);
					wiiunet::udp::UdpSock c = ::accept(srv, reinterpret_cast<sockaddr*>(&cli), &cl);
					if (c == wiiunet::udp::kBadSock)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
						continue;
					}
					char buf[4096]{};
					int total = 0;
					for (int i = 0; i < 40 && total < static_cast<int>(sizeof(buf) - 1); ++i)
					{
						const int r = ::recv(c, buf + total, static_cast<int>(sizeof(buf) - 1 - total), 0);
						if (r > 0)
						{
							total += r;
							if (std::strstr(buf, "</s:Envelope>") || std::strstr(buf, "</Envelope>") ||
							    std::strstr(buf, "\r\n\r\n"))
							{
								if (total > 80)
									break;
							}
						}
						else
						{
							std::this_thread::sleep_for(std::chrono::milliseconds(1));
						}
					}
					const std::string req(buf, static_cast<size_t>(total));
					std::string resp;
					if (req.find("AddPortMapping") != std::string::npos)
					{
						addCalls.fetch_add(1, std::memory_order_relaxed);
						if (failAddMapping)
						{
							const std::string body =
								"<s:Envelope><s:Body><s:Fault><detail><UPnPError>"
								"<errorCode>718</errorCode><errorDescription>ConflictInMappingEntry</errorDescription>"
								"</UPnPError></detail></s:Fault></s:Body></s:Envelope>";
							resp = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: " +
							       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
						}
						else
						{
							const std::string body =
								"<s:Envelope><s:Body><u:AddPortMappingResponse/></s:Body></s:Envelope>";
							resp = "HTTP/1.1 200 OK\r\nContent-Length: " +
							       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
						}
					}
					else if (req.find("DeletePortMapping") != std::string::npos)
					{
						deleteCalls.fetch_add(1, std::memory_order_relaxed);
						const std::string body =
							"<s:Envelope><s:Body><u:DeletePortMappingResponse/></s:Body></s:Envelope>";
						resp = "HTTP/1.1 200 OK\r\nContent-Length: " +
						       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
					}
					else
					{
						getExtIpCalls.fetch_add(1, std::memory_order_relaxed);
						const std::string body =
							"<s:Envelope><s:Body><u:GetExternalIPAddressResponse>"
							"<NewExternalIPAddress>" + externalIp + "</NewExternalIPAddress>"
							"</u:GetExternalIPAddressResponse></s:Body></s:Envelope>";
						resp = "HTTP/1.1 200 OK\r\nContent-Length: " +
						       std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
					}
					(void)::send(c, resp.data(), static_cast<int>(resp.size()), 0);
					wiiunet::udp::close_sock(c);
				}
			});
			return port != 0u;
		}

		void Stop()
		{
			stop.store(true, std::memory_order_release);
			if (worker.joinable())
				worker.join();
			if (srv != wiiunet::udp::kBadSock)
			{
				wiiunet::udp::close_sock(srv);
				srv = wiiunet::udp::kBadSock;
			}
		}

		~MockUpnpIgdServer()
		{
			Stop();
		}
	};

	struct MockProbe6Server
	{
		wiiunet::udp::UdpSock sock = wiiunet::udp::kBadSock;
		uint16_t port = 0u;
		std::atomic<bool> stop{ false };
		std::atomic<int> rxRequests{ 0 };
		std::thread worker;

		bool Start()
		{
			wiiunet::udp::ensure_wsa();
			sock = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
			if (sock == wiiunet::udp::kBadSock)
				return false;
			int one = 1;
			::setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
			wiiunet::udp::set_nonblocking(sock);
			sockaddr_in6 addr{};
			addr.sin6_family = AF_INET6;
			addr.sin6_addr = in6addr_loopback;
			addr.sin6_port = 0;
			if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
			{
				wiiunet::udp::close_sock(sock);
				sock = wiiunet::udp::kBadSock;
				return false;
			}
			wiiunet::udp::SockLen sl = sizeof(addr);
			if (::getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &sl) != 0)
			{
				wiiunet::udp::close_sock(sock);
				sock = wiiunet::udp::kBadSock;
				return false;
			}
			port = ntohs(addr.sin6_port);
			worker = std::thread([this] {
				uint8_t buf[256]{};
				while (!stop.load(std::memory_order_acquire))
				{
					sockaddr_in6 from{};
					wiiunet::udp::SockLen fl = sizeof(from);
					const int n = ::recvfrom(
						sock, reinterpret_cast<char*>(buf), sizeof(buf), 0,
						reinterpret_cast<sockaddr*>(&from), &fl);
					if (n <= 0)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
						continue;
					}
					std::string token;
					if (!wiiunet::decode_probe6_request(buf, static_cast<size_t>(n), token))
						continue;
					rxRequests.fetch_add(1, std::memory_order_relaxed);
					wiiunet::Ipv6Endpoint seen{};
					std::memcpy(seen.addr.data(), &from.sin6_addr, 16u);
					seen.port = ntohs(from.sin6_port);
					seen.valid = true;
					std::array<uint8_t, wiiunet::kProbe6ReplyLen> reply{};
					if (wiiunet::encode_probe6_reply(seen, reply))
					{
						(void)::sendto(
							sock, reinterpret_cast<const char*>(reply.data()),
							static_cast<int>(reply.size()), 0,
							reinterpret_cast<const sockaddr*>(&from), fl);
					}
				}
			});
			return port != 0u;
		}

		void Stop()
		{
			stop.store(true, std::memory_order_release);
			if (worker.joinable())
				worker.join();
			if (sock != wiiunet::udp::kBadSock)
			{
				wiiunet::udp::close_sock(sock);
				sock = wiiunet::udp::kBadSock;
			}
		}

		~MockProbe6Server()
		{
			Stop();
		}
	};

	// 1. Loopback hosts, relay-only mode, and disable env strictly skip UPnP/PCP/NAT-PMP and WAN IPv6.
	void TestLoopbackAndPrivacyGuards()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;

		ScopedEnvOverride clearDisable1("SM4SHNET_DISABLE_NAT_TRAVERSAL", "");
		ScopedEnvOverride clearDisable2("FORGLORY_DISABLE_NAT_TRAVERSAL", "");
		ScopedEnvOverride clearLoopBind1("FORGLORY_LOOPBACK_BIND", "");
		ScopedEnvOverride clearLoopBind2("SM4SHNET_LOOPBACK_BIND", "");

		NAT_CHECK(IsLoopbackHostString("127.0.0.1"));
		NAT_CHECK(IsLoopbackHostString("127.0.42.9"));
		NAT_CHECK(IsLoopbackHostString("::1"));
		NAT_CHECK(IsLoopbackHostString("[::1]"));
		NAT_CHECK(IsLoopbackHostString("0:0:0:0:0:0:0:1"));
		NAT_CHECK(IsLoopbackHostString("::ffff:127.0.0.1"));
		NAT_CHECK(IsLoopbackHostString("localhost"));
		NAT_CHECK(IsLoopbackHostString("  LOCALHOST  "));
		NAT_CHECK(!IsLoopbackHostString("mm.4glory.gg"));
		NAT_CHECK(!IsLoopbackHostString("203.0.113.10"));
		NAT_CHECK(!IsLoopbackHostString("2001:db8::1"));
		NAT_CHECK(!IsLoopbackHostString(""));

		const uint32_t wanIp = MakeIpv4Be(203, 0, 113, 10);
		const uint32_t loopIp = MakeIpv4Be(127, 0, 0, 1);
		NAT_CHECK(!ShouldEnableNatTraversalForHost("127.0.0.1", loopIp, false, true));
		NAT_CHECK(!ShouldEnableNatTraversalForHost("localhost", wanIp, false, true));
		NAT_CHECK(!ShouldEnableNatTraversalForHost("::1", wanIp, false, true));
		NAT_CHECK(!ShouldEnableNatTraversalForHost("mm.4glory.gg", loopIp, false, true));
		NAT_CHECK(!ShouldEnableNatTraversalForHost("mm.4glory.gg", wanIp, true, true));
		NAT_CHECK(!ShouldEnableNatTraversalForHost("mm.4glory.gg", wanIp, false, false));
		NAT_CHECK(ShouldEnableNatTraversalForHost("mm.4glory.gg", wanIp, false, true));

		{
			ScopedEnvOverride envDis("FORGLORY_DISABLE_NAT_TRAVERSAL", "1");
			NAT_CHECK(!ShouldEnableNatTraversalForHost("mm.4glory.gg", wanIp, false, true));
		}

		// Loopback MM hosts MUST never start boot discovery, port mapping, or auto-probe6.
		for (const char* host : { "127.0.0.1", "::1", "localhost", "[::1]" })
		{
			NatTraversalManager mgr;
			NatTraversalConfig cfg{};
			cfg.mmHost = host;
			cfg.mmPort = 43113u;
			cfg.relayOnly = false;
			cfg.enableNatTraversal = true;
			mgr.Init(cfg);
			NAT_CHECK(mgr.IsInitialized());
			NAT_CHECK(mgr.IsLoopbackTarget());
			NAT_CHECK(!mgr.IsNatTraversalActive());
			NAT_CHECK(!mgr.IsBootDiscoveryStarted());
			NAT_CHECK(mgr.Probe6WasSkipped());
			NAT_CHECK(!mgr.MapUdpPort(45100u, loopIp, 50u));
			NAT_CHECK(!mgr.NatStatus().mapped);
			NAT_CHECK(!mgr.LocalIpv6().valid);
			mgr.Shutdown();
		}

		// Relay-only privacy mode MUST skip all NAT traversal and IPv6 probing even on public host.
		{
			NatTraversalManager mgr;
			NatTraversalConfig cfg{};
			cfg.mmHost = "mm.4glory.gg";
			cfg.mmPort = 43113u;
			cfg.relayOnly = true;
			cfg.enableNatTraversal = true;
			mgr.Init(cfg);
			NAT_CHECK(!mgr.IsLoopbackTarget());
			NAT_CHECK(!mgr.IsNatTraversalActive());
			NAT_CHECK(!mgr.IsBootDiscoveryStarted());
			NAT_CHECK(mgr.Probe6WasSkipped());
			NAT_CHECK(!mgr.MapUdpPort(45100u, wanIp, 50u));
			mgr.Shutdown();
		}
		std::printf("  [PASS] 1. Loopback & IP-privacy NAT traversal guards\n");
	}

	// 2. UPnP pre-MM mapping, clean unmap on shutdown, and DS-Lite carrier_changed_port_dslite detection.
	void TestUpnpMappingUnmapAndDsLiteDetection()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;

		ScopedEnvOverride clearDisable1("SM4SHNET_DISABLE_NAT_TRAVERSAL", "");
		ScopedEnvOverride clearDisable2("FORGLORY_DISABLE_NAT_TRAVERSAL", "");
		ScopedEnvOverride clearLoopBind1("FORGLORY_LOOPBACK_BIND", "");
		ScopedEnvOverride clearLoopBind2("SM4SHNET_LOOPBACK_BIND", "");

		// 2a. Normal UPnP IGD: maps port cleanly, reports public IPv4 (no DS-Lite), unmaps on UnmapUdpPort().
		{
			MockUpnpIgdServer igd;
			igd.failAddMapping = false;
			igd.externalIp = "203.0.113.10";
			NAT_CHECK(igd.Start());

			NatTraversalManager mgr;
			NatTraversalConfig cfg{};
			cfg.mmHost = "127.0.0.1";
			cfg.mmPort = 43113u;
			cfg.useTestNatOverrides = true;
			cfg.disableSharedBootDiscovery = true;
			cfg.testNatOverrides.enable_upnp = true;
			cfg.testNatOverrides.upnp_service.service_type = "urn:schemas-upnp-org:service:WANIPConnection:1";
			cfg.testNatOverrides.upnp_service.control_url =
				"http://127.0.0.1:" + std::to_string(igd.port) + "/ctl/IPConn";
			cfg.testNatOverrides.upnp_lan_ip = "192.168.1.50";
			cfg.testNatOverrides.op_timeout_ms = 400u;

			mgr.Init(cfg);
			NAT_CHECK(mgr.MapUdpPort(45110u, 0u, 1500u));
			const auto st = mgr.NatStatus();
			NAT_CHECK(st.discovery_done);
			NAT_CHECK(st.mapped);
			NAT_CHECK(st.method == wiiunet::NatMappingMethod::kUpnpIgd);
			NAT_CHECK(st.external_port == 45110u);
			NAT_CHECK(!st.router_has_no_ipv4);
			NAT_CHECK(!st.external_ip_is_private);
			NAT_CHECK(igd.addCalls.load() >= 1);

			const uint32_t pubIp = MakeIpv4Be(203, 0, 113, 10);
			const auto dsSame = mgr.EvaluateDsLite(45110u, pubIp, 45110u);
			NAT_CHECK(!dsSame.carrierChangedPortDslite);
			// Public WAN IP matches MM observed IP -> home symmetric NAT (NOT DS-Lite).
			const auto dsDiff = mgr.EvaluateDsLite(45110u, pubIp, 52000u);
			NAT_CHECK(!dsDiff.carrierChangedPortDslite);

			mgr.UnmapUdpPort();
			NAT_CHECK(mgr.MappedPort() == 0u);
			NAT_CHECK(igd.deleteCalls.load() >= 1);
			mgr.Shutdown();
		}

		// 2b. DS-Lite AFTR IGD: AddPortMapping fails and GetExternalIPAddress returns "" or "0.0.0.0".
		for (const char* emptyExt : { "", "0.0.0.0" })
		{
			MockUpnpIgdServer igd;
			igd.failAddMapping = true;
			igd.externalIp = emptyExt;
			NAT_CHECK(igd.Start());

			NatTraversalManager mgr;
			NatTraversalConfig cfg{};
			cfg.mmHost = "127.0.0.1";
			cfg.mmPort = 43113u;
			cfg.useTestNatOverrides = true;
			cfg.disableSharedBootDiscovery = true;
			cfg.testNatOverrides.enable_upnp = true;
			cfg.testNatOverrides.upnp_service.service_type = "urn:schemas-upnp-org:service:WANIPConnection:1";
			cfg.testNatOverrides.upnp_service.control_url =
				"http://127.0.0.1:" + std::to_string(igd.port) + "/ctl/IPConn";
			cfg.testNatOverrides.upnp_lan_ip = "192.168.1.50";
			cfg.testNatOverrides.op_timeout_ms = 400u;

			mgr.Init(cfg);
			NAT_CHECK(mgr.MapUdpPort(45111u, 0u, 1500u));
			const auto st = mgr.NatStatus();
			NAT_CHECK(st.discovery_done);
			NAT_CHECK(!st.mapped);
			NAT_CHECK(st.igd_found);
			NAT_CHECK(st.router_has_no_ipv4);

			const uint32_t aftrPublicIp = MakeIpv4Be(198, 51, 100, 44);
			const auto dsHit = mgr.EvaluateDsLite(45111u, aftrPublicIp, 59123u);
			NAT_CHECK(dsHit.routerHasNoIpv4);
			NAT_CHECK(dsHit.observedPortChanged);
			NAT_CHECK(dsHit.carrierChangedPortDslite);

			// Preserved port does not need peer-first holdback.
			const auto dsPreserved = mgr.EvaluateDsLite(45111u, aftrPublicIp, 45111u);
			NAT_CHECK(!dsPreserved.carrierChangedPortDslite);

			// Verify ApplyToWiiuNetConfig forwards carrierChangedPortDslite + peerFirstWaitMs=1000ms.
			smash4_online::MatchAssignment ma{};
			ma.match_id = 800u;
			ma.local_slot = 0u;
			ma.num_players = 2u;
			ma.self_observed_ext_ipv4_be = aftrPublicIp;
			ma.self_observed_ext_port = 59123u;
			smash4_online::MatchedPeerInfo p1{};
			p1.slot = 1u;
			p1.ext_ipv4_be = MakeIpv4Be(203, 0, 113, 88);
			p1.ext_port = 40100u;
			ma.peers.push_back(p1);

			Rollback::WiiuNetConfig wcfg{};
			wcfg.localSlot = 0;
			wcfg.numPlayers = 2;
			mgr.ApplyToWiiuNetConfig(wcfg, &ma, 45111u, false);
			NAT_CHECK(wcfg.carrierChangedPortDslite);
			NAT_CHECK(wcfg.peerFirstWaitMs == 1000u);
			NAT_CHECK(wcfg.mmObservedIpv4Be == aftrPublicIp);
			NAT_CHECK(wcfg.mmObservedPort == 59123u);

			mgr.Shutdown();
		}

		// 2c. CGNAT / private WAN IP (100.64.25.8) + carrier-changed port -> triggers DS-Lite holdback.
		{
			MockUpnpIgdServer igd;
			igd.failAddMapping = false;
			igd.externalIp = "100.64.25.8";
			NAT_CHECK(igd.Start());

			NatTraversalManager mgr;
			NatTraversalConfig cfg{};
			cfg.mmHost = "127.0.0.1";
			cfg.mmPort = 43113u;
			cfg.useTestNatOverrides = true;
			cfg.disableSharedBootDiscovery = true;
			cfg.testNatOverrides.enable_upnp = true;
			cfg.testNatOverrides.upnp_service.service_type = "urn:schemas-upnp-org:service:WANIPConnection:1";
			cfg.testNatOverrides.upnp_service.control_url =
				"http://127.0.0.1:" + std::to_string(igd.port) + "/ctl/IPConn";
			cfg.testNatOverrides.upnp_lan_ip = "192.168.1.50";
			cfg.testNatOverrides.op_timeout_ms = 400u;

			mgr.Init(cfg);
			NAT_CHECK(mgr.MapUdpPort(45112u, 0u, 1500u));
			const auto st = mgr.NatStatus();
			NAT_CHECK(st.mapped);
			NAT_CHECK(st.external_ip_is_private);

			const uint32_t cgnatPublicIp = MakeIpv4Be(198, 51, 100, 99);
			const auto dsCgnat = mgr.EvaluateDsLite(45112u, cgnatPublicIp, 61001u);
			NAT_CHECK(dsCgnat.routerExternalIpPrivate);
			NAT_CHECK(dsCgnat.doubleNatDetected);
			NAT_CHECK(dsCgnat.observedPortChanged);
			NAT_CHECK(dsCgnat.carrierChangedPortDslite);

			// Loopback / relayOnly override MUST strictly suppress DS-Lite holdback.
			DsLiteDetectionInput loopIn{};
			loopIn.natStatus = st;
			loopIn.localUdpPort = 45112u;
			loopIn.mmObservedIpv4Be = cgnatPublicIp;
			loopIn.mmObservedPort = 61001u;
			loopIn.isLoopback = true;
			NAT_CHECK(!EvaluateDsLiteCarrierPortChange(loopIn).carrierChangedPortDslite);
			loopIn.isLoopback = false;
			loopIn.relayOnly = true;
			NAT_CHECK(!EvaluateDsLiteCarrierPortChange(loopIn).carrierChangedPortDslite);

			mgr.Shutdown();
		}

		// 2d. Loopback mock RFC 6886 NAT-PMP server: verifies 3-way race winner natpmp=ok & clean unmap (lifetime=0).
		{
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock pmpSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			NAT_CHECK(pmpSock != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(pmpSock);
			sockaddr_in pmpAddr{};
			pmpAddr.sin_family = AF_INET;
			pmpAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			pmpAddr.sin_port = 0;
			NAT_CHECK(::bind(pmpSock, reinterpret_cast<const sockaddr*>(&pmpAddr), sizeof(pmpAddr)) == 0);
			wiiunet::udp::SockLen sl = sizeof(pmpAddr);
			NAT_CHECK(::getsockname(pmpSock, reinterpret_cast<sockaddr*>(&pmpAddr), &sl) == 0);
			const uint16_t pmpPort = ntohs(pmpAddr.sin_port);

			std::atomic<bool> stopPmp{ false };
			std::atomic<int> mapReqs{ 0 };
			std::atomic<int> unmapReqs{ 0 };
			std::thread pmpThread([&] {
				uint8_t rx[64]{};
				while (!stopPmp.load(std::memory_order_acquire))
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen fl = sizeof(from);
					const int n = ::recvfrom(pmpSock, reinterpret_cast<char*>(rx), sizeof(rx), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fl);
					if (n <= 0)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
						continue;
					}
					if (n == 2 && rx[0] == 0u && rx[1] == 0u)
					{
						// External address response (12B): ver=0, op=128, res=0, epoch=100, ip=203.0.113.77
						uint8_t resp[12]{ 0u, 128u, 0u, 0u, 0u, 0u, 0u, 100u, 203u, 0u, 113u, 77u };
						(void)::sendto(pmpSock, reinterpret_cast<const char*>(resp), sizeof(resp), 0,
						               reinterpret_cast<const sockaddr*>(&from), fl);
					}
					else if (n == 12 && rx[0] == 0u && rx[1] == 1u)
					{
						const uint16_t intPort = static_cast<uint16_t>((rx[4] << 8) | rx[5]);
						const uint16_t extPort = static_cast<uint16_t>((rx[6] << 8) | rx[7]);
						const uint32_t life = (static_cast<uint32_t>(rx[8]) << 24) |
						                      (static_cast<uint32_t>(rx[9]) << 16) |
						                      (static_cast<uint32_t>(rx[10]) << 8) |
						                      static_cast<uint32_t>(rx[11]);
						if (life == 0u)
							unmapReqs.fetch_add(1, std::memory_order_relaxed);
						else
							mapReqs.fetch_add(1, std::memory_order_relaxed);
						const uint16_t mappedExt = (extPort != 0u) ? extPort : intPort;
						uint8_t resp[16]{
							0u, 129u, 0u, 0u, 0u, 0u, 0u, 100u,
							static_cast<uint8_t>(intPort >> 8), static_cast<uint8_t>(intPort & 0xFFu),
							static_cast<uint8_t>(mappedExt >> 8), static_cast<uint8_t>(mappedExt & 0xFFu),
							rx[8], rx[9], rx[10], rx[11]
						};
						(void)::sendto(pmpSock, reinterpret_cast<const char*>(resp), sizeof(resp), 0,
						               reinterpret_cast<const sockaddr*>(&from), fl);
					}
				}
			});

			NatTraversalManager mgr;
			NatTraversalConfig cfg{};
			cfg.mmHost = "127.0.0.1";
			cfg.mmPort = 43113u;
			cfg.useTestNatOverrides = true;
			cfg.disableSharedBootDiscovery = true;
			cfg.testNatOverrides.enable_natpmp = true;
			cfg.testNatOverrides.natpmp_gateway_be = MakeIpv4Be(127, 0, 0, 1);
			cfg.testNatOverrides.natpmp_server_port = pmpPort;
			cfg.testNatOverrides.op_timeout_ms = 400u;

			mgr.Init(cfg);
			NAT_CHECK(mgr.MapUdpPort(45113u, 0u, 1500u));
			const auto st = mgr.NatStatus();
			NAT_CHECK(st.discovery_done);
			NAT_CHECK(st.mapped);
			NAT_CHECK(st.method == wiiunet::NatMappingMethod::kNatPmp);
			NAT_CHECK(st.external_port == 45113u);
			NAT_CHECK(mapReqs.load() >= 1);

			const auto diag = mgr.BuildRouteDiagnostic(
				wiiunet::RelayRouteKind::kDirectP2P, 18, nullptr, false, false);
			const std::string line = FormatRouteDiagnosticLog(diag);
			NAT_CHECK(line.find("upnp=none natpmp=ok") != std::string::npos);

			mgr.UnmapUdpPort();
			NAT_CHECK(unmapReqs.load() >= 1);
			mgr.Shutdown();

			stopPmp.store(true, std::memory_order_release);
			pmpThread.join();
			wiiunet::udp::close_sock(pmpSock);
		}

		std::printf("  [PASS] 2. UPnP/NAT-PMP pre-MM map/unmap & DS-Lite carrier_changed_port_dslite detection\n");
	}

	// 3. SM46 Ipv6ProbeClient populates local_ipv6 -> SM4M packets -> WiiuNetConfig::{bindHost6, externalPort6}.
	void TestIpv6Probe6ToSm4mAndWiiuNetConfig()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;

		MockProbe6Server probe6Srv;
		if (!probe6Srv.Start())
		{
			std::printf("  [SKIP] 3. OS has no IPv6 loopback support\n");
			return;
		}

		NatTraversalManager mgr;
		NatTraversalConfig cfg{};
		cfg.mmHost = "127.0.0.1";
		cfg.mmPort = 43113u;
		cfg.probe6Host = "::1";
		cfg.probe6Port = probe6Srv.port;
		cfg.disableSharedBootDiscovery = true;

		mgr.Init(cfg);
		NAT_CHECK(!mgr.Probe6WasSkipped());
		NAT_CHECK(mgr.WaitProbe6Reply(1500u));
		(void)mgr.Poll();

		const uint16_t probedPort = mgr.Probe6BoundPort();
		NAT_CHECK(probedPort != 0u);
		NAT_CHECK(probe6Srv.rxRequests.load() >= 1);

		const auto v6Ep = mgr.LocalIpv6();
		NAT_CHECK(v6Ep.valid);
		NAT_CHECK(v6Ep.port == probedPort);
		NAT_CHECK(wiiunet::is_ipv6_loopback(v6Ep.addr));

		// Verify SM4M QueueJoin / RoomCreate / RoomJoin wire round-trip carries local_ipv6!
		const auto mmV6 = mgr.LocalIpv6ForMm();
		NAT_CHECK(mmV6.valid);
		NAT_CHECK(mmV6.port == probedPort);
		NAT_CHECK(mmV6.addr == v6Ep.addr);

		for (auto msgType : { smash4_online::MmMsgType::kQueueJoin,
		                      smash4_online::MmMsgType::kRoomCreate,
		                      smash4_online::MmMsgType::kRoomJoin })
		{
			smash4_online::MmPacket pkt{};
			pkt.type = msgType;
			pkt.client_id = 0x123456789ABCDEF0ull;
			pkt.queue_mode = smash4_online::MatchQueueMode::kForGlory1v1;
			pkt.max_players = 2u;
			pkt.region = "eu-west";
			pkt.player_tag = "Ipv6Test";
			pkt.room_code = "ABCD";
			pkt.local_ipv4_be = MakeIpv4Be(192, 168, 1, 20);
			pkt.local_port = 45200u;
			pkt.local_ipv6 = mmV6;

			std::vector<uint8_t> wire;
			NAT_CHECK(smash4_online::encode_mm_packet(pkt, wire));
			smash4_online::MmPacket dec{};
			NAT_CHECK(smash4_online::decode_mm_packet(wire.data(), wire.size(), dec));
			NAT_CHECK((dec.flags & smash4_online::kMmFlagHasIpv6) != 0u);
			NAT_CHECK(dec.local_ipv6.valid);
			NAT_CHECK(dec.local_ipv6.port == probedPort);
			NAT_CHECK(dec.local_ipv6.addr == mmV6.addr);
		}

		// Verify ApplyToWiiuNetConfig forwards bindHost6, externalPort6, relayPeerTargets (WAN+LAN+IPv6), mmObserved*.
		smash4_online::MatchAssignment ma{};
		ma.match_id = 4242u;
		ma.local_slot = 0u;
		ma.num_players = 2u;
		ma.connect_token = 0x46474C4F52590001ull;
		ma.self_observed_ext_ipv4_be = MakeIpv4Be(198, 51, 100, 10);
		ma.self_observed_ext_port = 45200u;

		smash4_online::MatchedPeerInfo peer{};
		peer.slot = 1u;
		peer.ext_ipv4_be = MakeIpv4Be(203, 0, 113, 20);
		peer.ext_port = 45201u;
		peer.lan_ipv4_be = MakeIpv4Be(192, 168, 1, 55);
		peer.lan_port = 45201u;
		peer.ipv6.addr = mmV6.addr;
		peer.ipv6.port = 46666u;
		peer.ipv6.valid = true;
		ma.peers.push_back(peer);

		Rollback::WiiuNetConfig wcfg{};
		wcfg.localSlot = 0;
		wcfg.numPlayers = 2;
		wcfg.connectToken = ma.connect_token;
		mgr.ApplyToWiiuNetConfig(wcfg, &ma, 45200u, /*releaseProbe6Socket=*/true);

		NAT_CHECK(wcfg.bindHost6 == "::1");
		NAT_CHECK(wcfg.externalPort6 == probedPort);
		NAT_CHECK(wcfg.mmObservedIpv4Be == ma.self_observed_ext_ipv4_be);
		NAT_CHECK(wcfg.mmObservedPort == ma.self_observed_ext_port);
		NAT_CHECK(wcfg.relayPeerTargets.size() == 1u);
		if (wcfg.relayPeerTargets.size() == 1u)
		{
			const auto& t = wcfg.relayPeerTargets[0];
			NAT_CHECK(t.slot == 1);
			NAT_CHECK(t.external_host == "203.0.113.20");
			NAT_CHECK(t.external_port == 45201u);
			NAT_CHECK(t.lan_host == "192.168.1.55");
			NAT_CHECK(t.lan_port == 45201u);
			NAT_CHECK(t.ipv6_host == "::1");
			NAT_CHECK(t.ipv6_port == 46666u);
		}

		// Verify released probe6 port is actually free to be rebound immediately by RelayClient!
		wiiunet::udp::UdpSock rebind = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
		NAT_CHECK(rebind != wiiunet::udp::kBadSock);
		if (rebind != wiiunet::udp::kBadSock)
		{
			int one = 1;
			::setsockopt(rebind, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
			sockaddr_in6 b6{};
			b6.sin6_family = AF_INET6;
			b6.sin6_addr = in6addr_loopback;
			b6.sin6_port = htons(probedPort);
			NAT_CHECK(::bind(rebind, reinterpret_cast<const sockaddr*>(&b6), sizeof(b6)) == 0);
			wiiunet::udp::close_sock(rebind);
		}

		mgr.Shutdown();
		std::printf("  [PASS] 3. SM46 Ipv6ProbeClient -> SM4M wire -> WiiuNetConfig bindHost6/externalPort6\n");
	}

	// 4. Structured [4GloryNet] route=... telemetry formatting, transition tracker, and ZERO raw IP leakage.
	void TestRouteDiagnosticFormatAndZeroIpLeak()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;

		const std::regex ipv4Regex(R"(\b\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}\b)");
		const std::regex ipv6Regex(R"([0-9a-fA-F]{1,4}:[0-9a-fA-F:]{2,})");

		// 4a. Direct IPv4 + UPnP ok + IPv6 ok + dslite=0
		{
			RouteDiagnosticSnapshot s{};
			s.route = wiiunet::RelayRouteKind::kDirectP2P;
			s.rttMs = 24;
			s.natStatus.discovery_done = true;
			s.natStatus.mapped = true;
			s.natStatus.method = wiiunet::NatMappingMethod::kUpnpIgd;
			s.natStatus.external_ip = "203.0.113.42"; // MUST NEVER appear in output!
			s.ipv6Ready = true;
			s.dslite = false;
			s.peerHasIpv6 = true;
			s.peerHasIpv4Cand = true;

			const std::string line = FormatRouteDiagnosticLog(s);
			NAT_CHECK(line == "[4GloryNet] route=direct-v4 rtt=24ms upnp=ok natpmp=none ipv6=ok dslite=0 peer_v6=1 v4_cand=1");
			NAT_CHECK(line.find("203.0.113.42") == std::string::npos);
			NAT_CHECK(!std::regex_search(line, ipv4Regex));
			NAT_CHECK(!std::regex_search(line, ipv6Regex));
		}

		// 4b. Direct IPv6 + DS-Lite IGD no-v4 + switched=1
		{
			RouteDiagnosticSnapshot s{};
			s.route = wiiunet::RelayRouteKind::kDirectIPv6;
			s.rttMs = 19;
			s.natStatus.discovery_done = true;
			s.natStatus.igd_found = true;
			s.natStatus.router_has_no_ipv4 = true;
			s.ipv6Ready = true;
			s.dslite = true;
			s.peerHasIpv6 = true;
			s.peerHasIpv4Cand = false;
			s.switched = true;

			const std::string line = FormatRouteDiagnosticLog(s);
			NAT_CHECK(line == "[4GloryNet] route=direct-v6 rtt=19ms upnp=no-v4 natpmp=none ipv6=ok dslite=1 peer_v6=1 v4_cand=0 switched=1");
			NAT_CHECK(!std::regex_search(line, ipv4Regex));
			NAT_CHECK(!std::regex_search(line, ipv6Regex));
		}

		// 4c. Relay fallback + PCP mapped + IPv6 cf-proxy
		{
			RouteDiagnosticSnapshot s{};
			s.route = wiiunet::RelayRouteKind::kRegionalRelay;
			s.rttMs = 172;
			s.natStatus.discovery_done = true;
			s.natStatus.mapped = true;
			s.natStatus.method = wiiunet::NatMappingMethod::kPcp;
			s.natStatus.external_ip = "100.64.0.9";
			s.ipv6CloudflareProxy = true;
			s.dslite = true;

			const std::string line = FormatRouteDiagnosticLog(s);
			NAT_CHECK(line == "[4GloryNet] route=relay rtt=172ms upnp=none natpmp=pcp ipv6=cf-proxy dslite=1 peer_v6=0 v4_cand=0");
			NAT_CHECK(line.find("100.64.0.9") == std::string::npos);
			NAT_CHECK(!std::regex_search(line, ipv4Regex));
		}

		// 4d. Loopback / skipped NAT + unmeasured RTT
		{
			RouteDiagnosticSnapshot s{};
			s.route = wiiunet::RelayRouteKind::kDirectP2P;
			s.rttMs = -1;
			s.natSkipped = true;
			s.ipv6Skipped = true;
			s.dslite = false;

			const std::string line = FormatRouteDiagnosticLog(s);
			NAT_CHECK(line == "[4GloryNet] route=direct-v4 rtt=na upnp=skip natpmp=skip ipv6=skip dslite=0 peer_v6=0 v4_cand=0");
		}

		// 4e. RouteLogTracker deduplication and transition detection
		{
			RouteLogTracker tr;
			bool sw = false;
			NAT_CHECK(!tr.ShouldLogTransition(wiiunet::RelayRouteKind::kUnconnected, sw));
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kRegionalRelay, sw));
			NAT_CHECK(!sw);
			NAT_CHECK(!tr.ShouldLogTransition(wiiunet::RelayRouteKind::kRegionalRelay, sw));
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kDirectP2P, sw));
			NAT_CHECK(sw);
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kDirectIPv6, sw));
			NAT_CHECK(sw);
			tr.Reset();
			NAT_CHECK(tr.LastLoggedRoute() == wiiunet::RelayRouteKind::kUnconnected);
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kDirectP2P, sw));
			NAT_CHECK(!sw);
		}

		std::printf("  [PASS] 4. [4GloryNet] route diagnostic telemetry, transitions & zero-IP guarantee\n");
	}

	// 5. End-to-end WiiuNetAdapter IPv6 direct P2P + CoreBackendTransport handover enrichment & route log emission.
	void TestLiveIpv6AdapterAndCoreBackendTransportWiring()
	{
		// 5a. Live 2P IPv6 direct P2P handshake through WiiuNetAdapter (RelayPolicy::kDirectOnly over ::1).
		wiiunet::udp::ensure_wsa();
		wiiunet::udp::UdpSock probeSock = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
		bool hasIpv6Loopback = false;
		uint16_t p0v6 = 0u;
		uint16_t p1v6 = 0u;
		if (probeSock != wiiunet::udp::kBadSock)
		{
			auto allocFreeV6Port = []() -> uint16_t {
				wiiunet::udp::UdpSock s = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
				if (s == wiiunet::udp::kBadSock)
					return 0u;
				int one = 1;
				::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
				sockaddr_in6 a{};
				a.sin6_family = AF_INET6;
				a.sin6_addr = in6addr_loopback;
				a.sin6_port = 0;
				uint16_t port = 0u;
				if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0)
				{
					wiiunet::udp::SockLen sl = sizeof(a);
					if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &sl) == 0)
						port = ntohs(a.sin6_port);
				}
				wiiunet::udp::close_sock(s);
				return port;
			};
			wiiunet::udp::close_sock(probeSock);
			p0v6 = allocFreeV6Port();
			p1v6 = allocFreeV6Port();
			hasIpv6Loopback = (p0v6 != 0u && p1v6 != 0u && p0v6 != p1v6);
		}

		if (hasIpv6Loopback)
		{
			Rollback::WiiuNetConfig c0{};
			c0.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			c0.sessionId = 0x46470006u;
			c0.localSlot = 0;
			c0.numPlayers = 2;
			c0.bindHost = "127.0.0.1";
			c0.bindHost6 = "::1";
			c0.externalPort6 = p0v6;
			c0.connectToken = 0xABCDEF0123456789ull;
			c0.handshakeTimeoutMs = 5000u;
			c0.enableUpnpNatpmp = false;
			c0.relayPeerTargets.push_back(wiiunet::RelayPeerTarget{ 1, "", 0u, "", 0u, "::1", p1v6 });

			Rollback::WiiuNetConfig c1 = c0;
			c1.localSlot = 1;
			c1.externalPort6 = p1v6;
			c1.relayPeerTargets.clear();
			c1.relayPeerTargets.push_back(wiiunet::RelayPeerTarget{ 0, "", 0u, "", 0u, "::1", p0v6 });

			Rollback::WiiuNetAdapter a0;
			Rollback::WiiuNetAdapter a1;
			std::string err0;
			std::string err1;
			std::atomic<bool> ok0{ false };
			std::atomic<bool> ok1{ false };

			std::thread t0([&] { ok0.store(a0.Start(c0, err0), std::memory_order_release); });
			std::thread t1([&] { ok1.store(a1.Start(c1, err1), std::memory_order_release); });
			t0.join();
			t1.join();

			if (!ok0.load() || !ok1.load())
				std::fprintf(stderr, "IPv6 adapter connect errors: p0='%s' p1='%s'\n", err0.c_str(), err1.c_str());
			NAT_CHECK(ok0.load());
			NAT_CHECK(ok1.load());
			NAT_CHECK(a0.RelayActive());
			NAT_CHECK(a1.RelayActive());
			NAT_CHECK(a0.ExternalBoundPort6() == p0v6);
			NAT_CHECK(a1.ExternalBoundPort6() == p1v6);
			NAT_CHECK(a0.PeerRoute(1) == wiiunet::RelayRouteKind::kDirectIPv6);
			NAT_CHECK(a0.PeerUsingIpv6(1));
			NAT_CHECK(a1.PeerRoute(0) == wiiunet::RelayRouteKind::kDirectIPv6);
			NAT_CHECK(a1.PeerUsingIpv6(0));

			a0.Shutdown();
			a1.Shutdown();
		}

		// 5b. CoreBackend::ConfigureWiiuNetHandover + ConnectHandoverPreMatch emits [4GloryNet] route=... log!
		{
			std::mutex logMtx;
			std::vector<std::string> logs;
			BrawlOnlineCore::HostCallbacks cb{};
			cb.onScreenMessage = [&](const std::string& text, uint32_t, uint32_t) {
				std::lock_guard lk(logMtx);
				logs.push_back(text);
			};

			const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_traversal_wiring_test_5b";
			std::error_code ec;
			std::filesystem::remove_all(tmpDir, ec);
			std::filesystem::create_directories(tmpDir, ec);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg", cb);

			// Allocate 2 free loopback UDP ports for direct 2P handover connection.
			auto allocFreeV4Port = []() -> uint16_t {
				wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				if (s == wiiunet::udp::kBadSock)
					return 0u;
				sockaddr_in a{};
				a.sin_family = AF_INET;
				a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				a.sin_port = 0;
				uint16_t port = 0u;
				if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0)
				{
					wiiunet::udp::SockLen sl = sizeof(a);
					if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &sl) == 0)
						port = ntohs(a.sin_port);
				}
				wiiunet::udp::close_sock(s);
				return port;
			};

			const uint16_t port0 = allocFreeV4Port();
			const uint16_t port1 = allocFreeV4Port();
			NAT_CHECK(port0 != 0u && port1 != 0u && port0 != port1);

			// Remote peer runs on standalone WiiuNetAdapter; local peer runs through CoreBackendTransport.
			Rollback::WiiuNetConfig remoteCfg{};
			remoteCfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			remoteCfg.sessionId = 777u;
			remoteCfg.localSlot = 1;
			remoteCfg.numPlayers = 2;
			remoteCfg.bindHost = "127.0.0.1";
			remoteCfg.listenPort = port1;
			remoteCfg.handshakeTimeoutMs = 5000u;
			remoteCfg.peers.push_back(wiiunet::PeerEndpoint{ 0, "127.0.0.1", port0 });

			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "777";
			ho.localSlot = 0;
			ho.localPort = port0;
			ho.isHost = true;
			ho.connectToken = 0x55AA112233445566ull;
			BrawlOnlineCore::MatchedPlayer mp0{};
			mp0.slot = 0;
			mp0.isLocal = true;
			mp0.displayName = "LocalP1";
			BrawlOnlineCore::MatchedPlayer mp1{};
			mp1.slot = 1;
			mp1.isLocal = false;
			mp1.displayName = "RemoteP2";
			mp1.endpointIp = "127.0.0.1";
			mp1.endpointPort = port1;
			mp1.lanIp = "127.0.0.1";
			mp1.lanPort = port1;
			ho.players = { mp0, mp1 };

			std::string cfgErr;
			NAT_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

			Rollback::WiiuNetAdapter remoteAdapter;
			std::string remErr;
			std::atomic<bool> remOk{ false };
			std::thread remThread([&] { remOk.store(remoteAdapter.Start(remoteCfg, remErr), std::memory_order_release); });
			const bool locOk = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(5000u);
			remThread.join();

			NAT_CHECK(locOk);
			NAT_CHECK(remOk.load());

			bool foundRouteLog = false;
			const std::regex ipv4Regex(R"(\b\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}\b)");
			{
				std::lock_guard lk(logMtx);
				for (const auto& l : logs)
				{
					if (l.find("[4GloryNet] route=direct-v4") != std::string::npos)
					{
						foundRouteLog = true;
						NAT_CHECK(l.find("upnp=skip") != std::string::npos);
						NAT_CHECK(l.find("natpmp=skip") != std::string::npos);
						NAT_CHECK(l.find("ipv6=skip") != std::string::npos);
						NAT_CHECK(l.find("dslite=0") != std::string::npos);
						NAT_CHECK(!std::regex_search(l, ipv4Regex));
					}
				}
			}
			NAT_CHECK(foundRouteLog);

			remoteAdapter.Shutdown();
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::CoreBackend::Shutdown();
			std::filesystem::remove_all(tmpDir, ec);
		}

		std::printf("  [PASS] 5. Live IPv6 WiiuNetAdapter P2P & CoreBackendTransport route log emission\n");
	}

	// 6. Live mock SM4R relay: relayOnly forces route=relay with 0 direct punches, while kAuto prefers direct P2P.
	void TestRelayOnlyPrivacyAndAutoDirectRouteTelemetry()
	{
		wiiunet::udp::ensure_wsa();
		wiiunet::udp::UdpSock relaySock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		NAT_CHECK(relaySock != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(relaySock);
		sockaddr_in raddr{};
		raddr.sin_family = AF_INET;
		raddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		raddr.sin_port = 0;
		NAT_CHECK(::bind(relaySock, reinterpret_cast<const sockaddr*>(&raddr), sizeof(raddr)) == 0);
		wiiunet::udp::SockLen rlen = sizeof(raddr);
		NAT_CHECK(::getsockname(relaySock, reinterpret_cast<sockaddr*>(&raddr), &rlen) == 0);
		const uint16_t relayPort = ntohs(raddr.sin_port);

		std::atomic<bool> stopRelay{ false };
		std::thread relayThread([&] {
			std::array<sockaddr_in, 2> slotAddrs{};
			std::array<bool, 2> slotKnown{ false, false };
			uint8_t rx[1500]{};
			while (!stopRelay.load(std::memory_order_acquire))
			{
				sockaddr_in from{};
				wiiunet::udp::SockLen fl = sizeof(from);
				const int n = ::recvfrom(relaySock, reinterpret_cast<char*>(rx), sizeof(rx), 0,
				                         reinterpret_cast<sockaddr*>(&from), &fl);
				if (n <= 0)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
					continue;
				}
				wiiunet::RelayPacket pkt{};
				if (!wiiunet::decode_relay_packet(rx, static_cast<size_t>(n), pkt))
					continue;
				if (pkt.type == wiiunet::RelayMsgType::kRelayRegister && pkt.slot < 2u)
				{
					slotAddrs[pkt.slot] = from;
					slotKnown[pkt.slot] = true;
					wiiunet::RelayPacket ack{};
					ack.type = wiiunet::RelayMsgType::kRelayRegisterAck;
					ack.match_id = pkt.match_id;
					ack.token = pkt.token;
					ack.slot = pkt.slot;
					ack.status = 0u;
					ack.observed_ipv4_be = from.sin_addr.s_addr;
					ack.observed_port = ntohs(from.sin_port);
					std::vector<uint8_t> out;
					if (wiiunet::encode_relay_packet(ack, out))
					{
						(void)::sendto(relaySock, reinterpret_cast<const char*>(out.data()),
						               static_cast<int>(out.size()), 0,
						               reinterpret_cast<const sockaddr*>(&from), fl);
					}
				}
				else if (pkt.type == wiiunet::RelayMsgType::kRelayData && pkt.slot < 2u)
				{
					slotAddrs[pkt.slot] = from;
					slotKnown[pkt.slot] = true;
					const uint8_t dst = (pkt.dst_slot < 2u) ? pkt.dst_slot : static_cast<uint8_t>(1u - pkt.slot);
					if (slotKnown[dst])
					{
						(void)::sendto(relaySock, reinterpret_cast<const char*>(rx), n, 0,
						               reinterpret_cast<const sockaddr*>(&slotAddrs[dst]),
						               static_cast<wiiunet::udp::SockLen>(sizeof(sockaddr_in)));
					}
				}
			}
		});

		// 6a. relayOnly=true: zero direct punches, connects cleanly via relay, emits [4GloryNet] route=relay!
		{
			std::mutex logMtx;
			std::vector<std::string> logs;
			BrawlOnlineCore::HostCallbacks cb{};
			cb.onScreenMessage = [&](const std::string& text, uint32_t, uint32_t) {
				std::lock_guard lk(logMtx);
				logs.push_back(text);
			};

			const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_traversal_wiring_test_6a";
			std::error_code ec;
			std::filesystem::remove_all(tmpDir, ec);
			std::filesystem::create_directories(tmpDir, ec);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg", cb);

			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "9001";
			ho.localSlot = 0;
			ho.isHost = true;
			ho.relayHost = "127.0.0.1";
			ho.relayPort = relayPort;
			ho.relayToken = 0x1122334455667788ull;
			ho.connectToken = 0x8877665544332211ull;
			ho.relayOnly = true;
			BrawlOnlineCore::MatchedPlayer p0{};
			p0.slot = 0;
			p0.isLocal = true;
			p0.displayName = "PrivP1";
			BrawlOnlineCore::MatchedPlayer p1{};
			p1.slot = 1;
			p1.isLocal = false;
			p1.displayName = "PrivP2";
			p1.endpointIp = "127.0.0.1";
			p1.endpointPort = 55555u; // MUST be stripped by relayOnly!
			ho.players = { p0, p1 };

			std::string cfgErr;
			NAT_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

			Rollback::WiiuNetConfig rcfg{};
			rcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			rcfg.sessionId = 9001u;
			rcfg.localSlot = 1;
			rcfg.numPlayers = 2;
			rcfg.bindHost = "127.0.0.1";
			rcfg.relayHost = "127.0.0.1";
			rcfg.relayPort = relayPort;
			rcfg.relayToken = ho.relayToken;
			rcfg.connectToken = ho.connectToken;
			rcfg.relayOnly = true;
			rcfg.handshakeTimeoutMs = 5000u;

			Rollback::WiiuNetAdapter remoteAdapter;
			std::string remErr;
			std::atomic<bool> remOk{ false };
			std::thread remThread([&] { remOk.store(remoteAdapter.Start(rcfg, remErr), std::memory_order_release); });
			const bool locOk = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(5000u);
			remThread.join();

			NAT_CHECK(locOk);
			NAT_CHECK(remOk.load());
			NAT_CHECK(remoteAdapter.RelayActive());
			NAT_CHECK(remoteAdapter.PeerRoute(0) == wiiunet::RelayRouteKind::kRegionalRelay);
			NAT_CHECK(remoteAdapter.RelayStats().punch_tx_packets == 0u);
			NAT_CHECK(remoteAdapter.ExternalBoundPort6() == 0u);

			bool sawRelayRouteLog = false;
			{
				std::lock_guard lk(logMtx);
				for (const auto& l : logs)
				{
					if (l.find("[4GloryNet] route=relay") != std::string::npos)
					{
						sawRelayRouteLog = true;
						NAT_CHECK(l.find("dslite=0") != std::string::npos);
					}
				}
			}
			NAT_CHECK(sawRelayRouteLog);

			remoteAdapter.Shutdown();
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::CoreBackend::Shutdown();
			std::filesystem::remove_all(tmpDir, ec);
		}

		stopRelay.store(true, std::memory_order_release);
		relayThread.join();
		wiiunet::udp::close_sock(relaySock);
		std::printf("  [PASS] 6. Live SM4R relay-only IP privacy & [4GloryNet] route=relay telemetry\n");
	}

	// 7. End-to-end CoreBackendMatchmaking lifecycle: Init -> SM46 probe6 -> SM4M QueueJoin carries local_ipv6
	//    + shared MM port -> MatchFound handover carries localIp6 & listenPort -> Game-2 refresh -> Shutdown cleanup.
	void TestCoreBackendMatchmakingNatAndIpv6Lifecycle()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;

		MockProbe6Server probe6Srv;
		if (!probe6Srv.Start())
		{
			std::printf("  [SKIP] 7. OS has no IPv6 loopback support\n");
			return;
		}

		wiiunet::udp::ensure_wsa();
		wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		NAT_CHECK(mockMm != wiiunet::udp::kBadSock);
		wiiunet::udp::set_nonblocking(mockMm);
		sockaddr_in mmAddr{};
		mmAddr.sin_family = AF_INET;
		mmAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		mmAddr.sin_port = 0;
		NAT_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&mmAddr), sizeof(mmAddr)) == 0);
		wiiunet::udp::SockLen mmLen = sizeof(mmAddr);
		NAT_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&mmAddr), &mmLen) == 0);
		const uint16_t mmPort = ntohs(mmAddr.sin_port);
		NAT_CHECK(mmPort != 0u);

		const std::string p6PortStr = std::to_string(probe6Srv.port);
		ScopedEnvOverride envP6Host("FORGLORY_PROBE6_HOST", "::1");
		ScopedEnvOverride envP6Port("FORGLORY_PROBE6_PORT", p6PortStr.c_str());

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_traversal_wiring_test_7";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(
			smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg");

		// Init MUST initialize GlobalNatTraversal while skipping UPnP boot discovery on loopback.
		NAT_CHECK(GlobalNatTraversal().IsInitialized());
		NAT_CHECK(GlobalNatTraversal().IsLoopbackTarget());
		NAT_CHECK(!GlobalNatTraversal().IsBootDiscoveryStarted());

		// StartSearch MUST wait briefly for SM46 probe6 and send SM4M QueueJoin with local_ipv6 + shared MM port!
		NAT_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Unranked));

		uint8_t rxBuf[2048]{};
		sockaddr_in cliAddr{};
		wiiunet::udp::SockLen cliLen = sizeof(cliAddr);
		int rxLen = -1;
		for (int i = 0; i < 100 && rxLen <= 0; ++i)
		{
			rxLen = ::recvfrom(mockMm, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf), 0,
			                   reinterpret_cast<sockaddr*>(&cliAddr), &cliLen);
			if (rxLen <= 0)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		NAT_CHECK(rxLen > 0);

		smash4_online::MmPacket qpkt{};
		NAT_CHECK(rxLen > 0 && smash4_online::decode_mm_packet(rxBuf, static_cast<size_t>(rxLen), qpkt));
		const uint16_t game1SharedPort = ntohs(cliAddr.sin_port);
		NAT_CHECK(qpkt.type == smash4_online::MmMsgType::kQueueJoin);
		NAT_CHECK(qpkt.local_port == game1SharedPort);
		NAT_CHECK((qpkt.flags & smash4_online::kMmFlagHasIpv6) != 0u);
		NAT_CHECK(qpkt.local_ipv6.valid);
		NAT_CHECK(qpkt.local_ipv6.port == GlobalNatTraversal().Probe6BoundPort());

		// Reply with MatchFound containing peer IPv4 + LAN + IPv6 + self_observed_ext_port.
		smash4_online::MmPacket mf{};
		mf.type = smash4_online::MmMsgType::kMatchFound;
		mf.client_id = qpkt.client_id;
		mf.match.match_id = 7771u;
		mf.match.rng_seed = 0x12345678u;
		mf.match.session_seed = 0x1122334455667788ull;
		mf.match.relay_ipv4_be = MakeIpv4Be(127, 0, 0, 1);
		mf.match.relay_port = 43200u;
		mf.match.relay_token = 0xAAAA0001ull;
		mf.match.connect_token = 0xBBBB0002ull;
		mf.match.local_slot = 0u;
		mf.match.num_players = 2u;
		mf.match.queue_mode = smash4_online::MatchQueueMode::kForGlory1v1;
		mf.match.manifest_sha256 = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
		mf.match.self_observed_ext_ipv4_be = MakeIpv4Be(127, 0, 0, 1);
		mf.match.self_observed_ext_port = game1SharedPort;

		smash4_online::MatchedPeerInfo p0{};
		p0.slot = 0u;
		p0.ext_ipv4_be = MakeIpv4Be(127, 0, 0, 1);
		p0.ext_port = game1SharedPort;
		p0.lan_ipv4_be = MakeIpv4Be(127, 0, 0, 1);
		p0.lan_port = game1SharedPort;
		p0.ipv6 = qpkt.local_ipv6;
		p0.player_tag = "Self";

		smash4_online::MatchedPeerInfo p1{};
		p1.slot = 1u;
		p1.ext_ipv4_be = MakeIpv4Be(127, 0, 0, 1);
		p1.ext_port = 45555u;
		p1.lan_ipv4_be = MakeIpv4Be(127, 0, 0, 1);
		p1.lan_port = 45555u;
		p1.ipv6 = qpkt.local_ipv6;
		p1.ipv6.port = 45556u;
		p1.player_tag = "PeerJP";
		mf.match.peers = { p0, p1 };

		std::vector<uint8_t> mfWire;
		NAT_CHECK(smash4_online::encode_mm_packet(mf, mfWire));
		(void)::sendto(mockMm, reinterpret_cast<const char*>(mfWire.data()),
		               static_cast<int>(mfWire.size()), 0,
		               reinterpret_cast<const sockaddr*>(&cliAddr), cliLen);

		BrawlOnlineCore::MatchHandover ho{};
		bool took = false;
		for (int i = 0; i < 40 && !took; ++i)
		{
			took = ForGloryOnline::CoreBackend::TakeCompletedMatch(ho);
			if (!took)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		NAT_CHECK(took);
		NAT_CHECK(ho.localPort == game1SharedPort);
		NAT_CHECK(!ho.localIp6.empty());
		NAT_CHECK(ho.players.size() == 2u);
		if (ho.players.size() == 2u)
		{
			NAT_CHECK(ho.players[1].endpointIp6 == "::1");
			NAT_CHECK(ho.players[1].endpointPort6 == 45556u);
		}

		// ConfigureWiiuNetHandover hits stored-plan path and MUST preserve shared listenPort & IPv6!
		std::string cfgErr;
		NAT_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

		// Simulate Game-1 end -> Game-2 refresh: must reopen fresh shared MM port and re-arm probe6!
		ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
		NAT_CHECK(GlobalNatTraversal().MappedPort() == 0u);
		NAT_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Unranked));

		sockaddr_in cliAddr2{};
		wiiunet::udp::SockLen cliLen2 = sizeof(cliAddr2);
		int rxLen2 = -1;
		for (int i = 0; i < 100 && rxLen2 <= 0; ++i)
		{
			rxLen2 = ::recvfrom(mockMm, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf), 0,
			                    reinterpret_cast<sockaddr*>(&cliAddr2), &cliLen2);
			if (rxLen2 <= 0)
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		NAT_CHECK(rxLen2 > 0);
		smash4_online::MmPacket qpkt2{};
		NAT_CHECK(rxLen2 > 0 && smash4_online::decode_mm_packet(rxBuf, static_cast<size_t>(rxLen2), qpkt2));
		NAT_CHECK(qpkt2.type == smash4_online::MmMsgType::kQueueJoin);
		NAT_CHECK(qpkt2.local_port == ntohs(cliAddr2.sin_port));
		NAT_CHECK((qpkt2.flags & smash4_online::kMmFlagHasIpv6) != 0u);
		NAT_CHECK(qpkt2.local_ipv6.valid);
		// Match 2+ MUST refresh SM46 IPv6 port rather than advertising Match 1's released socket port.
		NAT_CHECK(qpkt2.local_ipv6.port == GlobalNatTraversal().Probe6BoundPort());

		// Also verify ReleaseIpv6PortForBind() invalidates LocalIpv6ForMm() while keeping active match
		// BuildRouteDiagnostic() ipv6Ready=true, and EnsureProbe6Active() refreshes to a brand-new SM46 reply!
		{
			NatTraversalManager m2;
			NatTraversalConfig m2Cfg{};
			m2Cfg.mmHost = "127.0.0.1";
			m2Cfg.mmPort = 43113u;
			m2Cfg.probe6Host = "::1";
			m2Cfg.probe6Port = probe6Srv.port;
			m2Cfg.disableSharedBootDiscovery = true;
			m2.Init(m2Cfg);
			NAT_CHECK(m2.WaitProbe6Reply(1500u));
			const uint16_t p1Port = m2.LocalIpv6().port;
			NAT_CHECK(p1Port != 0u && p1Port == m2.Probe6BoundPort());

			const auto rel = m2.ReleaseIpv6PortForBind();
			NAT_CHECK(rel.externalPort6 == p1Port);
			// After release, MM advertisement is empty (no stale port!), while active Match 1 telemetry stays ipv6=ok!
			NAT_CHECK(!m2.LocalIpv6().valid);
			NAT_CHECK(!m2.LocalIpv6ForMm().valid);
			const auto activeDiag = m2.BuildRouteDiagnostic(
				wiiunet::RelayRouteKind::kDirectIPv6, 15, nullptr, false, false, true, true);
			NAT_CHECK(activeDiag.ipv6Ready);

			// Re-arm for Match 2: WaitProbe6Reply MUST wait for the new socket's SM46 reply!
			m2.EnsureProbe6Active();
			NAT_CHECK(m2.WaitProbe6Reply(1500u));
			const uint16_t p2Port = m2.LocalIpv6().port;
			NAT_CHECK(p2Port != 0u && p2Port == m2.Probe6BoundPort());
			m2.Shutdown();
		}

		// Shutdown MUST cleanly tear down GlobalNatTraversal.
		ForGloryOnline::CoreBackend::Shutdown();
		NAT_CHECK(!GlobalNatTraversal().IsInitialized());

		wiiunet::udp::close_sock(mockMm);
		std::filesystem::remove_all(tmpDir, ec);
		std::printf("  [PASS] 7. End-to-end CoreBackendMatchmaking NAT + IPv6 + Game-2 lifecycle\n");
	}

	// =========================================================================
	// 8. ConnectOrder failed-connect P2P order reversal (Brawl Online #990)
	// =========================================================================
	void TestConnectOrderReversalAndFailureTracking()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;

		// String host:port port-change detection parity with Brawl Online ConnectOrder.h
		NAT_CHECK(!PortChangedOnTheWay("192.0.2.7:44348", "192.168.1.2:44348"));
		NAT_CHECK(PortChangedOnTheWay("198.51.100.222:64735", "192.168.1.8:44311"));
		NAT_CHECK(!PortChangedOnTheWay("203.0.113.10:42000", ""));

		const ConnectOrderEndpoint kept{ "VELV#391", 44348u, 44348u };
		const ConnectOrderEndpoint changed{ "RAV#65", 64735u, 44311u };
		const ConnectOrderEndpoint otherKept{ "AAA#1", 42000u, 42000u };
		const ConnectOrderEndpoint noLan{ "BBB#2", 42000u, 0u };

		NAT_CHECK(!kept.PortChangedOnTheWay());
		NAT_CHECK(changed.PortChangedOnTheWay());
		NAT_CHECK(!noLan.PortChangedOnTheWay());

		// First try (0 failures): simultaneous connect as before (neither holds back).
		NAT_CHECK(!LetsPeerSendFirst("m", kept, changed, 0u));
		NAT_CHECK(!LetsPeerSendFirst("m", changed, kept, 0u));

		// After 1 failure: kept-port peer holds back first so carrier-NAT peer opens outbound first.
		NAT_CHECK(LetsPeerSendFirst("m", kept, changed, 1u));
		NAT_CHECK(!LetsPeerSendFirst("m", changed, kept, 1u));

		// After 2 failures: reverse order.
		NAT_CHECK(!LetsPeerSendFirst("m", kept, changed, 2u));
		NAT_CHECK(LetsPeerSendFirst("m", changed, kept, 2u));

		// Across 200 match IDs & 3 peer profiles, strictly one peer waits for failures >= 1,
		// mismatched failure counts >= 3 still agree, and each peer gets balanced turns.
		for (const ConnectOrderEndpoint& peer : { changed, otherKept, noLan })
		{
			int keptWaits = 0;
			for (uint32_t i = 0u; i < 200u; ++i)
			{
				const std::string id =
					"mode.room-CVBV-2026-12-23T11:54:" + std::to_string(i % 60u) + ".112Z-" + std::to_string(0x8578u + i);
				for (uint32_t f : { 1u, 2u, 3u, 9u })
				{
					NAT_CHECK(LetsPeerSendFirst(id, kept, peer, f) != LetsPeerSendFirst(id, peer, kept, f));
				}
				NAT_CHECK(LetsPeerSendFirst(id, kept, peer, 3u) != LetsPeerSendFirst(id, peer, kept, 7u));
				if (LetsPeerSendFirst(id, kept, peer, 3u))
					++keptWaits;
			}
			NAT_CHECK(keptWaits > 50 && keptWaits < 150);
		}

		// ConnectFailureTracker lifecycle & bounded map cap.
		ConnectFailureTracker tracker;
		NAT_CHECK(tracker.ConsecutiveFailures("RAV#65") == 0u);
		tracker.NoteOutcome("RAV#65", false);
		NAT_CHECK(tracker.ConsecutiveFailures("RAV#65") == 1u);
		tracker.NoteOutcome("RAV#65", false);
		NAT_CHECK(tracker.ConsecutiveFailures("RAV#65") == 2u);
		tracker.NoteOutcome("RAV#65", true);
		NAT_CHECK(tracker.ConsecutiveFailures("RAV#65") == 0u);
		for (uint32_t i = 0u; i < 600u; ++i)
			tracker.NoteOutcome("PEER#" + std::to_string(i), false);
		NAT_CHECK(tracker.Size() <= ConnectFailureTracker::kMaxTrackedPeers);

		// NatTraversalManager wiring into WiiuNetConfig & WiiuNetAdapter.
		NatTraversalManager mgr;
		NatTraversalConfig ncfg{};
		ncfg.mmHost = "127.0.0.1";
		ncfg.mmPort = 43113u;
		ncfg.disableSharedBootDiscovery = true;
		mgr.Init(ncfg);

		smash4_online::MatchAssignment ma{};
		ma.match_id = 777u;
		ma.local_slot = 0u;
		ma.num_players = 2u;
		ma.self_observed_ext_ipv4_be = MakeIpv4Be(192, 0, 2, 7);
		ma.self_observed_ext_port = 44348u;
		smash4_online::MatchedPeerInfo mp0{};
		mp0.slot = 0u;
		mp0.ext_ipv4_be = MakeIpv4Be(192, 0, 2, 7);
		mp0.ext_port = 44348u;
		mp0.lan_port = 44348u;
		mp0.player_tag = "VELV#391";
		smash4_online::MatchedPeerInfo mp1{};
		mp1.slot = 1u;
		mp1.ext_ipv4_be = MakeIpv4Be(198, 51, 100, 222);
		mp1.ext_port = 64735u;
		mp1.lan_port = 44311u;
		mp1.player_tag = "RAV#65";
		ma.peers = { mp0, mp1 };

		// 0 failures -> no holdback
		Rollback::WiiuNetConfig wcfg0{};
		wcfg0.localSlot = 0;
		wcfg0.numPlayers = 2;
		wcfg0.listenPort = 44348u;
		mgr.ApplyToWiiuNetConfig(wcfg0, &ma, 44348u, false);
		NAT_CHECK(!wcfg0.peerFirstHoldback);

		// 1 failure -> kept-port peer holds back (peerFirstHoldback = true)
		mgr.NoteDirectConnectOutcome("RAV#65", false);
		Rollback::WiiuNetConfig wcfg1{};
		wcfg1.localSlot = 0;
		wcfg1.numPlayers = 2;
		wcfg1.listenPort = 44348u;
		mgr.ApplyToWiiuNetConfig(wcfg1, &ma, 44348u, false);
		NAT_CHECK(wcfg1.peerFirstHoldback);
		NAT_CHECK(wcfg1.peerFirstWaitMs == kConnectOrderPeerFirstWaitMs);

		// 2 failures -> order reverses (kept-port peer sends first, peerFirstHoldback = false)
		mgr.NoteDirectConnectOutcome("RAV#65", false);
		Rollback::WiiuNetConfig wcfg2{};
		wcfg2.localSlot = 0;
		wcfg2.numPlayers = 2;
		wcfg2.listenPort = 44348u;
		mgr.ApplyToWiiuNetConfig(wcfg2, &ma, 44348u, false);
		NAT_CHECK(!wcfg2.peerFirstHoldback);

		// Relay-only strictly disables peerFirstHoldback even with prior failures.
		mgr.NoteDirectConnectOutcome("RAV#65", true);
		mgr.NoteDirectConnectOutcome("RAV#65", false);
		Rollback::WiiuNetConfig wcfgRelay{};
		wcfgRelay.localSlot = 0;
		wcfgRelay.numPlayers = 2;
		wcfgRelay.relayOnly = true;
		mgr.ApplyToWiiuNetConfig(wcfgRelay, &ma, 44348u, false);
		NAT_CHECK(!wcfgRelay.peerFirstHoldback);

		// Direct success clears failures -> back to simultaneous first try.
		mgr.NoteDirectConnectOutcome("RAV#65", true);
		NAT_CHECK(mgr.ConsecutiveDirectFailures("RAV#65") == 0u);
		Rollback::WiiuNetConfig wcfgCleared{};
		wcfgCleared.localSlot = 0;
		wcfgCleared.numPlayers = 2;
		wcfgCleared.listenPort = 44348u;
		mgr.ApplyToWiiuNetConfig(wcfgCleared, &ma, 44348u, false);
		NAT_CHECK(!wcfgCleared.peerFirstHoldback);

		mgr.Shutdown();
		std::printf("  [PASS] 8. ConnectOrder failed-connect P2P order reversal (#990)\n");
	}
} // namespace

int main()
{
	std::printf("Running CemuNatTraversalWiringTest...\n");
	TestLoopbackAndPrivacyGuards();
	TestUpnpMappingUnmapAndDsLiteDetection();
	TestIpv6Probe6ToSm4mAndWiiuNetConfig();
	TestRouteDiagnosticFormatAndZeroIpLeak();
	TestLiveIpv6AdapterAndCoreBackendTransportWiring();
	TestRelayOnlyPrivacyAndAutoDirectRouteTelemetry();
	TestCoreBackendMatchmakingNatAndIpv6Lifecycle();
	TestConnectOrderReversalAndFailureTracking();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuNatTraversalWiringTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuNatTraversalWiringTest: ALL PASSED\n");
	return 0;
}
