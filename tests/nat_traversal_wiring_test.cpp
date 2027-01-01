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
#include <fstream>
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
		std::atomic<bool> holdReplies{ false };
		std::atomic<int> rxRequests{ 0 };
		std::mutex heldMtx;
		std::vector<sockaddr_in6> heldRequesters;
		std::thread worker;

		void FlushHeldReplies()
		{
			holdReplies.store(false, std::memory_order_release);
			std::vector<sockaddr_in6> pending;
			{
				std::lock_guard lk(heldMtx);
				pending.swap(heldRequesters);
			}
			for (const auto& from : pending)
			{
				wiiunet::Ipv6Endpoint seen{};
				std::memcpy(seen.addr.data(), &from.sin6_addr, 16u);
				seen.port = ntohs(from.sin6_port);
				seen.valid = true;
				std::array<uint8_t, wiiunet::kProbe6ReplyLen> reply{};
				if (wiiunet::encode_probe6_reply(seen, reply) && sock != wiiunet::udp::kBadSock)
				{
					(void)::sendto(
						sock, reinterpret_cast<const char*>(reply.data()),
						static_cast<int>(reply.size()), 0,
						reinterpret_cast<const sockaddr*>(&from),
						static_cast<wiiunet::udp::SockLen>(sizeof(from)));
				}
			}
		}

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
					if (holdReplies.load(std::memory_order_acquire))
					{
						std::lock_guard lk(heldMtx);
						heldRequesters.push_back(from);
						continue;
					}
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

		// 2c. Strict BrawlOnline #800 DS-Lite gate: generic private WAN IP / double-NAT (100.64.25.8)
		//     MUST still populate diagnostics but MUST NOT trigger carrierChangedPortDslite!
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
			NAT_CHECK(!dsCgnat.carrierChangedPortDslite);

			// Unmapped generic double-NAT (routerHasNoIpv4=false) MUST also NOT trigger DS-Lite holdback.
			DsLiteDetectionInput unmappedDoubleNat{};
			unmappedDoubleNat.natStatus.mapped = false;
			unmappedDoubleNat.natStatus.external_ip = "100.64.25.8";
			unmappedDoubleNat.natStatus.external_ip_is_private = true;
			unmappedDoubleNat.natStatus.router_has_no_ipv4 = false;
			unmappedDoubleNat.localUdpPort = 45112u;
			unmappedDoubleNat.mmObservedIpv4Be = cgnatPublicIp;
			unmappedDoubleNat.mmObservedPort = 61001u;
			const auto dsUnmappedDouble = EvaluateDsLiteCarrierPortChange(unmappedDoubleNat);
			NAT_CHECK(dsUnmappedDouble.doubleNatDetected);
			NAT_CHECK(!dsUnmappedDouble.carrierChangedPortDslite);

			// Mapped router with router_has_no_ipv4=true MUST also NOT trigger DS-Lite holdback.
			DsLiteDetectionInput mappedDslite{};
			mappedDslite.natStatus.mapped = true;
			mappedDslite.natStatus.external_port = 45112u;
			mappedDslite.natStatus.router_has_no_ipv4 = true;
			mappedDslite.localUdpPort = 45112u;
			mappedDslite.mmObservedIpv4Be = cgnatPublicIp;
			mappedDslite.mmObservedPort = 61001u;
			NAT_CHECK(!EvaluateDsLiteCarrierPortChange(mappedDslite).carrierChangedPortDslite);

			// Loopback / relayOnly override MUST strictly suppress DS-Lite holdback even on true DS-Lite.
			DsLiteDetectionInput loopIn{};
			loopIn.natStatus.mapped = false;
			loopIn.natStatus.router_has_no_ipv4 = true;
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
			wiiunet::RelayRouteKind prev = wiiunet::RelayRouteKind::kUnconnected;
			NAT_CHECK(!tr.ShouldLogTransition(wiiunet::RelayRouteKind::kUnconnected, sw, &prev));
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kRegionalRelay, sw, &prev));
			NAT_CHECK(!sw && prev == wiiunet::RelayRouteKind::kUnconnected);
			NAT_CHECK(!tr.ShouldLogTransition(wiiunet::RelayRouteKind::kRegionalRelay, sw, &prev));
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kDirectP2P, sw, &prev));
			NAT_CHECK(sw && prev == wiiunet::RelayRouteKind::kRegionalRelay);
			NAT_CHECK(IsRouteUpgradeToDirect(prev, wiiunet::RelayRouteKind::kDirectP2P));
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kDirectIPv6, sw, &prev));
			NAT_CHECK(sw && prev == wiiunet::RelayRouteKind::kDirectP2P);
			NAT_CHECK(!IsRouteUpgradeToDirect(prev, wiiunet::RelayRouteKind::kDirectIPv6));
			// Dead-peer demotion back to relay logs transition, but is NOT an upgrade to direct!
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kRegionalRelay, sw, &prev));
			NAT_CHECK(sw && prev == wiiunet::RelayRouteKind::kDirectIPv6);
			NAT_CHECK(!IsRouteUpgradeToDirect(prev, wiiunet::RelayRouteKind::kRegionalRelay));
			NAT_CHECK(ShouldPreserveDirectRouteOnDeadPeerFailover("direct-v4", wiiunet::RelayRouteKind::kRegionalRelay, 0u));
			NAT_CHECK(!ShouldPreserveDirectRouteOnDeadPeerFailover("direct-v4", wiiunet::RelayRouteKind::kRegionalRelay, 4u));
			tr.Reset();
			NAT_CHECK(tr.LastLoggedRoute() == wiiunet::RelayRouteKind::kUnconnected);
			NAT_CHECK(tr.ShouldLogTransition(wiiunet::RelayRouteKind::kDirectP2P, sw, &prev));
			NAT_CHECK(!sw && prev == wiiunet::RelayRouteKind::kUnconnected);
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

	// 9. v0.3.18 Public Room vs Direct P2P/IPv6 Parity (#380 Bug A):
	//    (a) Launcher CreateRoom / JoinRoom IPC runs PrepareNatAndIpv6ForMmLocked before SM4M send.
	//    (b) NotifyMatchSessionEnded(keepRoom=true) re-arms Probe6 and waits via PrepareNatAndIpv6ForMmLocked
	//        before sending Game-2 RoomJoin so local_ipv6 is populated on Game 2+.
	//    (c) Late Probe6 valid transition while kInRoom && !g_handoverConsumed emits one idempotent
	//        RoomJoin refresh carrying local_ipv6 without clobbering g_mmClient room confirmation.
	void TestV0318RoomIpcAndRematchNatIpv6Parity()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;
		namespace Detail = ForGloryOnline::CoreBackend::Detail;

		MockProbe6Server probe6Srv;
		if (!probe6Srv.Start())
		{
			std::printf("  [SKIP] 9. OS has no IPv6 loopback support\n");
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

		const std::string p6PortStr = std::to_string(probe6Srv.port);
		ScopedEnvOverride envP6Host("FORGLORY_PROBE6_HOST", "::1");
		ScopedEnvOverride envP6Port("FORGLORY_PROBE6_PORT", p6PortStr.c_str());

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_traversal_wiring_test_9";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::SetActiveManifestSha256(
			smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg");

		auto recvNextMm = [&](smash4_online::MmMsgType wantType, smash4_online::MmPacket& outPkt, sockaddr_in& outFrom) -> bool {
			uint8_t rxBuf[2048]{};
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
			while (std::chrono::steady_clock::now() < deadline)
			{
				wiiunet::udp::SockLen fl = sizeof(outFrom);
				const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(rxBuf), sizeof(rxBuf), 0,
				                         reinterpret_cast<sockaddr*>(&outFrom), &fl);
				if (n > 0 && smash4_online::decode_mm_packet(rxBuf, static_cast<size_t>(n), outPkt) &&
				    outPkt.type == wantType)
				{
					return true;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return false;
		};

		// (a) Launcher CreateRoom IPC MUST run PrepareNatAndIpv6ForMmLocked and send valid local_ipv6!
		{
			std::ofstream jf(tmpDir / "join-room.json", std::ios::binary | std::ios::trunc);
			jf << R"({"id":"nat9-create","kind":"room","action":"create","code":"NAT9RM","public":true})";
		}
		ForGloryOnline::CoreBackend::PollLauncherIpcNow();

		smash4_online::MmPacket createPkt{};
		sockaddr_in cliAddr{};
		NAT_CHECK(recvNextMm(smash4_online::MmMsgType::kRoomCreate, createPkt, cliAddr));
		NAT_CHECK(createPkt.room_code == "NAT9RM");
		NAT_CHECK(createPkt.local_port == ntohs(cliAddr.sin_port));
		NAT_CHECK((createPkt.flags & smash4_online::kMmFlagHasIpv6) != 0u);
		NAT_CHECK(createPkt.local_ipv6.valid && createPkt.local_ipv6.port != 0u);

		// Confirm room with RoomReply, then simulate Match 1 IPv6 release + NotifyMatchSessionEnded (keepRoom=true).
		{
			smash4_online::MmPacket rep{};
			rep.type = smash4_online::MmMsgType::kRoomReply;
			rep.status = smash4_online::MatchmakingError::kOk;
			rep.local_slot = 0u;
			rep.current_players = 2u;
			rep.max_players = 2u;
			rep.room_code = "NAT9RM";
			std::vector<uint8_t> wire;
			NAT_CHECK(smash4_online::encode_mm_packet(rep, wire));
			(void)::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			               reinterpret_cast<const sockaddr*>(&cliAddr), static_cast<wiiunet::udp::SockLen>(sizeof(cliAddr)));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(15));
		ForGloryOnline::CoreBackend::GameAliveBeat();

		// Release Match 1 IPv6 probe socket as WiiuNetCoreTransport::Start() does before Game 1.
		const auto v6Game1 = GlobalNatTraversal().ReleaseIpv6PortForBind();
		NAT_CHECK(v6Game1.externalPort6 != 0u);

		// (b) NotifyMatchSessionEnded with keepRoom=true MUST re-arm Probe6 + wait + send Game-2 RoomJoin with valid local_ipv6!
		ForGloryOnline::CoreBackend::NotifyMatchSessionEnded();
		smash4_online::MmPacket rejoinPkt{};
		sockaddr_in cliAddr2{};
		NAT_CHECK(recvNextMm(smash4_online::MmMsgType::kRoomJoin, rejoinPkt, cliAddr2));
		NAT_CHECK(rejoinPkt.room_code == "NAT9RM");
		NAT_CHECK(rejoinPkt.local_port == ntohs(cliAddr2.sin_port));
		NAT_CHECK((rejoinPkt.flags & smash4_online::kMmFlagHasIpv6) != 0u);
		NAT_CHECK(rejoinPkt.local_ipv6.valid && rejoinPkt.local_ipv6.port != 0u);

		// (b2) RoomNotifyReturnedToLobby when unconfirmed MUST also re-arm Probe6 & clear stale port before join_room!
		(void)GlobalNatTraversal().ReleaseIpv6PortForBind();
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::g_mmClient.reset();
			Detail::g_sharedMmGameplayPort = 12345u;
			Detail::g_mmSock.Close();
		}
		ForGloryOnline::CoreBackend::RoomNotifyReturnedToLobby();
		smash4_online::MmPacket lobbyRetPkt{};
		sockaddr_in cliAddr2b{};
		NAT_CHECK(recvNextMm(smash4_online::MmMsgType::kRoomJoin, lobbyRetPkt, cliAddr2b));
		NAT_CHECK(lobbyRetPkt.room_code == "NAT9RM");
		NAT_CHECK(lobbyRetPkt.local_port == ntohs(cliAddr2b.sin_port));
		NAT_CHECK(lobbyRetPkt.local_port != 12345u);
		NAT_CHECK((lobbyRetPkt.flags & smash4_online::kMmFlagHasIpv6) != 0u);
		NAT_CHECK(lobbyRetPkt.local_ipv6.valid && lobbyRetPkt.local_ipv6.port != 0u);

		// (c) Late Probe6 valid transition while confirmed kInRoom && !g_handoverConsumed emits idempotent RoomJoin refresh!
		ForGloryOnline::CoreBackend::RoomLeave();
		// Drain any RoomLeave datagram.
		{
			uint8_t drain[512]{};
			sockaddr_in dfrom{};
			wiiunet::udp::SockLen dlen = sizeof(dfrom);
			while (::recvfrom(mockMm, reinterpret_cast<char*>(drain), sizeof(drain), 0,
			                  reinterpret_cast<sockaddr*>(&dfrom), &dlen) > 0) {}
		}

		// Hold Probe6 replies while creating a fresh room so RoomCreate goes out without local_ipv6.
		probe6Srv.holdReplies.store(true, std::memory_order_release);
		(void)GlobalNatTraversal().ReleaseIpv6PortForBind();
		NAT_CHECK(ForGloryOnline::CoreBackend::RoomCreate(/*isPublic=*/true, /*teams=*/false));
		smash4_online::MmPacket lateCreate{};
		sockaddr_in cliAddr3{};
		NAT_CHECK(recvNextMm(smash4_online::MmMsgType::kRoomCreate, lateCreate, cliAddr3));
		NAT_CHECK(!lateCreate.local_ipv6.valid);

		// Confirm room with RoomReply(Ok, cur=1, max=2).
		{
			smash4_online::MmPacket rep{};
			rep.type = smash4_online::MmMsgType::kRoomReply;
			rep.status = smash4_online::MatchmakingError::kOk;
			rep.local_slot = 0u;
			rep.current_players = 1u;
			rep.max_players = 2u;
			rep.room_code = lateCreate.room_code;
			std::vector<uint8_t> wire;
			NAT_CHECK(smash4_online::encode_mm_packet(rep, wire));
			(void)::sendto(mockMm, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0,
			               reinterpret_cast<const sockaddr*>(&cliAddr3), static_cast<wiiunet::udp::SockLen>(sizeof(cliAddr3)));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(15));
		ForGloryOnline::CoreBackend::GameAliveBeat();

		// Release the delayed SM46 Probe6 reply now -> next GameAliveBeat MUST emit idempotent RoomJoin with local_ipv6!
		probe6Srv.FlushHeldReplies();
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		ForGloryOnline::CoreBackend::GameAliveBeat();

		smash4_online::MmPacket refreshPkt{};
		sockaddr_in cliAddr4{};
		NAT_CHECK(recvNextMm(smash4_online::MmMsgType::kRoomJoin, refreshPkt, cliAddr4));
		NAT_CHECK(refreshPkt.room_code == lateCreate.room_code);
		NAT_CHECK((refreshPkt.flags & smash4_online::kMmFlagHasIpv6) != 0u);
		NAT_CHECK(refreshPkt.local_ipv6.valid && refreshPkt.local_ipv6.port != 0u);
		{
			std::lock_guard lk(Detail::g_mtx);
			NAT_CHECK(Detail::g_mmClient.room_current_players() == 1u);
		}

		ForGloryOnline::CoreBackend::Shutdown();
		ForGloryOnline::CoreBackend::SetActive(false);
		wiiunet::udp::close_sock(mockMm);
		probe6Srv.Stop();
		std::filesystem::remove_all(tmpDir, ec);
		std::printf("  [PASS] 9. v0.3.18 Public-Room IPC, Game-2+ Rematch & Late Probe6 IPv6 Refresh Parity\n");
	}

	// 10. BrawlOnline Audit P0 & P1 Fixes:
	//     - kDefaultRegion == "auto", kPreMmNatHeadstartMs in [1500, 2500] + 0ms negative boot cache
	//     - ResolveDefaultProbe6Host("mm.4glory.gg") == "mm6.4glory.gg"
	//     - Per-peer ConnectOrder hold_peer_first_v4 in 4P rooms (slot 1 held, slots 2 & 3 free!)
	//     - Deterministic pairwise peer_connect_tokens in BuildPreMatchRelayConfig & ApplyToWiiuNetConfig
	//     - backup_relays wiring via BuildBackupRelaysList & FORGLORY_BACKUP_RELAYS
	//     - VPN netplayNetwork CIDR (#133 home-adapter guard, Tailscale /32 -> /10, Direct/Room only)
	//     - Late SM46 Probe6 refresh while kQueuing (sends updated QueueJoin with local_ipv6)
	//     - Single persistent RelayClient handover (S4CP -> S4SS -> S4MS -> WiiuNetAdapter, zero unbind!)
	//       + CancelPreMatchAsync / ClosePersistentPreMatchRelay #831 disconnect burst
	void TestBrawlOnlineP0P1NatFixes()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;
		namespace Detail = ForGloryOnline::CoreBackend::Detail;

		// 10a. Defaults, probe6 hostname/token resolution, and MmUdpSocket TTL=2 loopback/LAN safety.
		NAT_CHECK(std::string_view(Detail::kDefaultRegion) == "auto");
		NAT_CHECK(kPreMmNatHeadstartMs >= 1500u && kPreMmNatHeadstartMs <= 2500u);
		NAT_CHECK(ResolveDefaultProbe6Host("mm.4glory.gg") == "mm6.4glory.gg");
		NAT_CHECK(ResolveDefaultProbe6Host("MM.4GLORY.GG") == "mm6.4glory.gg");
		NAT_CHECK(ResolveDefaultProbe6Host("staging.4glory.gg") == "staging.4glory.gg");
		NAT_CHECK(FormatProbe6ClientToken(0u).empty());
		NAT_CHECK(FormatProbe6ClientToken(0x0123456789abcdefULL) == "cid_0123456789abcdef");
		{
			Detail::MmUdpSocket mmSock;
			NAT_CHECK(mmSock.ConfigureEndpoint("127.0.0.1", 43113u));
			NAT_CHECK(mmSock.EnsureOpen());
			// Strictly skips loopback, RFC1918 LAN, and zero endpoints.
			NAT_CHECK(!mmSock.SendTtlRouterOpener(MakeIpv4Be(127, 0, 0, 1), 40000u));
			NAT_CHECK(!mmSock.SendTtlRouterOpener(MakeIpv4Be(192, 168, 1, 50), 40000u));
			NAT_CHECK(!mmSock.SendTtlRouterOpener(MakeIpv4Be(10, 0, 0, 5), 40000u));
			NAT_CHECK(!mmSock.SendTtlRouterOpener(0u, 40000u));
			NAT_CHECK(!mmSock.SendTtlRouterOpener(MakeIpv4Be(198, 51, 100, 1), 0u));
			mmSock.Close();
		}

		// 10b. 4P room per-peer ConnectOrder (#990) + peer_connect_tokens (#109) + backup_relays.
		{
			NatTraversalManager mgr;
			NatTraversalConfig ncfg{};
			ncfg.mmHost = "127.0.0.1";
			ncfg.mmPort = 43113u;
			ncfg.disableSharedBootDiscovery = true;
			mgr.Init(ncfg);

			mgr.NoteDirectConnectOutcome("P1FAIL#11", false); // 1 failure -> kept-port local holds ONLY for slot 1!
			smash4_online::MatchAssignment ma{};
			ma.match_id = 4040u;
			ma.connect_token = 0xCAFE0000BABE1111ull;
			ma.local_slot = 0u;
			ma.num_players = 4u;
			ma.self_observed_ext_ipv4_be = MakeIpv4Be(192, 0, 2, 1);
			ma.self_observed_ext_port = 44000u;

			smash4_online::MatchedPeerInfo p0{};
			p0.slot = 0u; p0.ext_ipv4_be = MakeIpv4Be(192, 0, 2, 1); p0.ext_port = 44000u; p0.lan_port = 44000u; p0.player_tag = "SELF#00";
			smash4_online::MatchedPeerInfo p1{};
			p1.slot = 1u; p1.ext_ipv4_be = MakeIpv4Be(198, 51, 100, 1); p1.ext_port = 61001u; p1.lan_port = 44001u; p1.player_tag = "P1FAIL#11";
			smash4_online::MatchedPeerInfo p2{};
			p2.slot = 2u; p2.ext_ipv4_be = MakeIpv4Be(198, 51, 100, 2); p2.ext_port = 61002u; p2.lan_port = 44002u; p2.player_tag = "P2OK#22";
			smash4_online::MatchedPeerInfo p3{};
			p3.slot = 3u; p3.ext_ipv4_be = MakeIpv4Be(198, 51, 100, 3); p3.ext_port = 61003u; p3.lan_port = 44003u; p3.player_tag = "P3OK#33";
			ma.peers = { p0, p1, p2, p3 };

			Rollback::WiiuNetConfig wcfg{};
			wcfg.localSlot = 0;
			wcfg.numPlayers = 4;
			wcfg.listenPort = 44000u;
			wcfg.connectToken = ma.connect_token;
			mgr.ApplyToWiiuNetConfig(wcfg, &ma, 44000u, false);

			NAT_CHECK(wcfg.relayPeerTargets.size() == 3u);
			bool held1 = false, held2 = false, held3 = false;
			for (const auto& t : wcfg.relayPeerTargets)
			{
				if (t.slot == 1) held1 = t.hold_peer_first_v4;
				if (t.slot == 2) held2 = t.hold_peer_first_v4;
				if (t.slot == 3) held3 = t.hold_peer_first_v4;
			}
			NAT_CHECK(held1);
			NAT_CHECK(!held2);
			NAT_CHECK(!held3);
			NAT_CHECK(wcfg.peerConnectTokens[1] != 0u);
			NAT_CHECK(wcfg.peerConnectTokens[2] != 0u);
			NAT_CHECK(wcfg.peerConnectTokens[3] != 0u);
			NAT_CHECK(wcfg.peerConnectTokens[1] != wcfg.peerConnectTokens[2]);
			NAT_CHECK(wcfg.peerConnectTokens[2] != wcfg.peerConnectTokens[3]);

			mgr.Shutdown();
		}

		// 10c. BuildBackupRelaysList filtering + VPN netplayNetwork (#133 + Tailscale /32 -> /10).
		{
			std::vector<wiiunet::RelayRegionEndpoint> relays = {
				{ "us-east", "198.51.100.1", 43200u },
				{ "eu-west", "203.0.113.2", 43200u },
				{ "local", "127.0.0.1", 43200u },
				{ "jp-east", "192.0.2.3", 43200u },
				{ "us-west", "198.51.100.4", 43200u },
			};
			const auto backups = Detail::BuildBackupRelaysList(relays, "198.51.100.1", 43200u, 2u);
			NAT_CHECK(backups.size() == 2u);
			NAT_CHECK(backups[0].region_id == "eu-west");
			NAT_CHECK(backups[1].region_id == "jp-east");

			// Warm-standby priority & DNS-vs-IPv4 non-eviction:
			// Primary arrived as IPv4 literal (198.51.100.10) from MatchFound while /v1/relays
			// lists primary by DNS hostname (relay.4glory.gg, standby=false) BEFORE warm standby
			// (relay-standby.4glory.gg, standby=true). Warm standby MUST win slot 0!
			std::vector<wiiunet::RelayRegionEndpoint> standbyCatalog = {
				{ "us-east", "relay.4glory.gg", 43200u, false },
				{ "us-east", "relay-standby.4glory.gg", 43200u, true },
			};
			const auto warmOrder = Detail::BuildBackupRelaysList(standbyCatalog, "198.51.100.10", 43200u, 1u, "us-east");
			NAT_CHECK(warmOrder.size() == 1u);
			NAT_CHECK(warmOrder[0].host == "relay-standby.4glory.gg");
			NAT_CHECK(warmOrder[0].standby);

			// MatchFound-provided backup relays take highest priority (Tier 0) ahead of /v1/relays.
			std::vector<wiiunet::RelayRegionEndpoint> mfBackups = {
				{ "us-east", "198.51.100.11", 43200u, true },
			};
			const auto mfOrder = Detail::BuildBackupRelaysList(standbyCatalog, "198.51.100.10", 43200u, 2u, "us-east", mfBackups);
			NAT_CHECK(mfOrder.size() == 2u);
			NAT_CHECK(mfOrder[0].host == "198.51.100.11");
			NAT_CHECK(mfOrder[1].host == "relay-standby.4glory.gg");

			// IPv6-only peers (selfExtIpv4Be == 0) still receive unique non-zero peer_connect_tokens!
			{
				std::vector<wiiunet::RelayPeerTarget> v6Peers = {
					wiiunet::RelayPeerTarget{1, "", 0u, "", 0u, "2001:db8:1::1", 45001u},
					wiiunet::RelayPeerTarget{2, "", 0u, "", 0u, "2001:db8:1::2", 45002u},
				};
				std::array<uint64_t, wiiunet::kMaxPlayers> v6Toks{};
				Detail::PopulatePeerConnectTokens(5050u, 0xAABBCCDDEEFF0011ull, 0, 3, 0u, 0u, v6Peers, v6Toks);
				NAT_CHECK(v6Toks[1] != 0u);
				NAT_CHECK(v6Toks[2] != 0u);
				NAT_CHECK(v6Toks[1] != v6Toks[2]);
			}

			// Tailscale /32 -> /10
			const auto ts = ParseNetplayNetworkCidr("100.80.12.34/32", MakeIpv4Be(192, 168, 1, 50));
			NAT_CHECK(ts.Valid());
			NAT_CHECK(ts.Contains(MakeIpv4Be(100, 95, 2, 10)));
			NAT_CHECK(!ts.Contains(MakeIpv4Be(192, 168, 1, 99)));

			// ZeroTier RFC1918 /24
			const auto zt = ParseNetplayNetworkCidr("10.147.20.5/24", MakeIpv4Be(192, 168, 1, 50));
			NAT_CHECK(zt.Valid());
			NAT_CHECK(zt.Contains(MakeIpv4Be(10, 147, 20, 99)));
			NAT_CHECK(!zt.Contains(MakeIpv4Be(10, 147, 21, 99)));

			// Home internet adapter guard (#133)
			const auto home = ParseNetplayNetworkCidr("192.168.1.50/24", MakeIpv4Be(192, 168, 1, 50));
			NAT_CHECK(home.isHomeAdapter);
			NAT_CHECK(!home.Valid());

			// BuildPreMatchRelayConfig applies allow_vpn_lan ONLY in Direct/Rooms, NEVER Unranked!
			ScopedEnvOverride envNet("FORGLORY_NETPLAY_NETWORK", "10.147.20.5/24");
			ScopedEnvOverride envBk("FORGLORY_BACKUP_RELAYS", "eu-west=203.0.113.2:43200,jp-east=192.0.2.3:43200");
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "vpn-test";
			ho.relayRoomId = 9911u;
			ho.relayHost = "198.51.100.1";
			ho.relayPort = 43200u;
			ho.relayToken = 0x123456789ABCDEF0ull;
			ho.connectToken = 0xFEDCBA9876543210ull;
			ho.localSlot = 0;
			ho.localPort = 44500u;
			BrawlOnlineCore::MatchedPlayer lp{};
			lp.slot = 0; lp.isLocal = true; lp.endpointIp = "192.0.2.1"; lp.endpointPort = 44500u; lp.lanIp = "10.147.20.5"; lp.lanPort = 44500u;
			BrawlOnlineCore::MatchedPlayer rp{};
			rp.slot = 1; rp.isLocal = false; rp.endpointIp = "198.51.100.9"; rp.endpointPort = 44501u; rp.lanIp = "10.147.20.42"; rp.lanPort = 44501u;
			ho.players = { lp, rp };

			ho.mode = BrawlOnlineCore::SearchMode::Direct;
			const auto rcfgDirect = Detail::BuildPreMatchRelayConfig(ho);
			NAT_CHECK(rcfgDirect.peers.size() == 1u);
			NAT_CHECK(rcfgDirect.peers[0].allow_vpn_lan);
			NAT_CHECK(rcfgDirect.peer_connect_tokens[1] != 0u);
			NAT_CHECK(rcfgDirect.backup_relays.size() == 2u);
			NAT_CHECK(rcfgDirect.enable_midmatch_upgrade);
			NAT_CHECK(rcfgDirect.direct_prefer_ms == 3500u);

			ho.mode = BrawlOnlineCore::SearchMode::Unranked;
			const auto rcfgUnranked = Detail::BuildPreMatchRelayConfig(ho);
			NAT_CHECK(rcfgUnranked.peers.size() == 1u);
			NAT_CHECK(!rcfgUnranked.peers[0].allow_vpn_lan);
		}

		// 10d. Single persistent RelayClient handover across S4CP -> S4SS -> S4MS -> WiiuNetAdapter
		//      with zero unbind window, PLUS #831 disconnect burst on cancel.
		{
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "persist-handover";
			ho.mode = BrawlOnlineCore::SearchMode::Unranked;
			ho.relayRoomId = 7731u;
			ho.relayHost = "127.0.0.1";
			ho.relayPort = 43299u;
			ho.relayToken = 0x5555666677778888ull;
			ho.connectToken = 0x1111222233334444ull;
			ho.localSlot = 0;
			ho.localPort = 0u;
			BrawlOnlineCore::MatchedPlayer lp{};
			lp.slot = 0; lp.isLocal = true; lp.endpointIp = "127.0.0.1"; lp.endpointPort = 45010u;
			BrawlOnlineCore::MatchedPlayer rp{};
			rp.slot = 1; rp.isLocal = false; rp.endpointIp = "127.0.0.1"; rp.endpointPort = 45011u;
			ho.players = { lp, rp };

			std::string err;
			auto rS4cp = Detail::AcquireOrReusePreMatchRelay(ho, 46001u, &err);
			NAT_CHECK(rS4cp != nullptr && rS4cp->is_open());
			const uint16_t boundV4 = rS4cp->external_bound_port();
			NAT_CHECK(boundV4 != 0u);
			Detail::DetachPreMatchRelayPhase(rS4cp);

			// Re-attach for S4SS and S4MS: MUST return the exact same RelayClient & external port!
			auto rS4ss = Detail::AcquireOrReusePreMatchRelay(ho, 46002u, &err);
			NAT_CHECK(rS4ss.get() == rS4cp.get());
			NAT_CHECK(rS4ss->external_bound_port() == boundV4);
			Detail::DetachPreMatchRelayPhase(rS4ss);

			auto rS4ms = Detail::AcquireOrReusePreMatchRelay(ho, 46003u, &err);
			NAT_CHECK(rS4ms.get() == rS4cp.get());
			NAT_CHECK(rS4ms->external_bound_port() == boundV4);
			Detail::DetachPreMatchRelayPhase(rS4ms);

			// Adopt directly into WiiuNetAdapter::OpenSocket -> exact same bound port, zero unbind!
			Rollback::WiiuNetConfig wcfg{};
			wcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			wcfg.sessionId = ho.relayRoomId;
			wcfg.relayRoomId = ho.relayRoomId;
			wcfg.localSlot = 0;
			wcfg.numPlayers = 2;
			wcfg.bindHost = "127.0.0.1";
			wcfg.relayHost = ho.relayHost;
			wcfg.relayPort = ho.relayPort;
			wcfg.relayToken = ho.relayToken;
			wcfg.connectToken = ho.connectToken;
			wcfg.relayPeerTargets.push_back(wiiunet::RelayPeerTarget{1, "127.0.0.1", 45011u});
			wcfg.adoptedRelay = Detail::TakePersistentPreMatchRelay(
				ho.relayRoomId, 0, 2, wiiunet::RelayPolicy::kAuto);
			NAT_CHECK(wcfg.adoptedRelay.get() == rS4cp.get());

			rS4cp.reset();
			rS4ss.reset();
			rS4ms.reset();

			Rollback::WiiuNetAdapter adapter;
			NAT_CHECK(adapter.OpenSocket(wcfg, err));
			NAT_CHECK(adapter.RelayActive());
			NAT_CHECK(adapter.ExternalBoundPort() == boundV4);
			adapter.Shutdown(/*sendDisconnectBurst=*/false);

			// Cancel burst (#831): verify ClosePersistentPreMatchRelay(true) transmits S4NT kDisconnect!
			wiiunet::udp::UdpSock mockRelay = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			NAT_CHECK(mockRelay != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockRelay);
			sockaddr_in mrAddr{};
			mrAddr.sin_family = AF_INET;
			mrAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			mrAddr.sin_port = 0;
			NAT_CHECK(::bind(mockRelay, reinterpret_cast<const sockaddr*>(&mrAddr), sizeof(mrAddr)) == 0);
			wiiunet::udp::SockLen mrl = sizeof(mrAddr);
			NAT_CHECK(::getsockname(mockRelay, reinterpret_cast<sockaddr*>(&mrAddr), &mrl) == 0);
			ho.relayPort = ntohs(mrAddr.sin_port);

			auto rCancel = Detail::AcquireOrReusePreMatchRelay(ho, 46004u, &err);
			NAT_CHECK(rCancel != nullptr);
			Detail::ClosePersistentPreMatchRelay(/*sendDisconnectBurst=*/true, ho.relayRoomId, 0);
			bool sawDisconnectRelayData = false;
			const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
			while (std::chrono::steady_clock::now() < dl && !sawDisconnectRelayData)
			{
				uint8_t buf[2048]{};
				sockaddr_in from{};
				wiiunet::udp::SockLen fl = sizeof(from);
				const int n = ::recvfrom(mockRelay, reinterpret_cast<char*>(buf), sizeof(buf), 0,
				                         reinterpret_cast<sockaddr*>(&from), &fl);
				if (n <= 0)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
					continue;
				}
				wiiunet::RelayPacket rpkt{};
				if (wiiunet::decode_relay_packet(buf, static_cast<size_t>(n), rpkt) &&
				    rpkt.type == wiiunet::RelayMsgType::kRelayData && !rpkt.payload.empty())
				{
					wiiunet::WirePacket wp{};
					if (wiiunet::decode_wire_packet(
					        std::span<const uint8_t>(rpkt.payload.data(), rpkt.payload.size()), wp,
					        static_cast<uint8_t>(sizeof(wiiunet::smash4::Smash4Pad))) &&
					    wp.type == wiiunet::PacketType::kDisconnect)
					{
						sawDisconnectRelayData = true;
					}
				}
			}
			NAT_CHECK(sawDisconnectRelayData);
			wiiunet::udp::close_sock(mockRelay);
		}

		// 10e. Late SM46 Probe6 resolution while kQueuing refreshes queued ticket with local_ipv6.
		{
			MockProbe6Server probe6Srv;
			probe6Srv.holdReplies.store(true, std::memory_order_release);
			if (probe6Srv.Start())
			{
				wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				NAT_CHECK(mockMm != wiiunet::udp::kBadSock);
				wiiunet::udp::set_nonblocking(mockMm);
				sockaddr_in mmAddr{};
				mmAddr.sin_family = AF_INET;
				mmAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				mmAddr.sin_port = 0;
				NAT_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&mmAddr), sizeof(mmAddr)) == 0);
				wiiunet::udp::SockLen mml = sizeof(mmAddr);
				NAT_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&mmAddr), &mml) == 0);
				const uint16_t mmPort = ntohs(mmAddr.sin_port);

				const auto tmpDir = std::filesystem::temp_directory_path() / "forglory_nat_queue_v6_test";
				std::error_code ec;
				std::filesystem::remove_all(tmpDir, ec);
				std::filesystem::create_directories(tmpDir, ec);

				const std::string p6PortStr = std::to_string(probe6Srv.port);
				ScopedEnvOverride envP6Host("FORGLORY_PROBE6_HOST", "::1");
				ScopedEnvOverride envP6Port("FORGLORY_PROBE6_PORT", p6PortStr.c_str());

				ForGloryOnline::CoreBackend::SetActive(true);
				ForGloryOnline::CoreBackend::SetActiveManifestSha256(
					smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
				ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg");
				NAT_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Unranked, {}));

				auto recvQueueJoin = [&](smash4_online::MmPacket& outPkt) -> bool {
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
					while (std::chrono::steady_clock::now() < deadline)
					{
						uint8_t buf[2048]{};
						sockaddr_in from{};
						wiiunet::udp::SockLen fl = sizeof(from);
						const int n = ::recvfrom(mockMm, reinterpret_cast<char*>(buf), sizeof(buf), 0,
						                         reinterpret_cast<sockaddr*>(&from), &fl);
						if (n <= 0)
						{
							std::this_thread::sleep_for(std::chrono::milliseconds(2));
							continue;
						}
						smash4_online::MmPacket p{};
						if (smash4_online::decode_mm_packet(buf, static_cast<size_t>(n), p) &&
						    p.type == smash4_online::MmMsgType::kQueueJoin)
						{
							outPkt = std::move(p);
							return true;
						}
					}
					return false;
				};

				smash4_online::MmPacket initialQ{};
				NAT_CHECK(recvQueueJoin(initialQ));
				NAT_CHECK(!initialQ.local_ipv6.valid);

				// Release delayed SM46 reply -> GameAliveBeat MUST emit refreshed QueueJoin with local_ipv6!
				probe6Srv.FlushHeldReplies();
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
				ForGloryOnline::CoreBackend::GameAliveBeat();

				smash4_online::MmPacket refreshQ{};
				NAT_CHECK(recvQueueJoin(refreshQ));
				NAT_CHECK((refreshQ.flags & smash4_online::kMmFlagHasIpv6) != 0u);
				NAT_CHECK(refreshQ.local_ipv6.valid && refreshQ.local_ipv6.port != 0u);

				ForGloryOnline::CoreBackend::Shutdown();
				ForGloryOnline::CoreBackend::SetActive(false);
				wiiunet::udp::close_sock(mockMm);
				probe6Srv.Stop();
				std::filesystem::remove_all(tmpDir, ec);
			}
		}

		// 10f. FORGLORY_RELAY_POLICY=direct -> wiiunet::RelayPolicy::kDirectOnly wiring + privacy precedence.
		{
			const auto pAuto = Detail::ParseRelayPolicySetting("auto", false);
			NAT_CHECK(!pAuto.relayOnly && !pAuto.directOnly);
			const auto pNull = Detail::ParseRelayPolicySetting(nullptr, false);
			NAT_CHECK(!pNull.relayOnly && !pNull.directOnly);
			const auto pDirect = Detail::ParseRelayPolicySetting(" direct ", false);
			NAT_CHECK(!pDirect.relayOnly && pDirect.directOnly);
			const auto pDirectOnly = Detail::ParseRelayPolicySetting("DIRECT-ONLY", false);
			NAT_CHECK(!pDirectOnly.relayOnly && pDirectOnly.directOnly);
			const auto pRelayOnly = Detail::ParseRelayPolicySetting("relay-only", false);
			NAT_CHECK(pRelayOnly.relayOnly && !pRelayOnly.directOnly);
			// Explicit RELAY_ONLY=1 privacy flag always overrides RELAY_POLICY=direct.
			const auto pPrivacyWins = Detail::ParseRelayPolicySetting("direct", true);
			NAT_CHECK(pPrivacyWins.relayOnly && !pPrivacyWins.directOnly);

			// BuildPreMatchRelayConfig honors ho.directOnly -> kDirectOnly when direct peer exists,
			// while still respecting remote peer privacy (ho.relayOnly) and empty-direct fallback.
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "94001";
			ho.relayRoomId = 94001u;
			ho.region = "us-east";
			ho.relayHost = "127.0.0.1";
			ho.relayPort = 46990u;
			ho.relayToken = 0xCAFEBABE11223344ull;
			ho.connectToken = 0x0102030405060708ull;
			ho.localSlot = 0;
			ho.directOnly = true;
			ho.relayOnly = false;
			BrawlOnlineCore::MatchedPlayer lp{};
			lp.slot = 0; lp.isLocal = true; lp.endpointIp = "127.0.0.1"; lp.endpointPort = 46100u;
			BrawlOnlineCore::MatchedPlayer rp{};
			rp.slot = 1; rp.isLocal = false; rp.endpointIp = "127.0.0.1"; rp.endpointPort = 46101u;
			ho.players = { lp, rp };

			const wiiunet::RelayConfig rDirect = Detail::BuildPreMatchRelayConfig(ho);
			NAT_CHECK(rDirect.policy == wiiunet::RelayPolicy::kDirectOnly);

			ho.relayOnly = true;
			const wiiunet::RelayConfig rPeerPrivacy = Detail::BuildPreMatchRelayConfig(ho);
			NAT_CHECK(rPeerPrivacy.policy == wiiunet::RelayPolicy::kRelayOnly);

			ho.relayOnly = false;
			ho.players[1].endpointIp.clear();
			ho.players[1].endpointPort = 0u;
			const wiiunet::RelayConfig rNoDirect = Detail::BuildPreMatchRelayConfig(ho);
			NAT_CHECK(rNoDirect.policy == wiiunet::RelayPolicy::kRelayOnly);

			// End-to-end persistent pre-match adoption with directOnly=true -> zero relay traffic + kDirectOnly.
			ho.players[1].endpointIp = "127.0.0.1";
			ho.players[1].endpointPort = 46101u;
			wiiunet::udp::UdpSock mockRelay = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			NAT_CHECK(mockRelay != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockRelay);
			sockaddr_in mrAddr{};
			mrAddr.sin_family = AF_INET;
			mrAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			mrAddr.sin_port = 0;
			NAT_CHECK(::bind(mockRelay, reinterpret_cast<const sockaddr*>(&mrAddr), sizeof(mrAddr)) == 0);
			wiiunet::udp::SockLen mrl = sizeof(mrAddr);
			NAT_CHECK(::getsockname(mockRelay, reinterpret_cast<sockaddr*>(&mrAddr), &mrl) == 0);
			ho.relayPort = ntohs(mrAddr.sin_port);

			std::string err;
			auto preRelay = Detail::AcquireOrReusePreMatchRelay(ho, 46110u, &err);
			NAT_CHECK(preRelay != nullptr && preRelay->is_open());
			const uint16_t boundV4 = preRelay->external_bound_port();
			Detail::DetachPreMatchRelayPhase(preRelay);

			Rollback::WiiuNetConfig wcfg{};
			wcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			wcfg.sessionId = ho.relayRoomId;
			wcfg.relayRoomId = ho.relayRoomId;
			wcfg.localSlot = 0;
			wcfg.numPlayers = 2;
			wcfg.bindHost = "127.0.0.1";
			wcfg.relayHost = ho.relayHost;
			wcfg.relayPort = ho.relayPort;
			wcfg.relayToken = ho.relayToken;
			wcfg.connectToken = ho.connectToken;
			wcfg.directOnly = true;
			wcfg.relayPeerTargets.push_back(wiiunet::RelayPeerTarget{1, "127.0.0.1", 46101u});
			wcfg.adoptedRelay = Detail::TakePersistentPreMatchRelay(
				ho.relayRoomId, 0, 2, wiiunet::RelayPolicy::kDirectOnly);
			NAT_CHECK(wcfg.adoptedRelay.get() == preRelay.get());
			preRelay.reset();

			Rollback::WiiuNetAdapter adapter;
			NAT_CHECK(adapter.OpenSocket(wcfg, err));
			NAT_CHECK(adapter.RelayActive());
			NAT_CHECK(adapter.ExternalBoundPort() == boundV4);
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			uint8_t sink[128]{};
			sockaddr_in from{};
			wiiunet::udp::SockLen fl = sizeof(from);
			const int relayRx = ::recvfrom(mockRelay, reinterpret_cast<char*>(sink), sizeof(sink), 0,
			                               reinterpret_cast<sockaddr*>(&from), &fl);
			NAT_CHECK(relayRx <= 0); // Direct-only MUST NOT register or send traffic to the relay.
			adapter.Shutdown(/*sendDisconnectBurst=*/false);
			wiiunet::udp::close_sock(mockRelay);

			// Init() picks up FORGLORY_RELAY_POLICY=direct cleanly.
			{
				ScopedEnvOverride envPol("FORGLORY_RELAY_POLICY", "direct");
				ScopedEnvOverride envRo("FORGLORY_RELAY_ONLY", "0");
				const auto tmpDir = std::filesystem::temp_directory_path() / "forglory_relay_policy_direct_test";
				std::error_code ec;
				std::filesystem::remove_all(tmpDir, ec);
				std::filesystem::create_directories(tmpDir, ec);
				ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 19999u, "https://4glory.gg");
				NAT_CHECK(!Detail::g_relayOnly && Detail::g_directOnly);
				ForGloryOnline::CoreBackend::Shutdown();
				std::filesystem::remove_all(tmpDir, ec);
			}
		}

		std::printf("  [PASS] 10. BrawlOnline P0 & P1 NAT/IPv6/Per-Peer/Persistent-Socket/VPN/Cancel Fixes\n");
	}

	void TestWaveENatPortBlockRelayStormFrame0AndChosenAdapter()
	{
		using namespace ForGloryOnline::CoreBackend;
		using namespace ForGloryOnline::CoreBackend::NatTraversal;

		// 1. PortBlock (#1095) policy + BuildPreMatchRelayConfig + ApplyToWiiuNetConfig propagation.
		{
			ConnectOrderEndpoint changedPeer{};
			changedPeer.peerKey = "CGNAT#101";
			changedPeer.observedPort = 51024u;
			changedPeer.localPort = 43210u;
			changedPeer.slot = 1;

			ConnectOrderEndpoint staticPeer = changedPeer;
			staticPeer.observedPort = 43210u;

			in_addr selfPub{}, peerPub{}, peerLan{}, peerLo{};
			NAT_CHECK(::inet_pton(AF_INET, "198.51.100.10", &selfPub) == 1);
			NAT_CHECK(::inet_pton(AF_INET, "203.0.113.20", &peerPub) == 1);
			NAT_CHECK(::inet_pton(AF_INET, "192.168.1.50", &peerLan) == 1);
			NAT_CHECK(::inet_pton(AF_INET, "127.0.0.1", &peerLo) == 1);

			NAT_CHECK(ShouldEnablePortBlockForPeer(changedPeer, peerPub.s_addr, selfPub.s_addr, false, false, false));
			NAT_CHECK(!ShouldEnablePortBlockForPeer(staticPeer, peerPub.s_addr, selfPub.s_addr, false, false, false));
			NAT_CHECK(!ShouldEnablePortBlockForPeer(changedPeer, peerLan.s_addr, selfPub.s_addr, false, false, false));
			NAT_CHECK(!ShouldEnablePortBlockForPeer(changedPeer, peerLo.s_addr, selfPub.s_addr, false, false, false));
			NAT_CHECK(!ShouldEnablePortBlockForPeer(changedPeer, selfPub.s_addr, selfPub.s_addr, false, false, false));
			NAT_CHECK(!ShouldEnablePortBlockForPeer(changedPeer, peerPub.s_addr, selfPub.s_addr, true, false, false));
			NAT_CHECK(!ShouldEnablePortBlockForPeer(changedPeer, peerPub.s_addr, selfPub.s_addr, false, true, false));
			NAT_CHECK(!ShouldEnablePortBlockForPeer(changedPeer, peerPub.s_addr, selfPub.s_addr, false, false, true));

			// Pre-close TTL=2 opener guards: must skip on DS-Lite, holdPeerFirstV4, same-NAT, LAN, loopback, relayOnly.
			NAT_CHECK(ShouldSendPreCloseTtl2Opener(peerPub.s_addr, selfPub.s_addr, false, false, false, false));
			NAT_CHECK(!ShouldSendPreCloseTtl2Opener(peerPub.s_addr, selfPub.s_addr, true, false, false, false));
			NAT_CHECK(!ShouldSendPreCloseTtl2Opener(peerPub.s_addr, selfPub.s_addr, false, true, false, false));
			NAT_CHECK(!ShouldSendPreCloseTtl2Opener(selfPub.s_addr, selfPub.s_addr, false, false, false, false));
			NAT_CHECK(!ShouldSendPreCloseTtl2Opener(peerLan.s_addr, selfPub.s_addr, false, false, false, false));
			NAT_CHECK(!ShouldSendPreCloseTtl2Opener(peerPub.s_addr, selfPub.s_addr, false, false, true, false));

			// First attempt vs retry early_port_block propagation through BuildPreMatchRelayConfig and ApplyToWiiuNetConfig.
			// Clear CTest's FORGLORY_LOOPBACK_BIND=1 env for pure config propagation checks.
			ScopedEnvOverride clearDisable1("SM4SHNET_DISABLE_NAT_TRAVERSAL", "");
			ScopedEnvOverride clearDisable2("FORGLORY_DISABLE_NAT_TRAVERSAL", "");
			ScopedEnvOverride clearLoopBind1("FORGLORY_LOOPBACK_BIND", "");
			ScopedEnvOverride clearLoopBind2("SM4SHNET_LOOPBACK_BIND", "");
			GlobalNatTraversal().ClearDirectConnectFailures();
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "wave-e-pb-1";
			ho.relayRoomId = 95001u;
			ho.region = "us-east";
			ho.relayHost = "198.51.100.99";
			ho.relayPort = 43114u;
			ho.relayToken = 0x1122334455667788ull;
			ho.connectToken = 0x8877665544332211ull;
			ho.localSlot = 0;
			ho.localPort = 43000u;
			BrawlOnlineCore::MatchedPlayer lp{};
			lp.slot = 0; lp.isLocal = true; lp.connectCode = "SELF#1";
			lp.endpointIp = "198.51.100.10"; lp.endpointPort = 43000u;
			lp.lanIp = "192.168.1.10"; lp.lanPort = 43000u;
			BrawlOnlineCore::MatchedPlayer rp{};
			rp.slot = 1; rp.isLocal = false; rp.connectCode = "CGNAT#101";
			rp.endpointIp = "203.0.113.20"; rp.endpointPort = 51024u;
			rp.lanIp = "192.168.1.50"; rp.lanPort = 43210u;
			ho.players = { lp, rp };

			const wiiunet::RelayConfig rFirst = Detail::BuildPreMatchRelayConfig(ho);
			NAT_CHECK(rFirst.peers.size() == 1u);
			NAT_CHECK(rFirst.peers[0].peer_port_changed);
			NAT_CHECK(!rFirst.peers[0].early_port_block);

			GlobalNatTraversal().NoteDirectConnectOutcome("CGNAT#101", false);
			const wiiunet::RelayConfig rRetry = Detail::BuildPreMatchRelayConfig(ho);
			NAT_CHECK(rRetry.peers.size() == 1u);
			NAT_CHECK(rRetry.peers[0].peer_port_changed);
			NAT_CHECK(rRetry.peers[0].early_port_block);

			// Verify ApplyToWiiuNetConfig also propagates peer_port_changed and early_port_block.
			NatTraversalManager mgr;
			NatTraversalConfig ncfg{};
			ncfg.mmHost = "127.0.0.1";
			ncfg.mmPort = 43113u;
			ncfg.disableSharedBootDiscovery = true;
			mgr.Init(ncfg);
			mgr.NoteDirectConnectOutcome("CGNAT#101", false);

			smash4_online::MatchAssignment ma{};
			ma.match_id = 95002u;
			ma.local_slot = 0u;
			ma.num_players = 2u;
			ma.self_observed_ext_ipv4_be = selfPub.s_addr;
			ma.self_observed_ext_port = 43000u;
			smash4_online::MatchedPeerInfo p0{};
			p0.slot = 0u; p0.ext_ipv4_be = selfPub.s_addr; p0.ext_port = 43000u; p0.lan_port = 43000u; p0.player_tag = "SELF#1";
			smash4_online::MatchedPeerInfo p1{};
			p1.slot = 1u; p1.ext_ipv4_be = peerPub.s_addr; p1.ext_port = 51024u; p1.lan_port = 43210u; p1.player_tag = "CGNAT#101";
			ma.peers = { p0, p1 };

			Rollback::WiiuNetConfig wcfg{};
			wcfg.localSlot = 0;
			wcfg.numPlayers = 2;
			wcfg.listenPort = 43000u;
			mgr.ApplyToWiiuNetConfig(wcfg, &ma, 43000u, false);
			NAT_CHECK(wcfg.relayPeerTargets.size() == 1u);
			NAT_CHECK(wcfg.relayPeerTargets[0].peer_port_changed);
			NAT_CHECK(wcfg.relayPeerTargets[0].early_port_block);
			mgr.Shutdown();
			GlobalNatTraversal().ClearDirectConnectFailures();
		}

		// 2. Private Room direct port preservation helper + MmUdpSocket::EnsureOpenWithLocalPort.
		{
			NAT_CHECK(ShouldPreserveRoomUdpPortOnMatchEnd(true, 45100u, true));
			NAT_CHECK(!ShouldPreserveRoomUdpPortOnMatchEnd(false, 45100u, true));
			NAT_CHECK(!ShouldPreserveRoomUdpPortOnMatchEnd(true, 0u, true));
			NAT_CHECK(!ShouldPreserveRoomUdpPortOnMatchEnd(true, 45100u, false));

			Detail::MmUdpSocket sock;
			NAT_CHECK(sock.ConfigureEndpoint("127.0.0.1", 43113u));
			NAT_CHECK(sock.EnsureOpen());
			const uint16_t origPort = sock.LocalPort();
			NAT_CHECK(origPort != 0u);
			sock.Close();
			NAT_CHECK(sock.EnsureOpenWithLocalPort(origPort));
			NAT_CHECK(sock.LocalPort() == origPort);

			// If preferred port is busy, EnsureOpenWithLocalPort falls back cleanly to ephemeral port.
			sock.Close();
			wiiunet::udp::UdpSock blocker = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			NAT_CHECK(blocker != wiiunet::udp::kBadSock);
			sockaddr_in ba{};
			ba.sin_family = AF_INET;
			ba.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			ba.sin_port = htons(origPort);
			if (::bind(blocker, reinterpret_cast<const sockaddr*>(&ba), sizeof(ba)) == 0)
			{
				NAT_CHECK(sock.EnsureOpenWithLocalPort(origPort));
				NAT_CHECK(sock.LocalPort() != 0u && sock.LocalPort() != origPort);
			}
			sock.Close();
			wiiunet::udp::close_sock(blocker);
		}

		// 3. Frame0Barrier transport-liveness widening (20s -> 40s only while alive; fast abort when dark).
		{
			const uint64_t base20s = Rollback::ComputeFrame0BarrierTimeoutUs(8'000'000ull);
			NAT_CHECK(base20s == 20'000'000ull);
			NAT_CHECK(!Rollback::ShouldTimeoutFrame0Barrier(19'000'000ull, base20s, false));
			NAT_CHECK(Rollback::ShouldTimeoutFrame0Barrier(20'000'000ull, base20s, false));
			NAT_CHECK(!Rollback::ShouldTimeoutFrame0Barrier(25'000'000ull, base20s, true));
			NAT_CHECK(!Rollback::ShouldTimeoutFrame0Barrier(39'999'999ull, base20s, true));
			NAT_CHECK(Rollback::ShouldTimeoutFrame0Barrier(40'000'000ull, base20s, true));
			// Short custom unit-test timeout (<5s) stays fast with default ceiling.
			NAT_CHECK(Rollback::ShouldTimeoutFrame0Barrier(500'000ull, 500'000ull, true));
			NAT_CHECK(!Rollback::ShouldTimeoutFrame0Barrier(500'000ull, 500'000ull, true, 1'000'000ull));
			NAT_CHECK(Rollback::ShouldTimeoutFrame0Barrier(1'000'000ull, 500'000ull, true, 1'000'000ull));
		}

		// 4. WiiuNetAdapter::SetMenuLoadGrace toggle across Game 1 -> Game 2 load pause.
		{
			Rollback::WiiuNetConfig wcfg{};
			wcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			wcfg.sessionId = 95003u;
			wcfg.relayRoomId = 95003u;
			wcfg.localSlot = 0;
			wcfg.numPlayers = 2;
			wcfg.bindHost = "127.0.0.1";
			wcfg.relayHost = "127.0.0.1";
			wcfg.relayPort = 46991u;
			wcfg.relayToken = 0xAABBCCDDEEFF0011ull;
			wcfg.connectToken = 0x1100FFEEDDCCBBAAull;
			wcfg.directOnly = true;
			wcfg.relayPeerTargets.push_back(wiiunet::RelayPeerTarget{1, "127.0.0.1", 46992u});

			Rollback::WiiuNetAdapter adapter;
			std::string err;
			NAT_CHECK(adapter.OpenSocket(wcfg, err));
			NAT_CHECK(!adapter.MenuLoadGrace());
			adapter.SetMenuLoadGrace(true);
			NAT_CHECK(adapter.MenuLoadGrace());
			adapter.SetMenuLoadGrace(false);
			NAT_CHECK(!adapter.MenuLoadGrace());
			NAT_CHECK(adapter.ResetForNextMatchPreserveTransport(2u, 0x9999ull, false));
			NAT_CHECK(adapter.MenuLoadGrace());
			adapter.Shutdown(/*sendDisconnectBurst=*/false);
		}

		// 5. Dual-stack single-relay IPv6 backup JSON parsing + Tier-1 backup selection.
		{
			const std::string json =
				R"([{"region":"us-east","host":"relay.4glory.gg","ipv6":"2600:3c05::2000:efff:fe84:60a","port":43114}])";
			std::vector<wiiunet::RelayRegionEndpoint> parsed;
			NAT_CHECK(Detail::ParseRelaysJsonString(json, parsed));
			NAT_CHECK(parsed.size() == 2u);
			NAT_CHECK(parsed[0].host == "relay.4glory.gg" && !parsed[0].standby);
			NAT_CHECK(parsed[1].host == "2600:3c05::2000:efff:fe84:60a" && parsed[1].port == 43114u && parsed[1].standby);

			const auto backups = Detail::BuildBackupRelaysList(parsed, "relay.4glory.gg", 43114u, 2u, "us-east");
			NAT_CHECK(backups.size() == 1u);
			NAT_CHECK(backups[0].host == "2600:3c05::2000:efff:fe84:60a");
			NAT_CHECK(backups[0].port == 43114u);
			NAT_CHECK(backups[0].standby);
		}

		// 6. ChosenAdapter (#1096) SM4R kProbePing -> kProbePong reachability probe.
		{
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock mockSrv = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			NAT_CHECK(mockSrv != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockSrv);
			sockaddr_in sa{};
			sa.sin_family = AF_INET;
			sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			sa.sin_port = 0;
			NAT_CHECK(::bind(mockSrv, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
			wiiunet::udp::SockLen sl = sizeof(sa);
			NAT_CHECK(::getsockname(mockSrv, reinterpret_cast<sockaddr*>(&sa), &sl) == 0);
			const uint16_t srvPort = ntohs(sa.sin_port);

			std::atomic<bool> stopSrv{ false };
			std::atomic<bool> answerPings{ true };
			std::thread srvThread([&]() {
				uint8_t rx[512]{};
				std::vector<uint8_t> tx;
				while (!stopSrv.load(std::memory_order_acquire))
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen fl = sizeof(from);
					const int n = ::recvfrom(mockSrv, reinterpret_cast<char*>(rx), sizeof(rx), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fl);
					if (n > 0 && answerPings.load(std::memory_order_acquire))
					{
						wiiunet::RelayPacket ping{};
						if (wiiunet::decode_relay_packet(rx, static_cast<size_t>(n), ping) &&
						    ping.type == wiiunet::RelayMsgType::kProbePing)
						{
							wiiunet::RelayPacket pong{};
							pong.type = wiiunet::RelayMsgType::kProbePong;
							pong.probe_id = ping.probe_id;
							pong.client_send_us = ping.client_send_us;
							pong.region_id = "mm";
							if (wiiunet::encode_relay_packet(pong, tx))
							{
								(void)::sendto(mockSrv, reinterpret_cast<const char*>(tx.data()),
								               static_cast<int>(tx.size()), 0,
								               reinterpret_cast<const sockaddr*>(&from), fl);
							}
						}
					}
					else
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
					}
				}
			});

			wiiunet::NetworkAdapterInfo dummyAdapter{};
			dummyAdapter.address = "127.0.0.1";
			dummyAdapter.if_index = 0u;
			std::atomic<bool> cancel{ false };

			// Production guard: loopback server rejected when allowLoopbackForTest=false.
			NAT_CHECK(!ProbeAdapterReachesServer(dummyAdapter, "127.0.0.1", srvPort, 500u, cancel, false));
			// Loopback test mode: receives matching SM4R kProbePong cleanly.
			NAT_CHECK(ProbeAdapterReachesServer(dummyAdapter, "127.0.0.1", srvPort, 1000u, cancel, true));
			// Silent server: returns false cleanly when timeout expires.
			answerPings.store(false, std::memory_order_release);
			NAT_CHECK(!ProbeAdapterReachesServer(dummyAdapter, "127.0.0.1", srvPort, 150u, cancel, true));
			// Cancelled flag: aborts immediately.
			cancel.store(true, std::memory_order_release);
			NAT_CHECK(!ProbeAdapterReachesServer(dummyAdapter, "127.0.0.1", srvPort, 1000u, cancel, true));

			stopSrv.store(true, std::memory_order_release);
			srvThread.join();
			wiiunet::udp::close_sock(mockSrv);

			// P2 regression: kProbePong with matching probe_id from a DIFFERENT source port (spoofed)
			// MUST be rejected (must verify from == dst IP & port).
			{
				wiiunet::udp::UdpSock targetSrv = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				wiiunet::udp::UdpSock spoofSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				NAT_CHECK(targetSrv != wiiunet::udp::kBadSock && spoofSock != wiiunet::udp::kBadSock);
				wiiunet::udp::set_nonblocking(targetSrv);
				sockaddr_in tsa{};
				tsa.sin_family = AF_INET;
				tsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				tsa.sin_port = 0;
				NAT_CHECK(::bind(targetSrv, reinterpret_cast<const sockaddr*>(&tsa), sizeof(tsa)) == 0);
				wiiunet::udp::SockLen tsl = sizeof(tsa);
				NAT_CHECK(::getsockname(targetSrv, reinterpret_cast<sockaddr*>(&tsa), &tsl) == 0);
				const uint16_t targetPort = ntohs(tsa.sin_port);

				sockaddr_in ssa{};
				ssa.sin_family = AF_INET;
				ssa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				ssa.sin_port = 0;
				NAT_CHECK(::bind(spoofSock, reinterpret_cast<const sockaddr*>(&ssa), sizeof(ssa)) == 0);

				std::atomic<bool> stopSpoof{ false };
				std::atomic<int> spoofSent{ 0 };
				std::thread spoofThread([&]() {
					uint8_t rx[512]{};
					std::vector<uint8_t> tx;
					while (!stopSpoof.load(std::memory_order_acquire))
					{
						sockaddr_in from{};
						wiiunet::udp::SockLen fl = sizeof(from);
						const int n = ::recvfrom(targetSrv, reinterpret_cast<char*>(rx), sizeof(rx), 0,
						                         reinterpret_cast<sockaddr*>(&from), &fl);
						if (n > 0)
						{
							wiiunet::RelayPacket ping{};
							if (wiiunet::decode_relay_packet(rx, static_cast<size_t>(n), ping) &&
							    ping.type == wiiunet::RelayMsgType::kProbePing)
							{
								wiiunet::RelayPacket pong{};
								pong.type = wiiunet::RelayMsgType::kProbePong;
								pong.probe_id = ping.probe_id;
								pong.client_send_us = ping.client_send_us;
								pong.region_id = "spoof";
								if (wiiunet::encode_relay_packet(pong, tx))
								{
									// Send valid probe_id reply from DIFFERENT UDP port (spoofSock != targetSrv)!
									(void)::sendto(spoofSock, reinterpret_cast<const char*>(tx.data()),
									               static_cast<int>(tx.size()), 0,
									               reinterpret_cast<const sockaddr*>(&from), fl);
									spoofSent.fetch_add(1, std::memory_order_relaxed);
								}
							}
						}
						else
						{
							std::this_thread::sleep_for(std::chrono::milliseconds(5));
						}
					}
				});

				std::atomic<bool> spoofCancel{ false };
				NAT_CHECK(!ProbeAdapterReachesServer(dummyAdapter, "127.0.0.1", targetPort, 200u, spoofCancel, true));
				NAT_CHECK(spoofSent.load(std::memory_order_relaxed) >= 1);

				stopSpoof.store(true, std::memory_order_release);
				spoofThread.join();
				wiiunet::udp::close_sock(spoofSock);
				wiiunet::udp::close_sock(targetSrv);
			}

			// P1 regression: MaybeStartChosenAdapterProbeUnlocked MUST loop while draining
			// m_chosenAdapterThread.joinable() before assigning a new std::thread (preventing
			// std::terminate() when concurrent SetChosenNetworkCidr / UpdateEndpoint / Poll race).
			{
				const std::filesystem::path srcPath =
					std::filesystem::path(CEMU_REPO_ROOT_DIR) / "src/Cafe/Online/ForGlory/CoreBackendNatTraversal.cpp";
				std::ifstream ifs(srcPath, std::ios::binary);
				NAT_CHECK(ifs.is_open());
				std::ostringstream oss;
				oss << ifs.rdbuf();
				const std::string src = oss.str();
				const size_t fnPos = src.find("void NatTraversalManager::MaybeStartChosenAdapterProbeUnlocked(");
				NAT_CHECK(fnPos != std::string::npos);
				const size_t nextFn = src.find("void NatTraversalManager::SetChosenNetworkCidr(", fnPos);
				NAT_CHECK(nextFn != std::string::npos && nextFn > fnPos);
				const std::string fnBody = src.substr(fnPos, nextFn - fnPos);
				const bool hasDrainLoop =
					(fnBody.find("while (m_chosenAdapterThread.joinable())") != std::string::npos) ||
					(fnBody.find("for (;;)") != std::string::npos &&
					 fnBody.find("if (m_chosenAdapterThread.joinable())") != std::string::npos);
				NAT_CHECK(hasDrainLoop);

				// Concurrent stress test across SetChosenNetworkCidr / UpdateEndpoint / Poll / Shutdown.
				NatTraversalManager mgr;
				NatTraversalConfig cfg{};
				cfg.mmHost = "198.51.100.1";
				cfg.mmPort = 44444u;
				cfg.relayOnly = false;
				cfg.disableSharedBootDiscovery = true;
				mgr.Init(cfg);
				std::vector<std::thread> racers;
				for (int tid = 0; tid < 4; ++tid)
				{
					racers.emplace_back([&, tid]() {
						for (int i = 0; i < 15; ++i)
						{
							if ((tid + i) % 3 == 0)
								mgr.SetChosenNetworkCidr((i % 2 == 0) ? "127.0.0.1/8" : "192.0.2.10/24");
							else if ((tid + i) % 3 == 1)
								mgr.UpdateEndpoint("198.51.100.1", static_cast<uint16_t>(44444u + (i % 2)), false);
							else
								mgr.Poll();
						}
					});
				}
				for (auto& r : racers)
					r.join();
				mgr.Shutdown();
			}

			// P1 regression: Linux apply_chosen_adapter MUST NOT reference unguarded
			// IP_UNICAST_IF / IPV6_UNICAST_IF (absent from Linux <netinet/in.h>).
			{
				const std::filesystem::path natSrcPath =
					std::filesystem::path(CEMU_REPO_ROOT_DIR) / "dependencies/wiiunet/src/nat_traversal.cpp";
				std::ifstream ifs(natSrcPath, std::ios::binary);
				NAT_CHECK(ifs.is_open());
				std::ostringstream oss;
				oss << ifs.rdbuf();
				const std::string src = oss.str();
				const size_t fnPos = src.find("bool apply_chosen_adapter(");
				NAT_CHECK(fnPos != std::string::npos);
				const size_t linuxPos = src.find("#elif defined(__linux__)", fnPos);
				const size_t nextElse = src.find("\n#else", linuxPos);
				NAT_CHECK(linuxPos != std::string::npos && nextElse != std::string::npos && nextElse > linuxPos);
				const std::string linuxBranch = src.substr(linuxPos, nextElse - linuxPos);
				if (linuxBranch.find("IP_UNICAST_IF") != std::string::npos ||
				    linuxBranch.find("IPV6_UNICAST_IF") != std::string::npos)
				{
					NAT_CHECK(linuxBranch.find("#if defined(IP_UNICAST_IF) && defined(IPV6_UNICAST_IF)") != std::string::npos);
				}
			}
		}

		std::printf("  [PASS] 11. Wave E PortBlock, Room Port Preservation, Frame0 Liveness, IPv6 Backup & ChosenAdapter\n");
	}

	void TestManualPortForwardingAndPortCheck()
	{
		using namespace ForGloryOnline::CoreBackend;
		using namespace ForGloryOnline::CoreBackend::NatTraversal;
		wiiunet::udp::ensure_wsa();

		// 1. ParseManualPort / NormalizeManualPort / FORGLORY_MANUAL_PORT env resolution.
		{
			NAT_CHECK(NormalizeManualPort(0) == 0u);
			NAT_CHECK(NormalizeManualPort(-1) == 0u);
			NAT_CHECK(NormalizeManualPort(1023) == 0u);
			NAT_CHECK(NormalizeManualPort(1024) == 1024u);
			NAT_CHECK(NormalizeManualPort(41000) == 41000u);
			NAT_CHECK(NormalizeManualPort(65535) == 65535u);
			NAT_CHECK(NormalizeManualPort(65536) == 0u);

			NAT_CHECK(ParseManualPort("") == 0u);
			NAT_CHECK(ParseManualPort("0") == 0u);
			NAT_CHECK(ParseManualPort("80") == 0u);
			NAT_CHECK(ParseManualPort("1023") == 0u);
			NAT_CHECK(ParseManualPort(" 41000 ") == 41000u);
			NAT_CHECK(ParseManualPort("65535") == 65535u);
			NAT_CHECK(ParseManualPort("65536") == 0u);
			NAT_CHECK(ParseManualPort("41000abc") == 0u);
			NAT_CHECK(ParseManualPort("-41000") == 0u);

			{
				ScopedEnvOverride e1("FORGLORY_MANUAL_PORT", "41234");
				ScopedEnvOverride e2("SM4SHNET_MANUAL_PORT", "");
				NAT_CHECK(ResolveManualPortFromEnv() == 41234u);
			}
			{
				ScopedEnvOverride e1("FORGLORY_MANUAL_PORT", "500");
				ScopedEnvOverride e2("SM4SHNET_MANUAL_PORT", "42000");
				// Explicit FORGLORY_MANUAL_PORT=500 (invalid) resolves to 0 (Auto), never silently falling through.
				NAT_CHECK(ResolveManualPortFromEnv() == 0u);
			}
		}

		// 2. SM4P v1 codec parity & anti-amplification invariants.
		{
			const std::string tok = "0123456789abcdef0123456789abcdef";
			std::vector<uint8_t> req;
			NAT_CHECK(EncodePortCheckRequest(41000u, tok, req));
			NAT_CHECK(req.size() == kPortCheckRequestLen);
			uint16_t parsedPort = 0u;
			std::string parsedTok;
			NAT_CHECK(ParsePortCheckRequest(req.data(), req.size(), parsedPort, parsedTok));
			NAT_CHECK(parsedPort == 41000u);
			NAT_CHECK(parsedTok == tok);

			const auto ans = BuildPortCheckAnswer(tok);
			const auto prb = BuildPortCheckProbe(tok);
			NAT_CHECK(ans.size() == 21u);
			NAT_CHECK(prb.size() == 37u);
			NAT_CHECK(ans.size() <= 64u && prb.size() <= 64u);
			NAT_CHECK(ans.size() + prb.size() < req.size());

			// Bad requests rejected: privileged port, truncated payload, short token.
			std::vector<uint8_t> bad;
			NAT_CHECK(!EncodePortCheckRequest(80u, tok, bad));
			NAT_CHECK(!EncodePortCheckRequest(41000u, "short", bad));
			NAT_CHECK(!ParsePortCheckRequest(req.data(), req.size() - 1u, parsedPort, parsedTok));
		}

		// Helper to allocate a currently free ephemeral loopback UDP port and release it for pinned testing.
		auto pickFreePort = [](bool v6) -> uint16_t {
			wiiunet::udp::UdpSock s = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s == wiiunet::udp::kBadSock)
				return 0u;
			uint16_t port = 0u;
			if (!v6)
			{
				sockaddr_in sa{};
				sa.sin_family = AF_INET;
				sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				sa.sin_port = 0;
				if (::bind(s, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0)
				{
					wiiunet::udp::SockLen len = static_cast<wiiunet::udp::SockLen>(sizeof(sa));
					if (::getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len) == 0)
						port = ntohs(sa.sin_port);
				}
			}
			else
			{
				const int one = 1;
				(void)::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
				sockaddr_in6 sa6{};
				sa6.sin6_family = AF_INET6;
				sa6.sin6_addr = in6addr_loopback;
				sa6.sin6_port = 0;
				if (::bind(s, reinterpret_cast<const sockaddr*>(&sa6), sizeof(sa6)) == 0)
				{
					wiiunet::udp::SockLen len = static_cast<wiiunet::udp::SockLen>(sizeof(sa6));
					if (::getsockname(s, reinterpret_cast<sockaddr*>(&sa6), &len) == 0)
						port = ntohs(sa6.sin6_port);
				}
			}
			wiiunet::udp::close_sock(s);
			return port;
		};

		// 3. Live SM4P PortCheck round-trip: Open (IPv4 & IPv6), Closed (blocked), InUse (busy), Unknown (unreachable).
		auto runMockPortCheckServer = [](bool v6, bool sendProbe, uint16_t& outPort, std::atomic<bool>& stopFlag,
		                                 std::atomic<uint16_t>& outProberPort) -> std::thread {
			wiiunet::udp::UdpSock srv = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			wiiunet::udp::UdpSock prober = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			wiiunet::udp::set_nonblocking(srv);
			wiiunet::udp::set_nonblocking(prober);
			outPort = 0u;
			if (!v6)
			{
				sockaddr_in sa{};
				sa.sin_family = AF_INET;
				sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				sa.sin_port = 0;
				(void)::bind(srv, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa));
				wiiunet::udp::SockLen len = static_cast<wiiunet::udp::SockLen>(sizeof(sa));
				if (::getsockname(srv, reinterpret_cast<sockaddr*>(&sa), &len) == 0)
					outPort = ntohs(sa.sin_port);
				sa.sin_port = 0;
				(void)::bind(prober, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa));
				len = static_cast<wiiunet::udp::SockLen>(sizeof(sa));
				if (::getsockname(prober, reinterpret_cast<sockaddr*>(&sa), &len) == 0)
					outProberPort.store(ntohs(sa.sin_port), std::memory_order_release);
			}
			else
			{
				const int one = 1;
				(void)::setsockopt(srv, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
				(void)::setsockopt(prober, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
				sockaddr_in6 sa6{};
				sa6.sin6_family = AF_INET6;
				sa6.sin6_addr = in6addr_loopback;
				sa6.sin6_port = 0;
				(void)::bind(srv, reinterpret_cast<const sockaddr*>(&sa6), sizeof(sa6));
				wiiunet::udp::SockLen len = static_cast<wiiunet::udp::SockLen>(sizeof(sa6));
				if (::getsockname(srv, reinterpret_cast<sockaddr*>(&sa6), &len) == 0)
					outPort = ntohs(sa6.sin6_port);
				sa6.sin6_port = 0;
				(void)::bind(prober, reinterpret_cast<const sockaddr*>(&sa6), sizeof(sa6));
				len = static_cast<wiiunet::udp::SockLen>(sizeof(sa6));
				if (::getsockname(prober, reinterpret_cast<sockaddr*>(&sa6), &len) == 0)
					outProberPort.store(ntohs(sa6.sin6_port), std::memory_order_release);
			}
			return std::thread([srv, prober, v6, sendProbe, &stopFlag]() {
				uint8_t buf[256]{};
				while (!stopFlag.load(std::memory_order_acquire))
				{
					sockaddr_storage from{};
					wiiunet::udp::SockLen fromLen = static_cast<wiiunet::udp::SockLen>(sizeof(from));
					const int n = ::recvfrom(srv, reinterpret_cast<char*>(buf), sizeof(buf), 0,
						reinterpret_cast<sockaddr*>(&from), &fromLen);
					if (n > 0)
					{
						uint16_t reqPort = 0u;
						std::string tok;
						if (ParsePortCheckRequest(buf, static_cast<size_t>(n), reqPort, tok))
						{
							const auto ans = BuildPortCheckAnswer(tok);
							(void)::sendto(srv, reinterpret_cast<const char*>(ans.data()),
								static_cast<int>(ans.size()), 0,
								reinterpret_cast<const sockaddr*>(&from), fromLen);
							if (sendProbe)
							{
								sockaddr_storage dst = from;
								if (!v6)
									reinterpret_cast<sockaddr_in*>(&dst)->sin_port = htons(reqPort);
								else
									reinterpret_cast<sockaddr_in6*>(&dst)->sin6_port = htons(reqPort);
								const auto prb = BuildPortCheckProbe(tok);
								(void)::sendto(prober, reinterpret_cast<const char*>(prb.data()),
									static_cast<int>(prb.size()), 0,
									reinterpret_cast<const sockaddr*>(&dst), fromLen);
							}
						}
					}
					else
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(3));
					}
				}
				wiiunet::udp::close_sock(prober);
				wiiunet::udp::close_sock(srv);
			});
		};

		// 3a. IPv4 Open
		{
			std::atomic<bool> stop{ false };
			std::atomic<bool> cancel{ false };
			std::atomic<uint16_t> proberPort{ 0u };
			uint16_t srvPort = 0u;
			std::thread srvThread = runMockPortCheckServer(/*v6=*/false, /*sendProbe=*/true, srvPort, stop, proberPort);
			const uint16_t testPort = pickFreePort(false);
			NAT_CHECK(srvPort != 0u && testPort >= kManualPortMin);
			NAT_CHECK(proberPort.load(std::memory_order_acquire) != srvPort);
			const auto res = CheckManualPortReachability(testPort, "127.0.0.1", srvPort, cancel, std::nullopt, 1500u, 300u, 200u);
			NAT_CHECK(res == PortCheckResult::Open);
			stop.store(true, std::memory_order_release);
			srvThread.join();
		}

		// 3b. IPv6 Open
		{
			std::atomic<bool> stop{ false };
			std::atomic<bool> cancel{ false };
			std::atomic<uint16_t> proberPort{ 0u };
			uint16_t srvPort = 0u;
			std::thread srvThread = runMockPortCheckServer(/*v6=*/true, /*sendProbe=*/true, srvPort, stop, proberPort);
			const uint16_t testPort = pickFreePort(true);
			if (srvPort != 0u && testPort >= kManualPortMin)
			{
				const auto res = CheckManualPortReachability(testPort, "::1", srvPort, cancel, std::nullopt, 1500u, 300u, 200u);
				NAT_CHECK(res == PortCheckResult::Open);
			}
			stop.store(true, std::memory_order_release);
			srvThread.join();
		}

		// 3c. IPv4 Closed (answer arrives, probe dropped by simulated firewall/NAT)
		{
			std::atomic<bool> stop{ false };
			std::atomic<bool> cancel{ false };
			std::atomic<uint16_t> proberPort{ 0u };
			uint16_t srvPort = 0u;
			std::thread srvThread = runMockPortCheckServer(/*v6=*/false, /*sendProbe=*/false, srvPort, stop, proberPort);
			const uint16_t testPort = pickFreePort(false);
			const auto res = CheckManualPortReachability(testPort, "127.0.0.1", srvPort, cancel, std::nullopt, 1500u, 200u, 200u);
			NAT_CHECK(res == PortCheckResult::Closed);
			stop.store(true, std::memory_order_release);
			srvThread.join();
		}

		// 3d. InUse when another socket holds the port
		{
			wiiunet::udp::UdpSock holder = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			sockaddr_in sa{};
			sa.sin_family = AF_INET;
			sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			sa.sin_port = 0;
			NAT_CHECK(::bind(holder, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
			wiiunet::udp::SockLen len = static_cast<wiiunet::udp::SockLen>(sizeof(sa));
			NAT_CHECK(::getsockname(holder, reinterpret_cast<sockaddr*>(&sa), &len) == 0);
			const uint16_t busyPort = ntohs(sa.sin_port);
			std::atomic<bool> cancel{ false };
			const auto res = CheckManualPortReachability(busyPort, "127.0.0.1", 43113u, cancel, std::nullopt, 500u, 150u, 80u);
			NAT_CHECK(res == PortCheckResult::InUse);
			wiiunet::udp::close_sock(holder);
		}

		// 3e. Unknown when server does not answer
		{
			wiiunet::udp::UdpSock blackhole = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			sockaddr_in sa{};
			sa.sin_family = AF_INET;
			sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			sa.sin_port = 0;
			NAT_CHECK(::bind(blackhole, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
			wiiunet::udp::SockLen len = static_cast<wiiunet::udp::SockLen>(sizeof(sa));
			NAT_CHECK(::getsockname(blackhole, reinterpret_cast<sockaddr*>(&sa), &len) == 0);
			const uint16_t silentSrvPort = ntohs(sa.sin_port);
			const uint16_t testPort = pickFreePort(false);
			std::atomic<bool> cancel{ false };
			const auto res = CheckManualPortReachability(testPort, "127.0.0.1", silentSrvPort, cancel, std::nullopt, 150u, 100u, 80u);
			NAT_CHECK(res == PortCheckResult::Unknown);
			wiiunet::udp::close_sock(blackhole);
		}

		// 4. Pinned UDP bind & graceful busy-port fallback in MmUdpSocket, GameplayPortReservation, and WiiuNetAdapter.
		{
			const uint16_t freePort = pickFreePort(false);
			NAT_CHECK(freePort >= kManualPortMin);

			// 4a. MmUdpSocket pins freePort when free, falls back to ephemeral when busy.
			Detail::MmUdpSocket mmSock;
			mmSock.SetPreferredManualPort(freePort);
			NAT_CHECK(mmSock.ConfigureEndpoint("127.0.0.1", 43113u));
			NAT_CHECK(mmSock.EnsureOpen());
			NAT_CHECK(mmSock.LocalPort() == freePort);
			NAT_CHECK(!mmSock.LastBindFellBackFromManualPort());

			// Hold `freePort` via `mmSock`, open a second MmUdpSocket requesting the same port -> graceful fallback!
			Detail::MmUdpSocket mmSock2;
			mmSock2.SetPreferredManualPort(freePort);
			NAT_CHECK(mmSock2.ConfigureEndpoint("127.0.0.1", 43113u));
			NAT_CHECK(mmSock2.EnsureOpen());
			NAT_CHECK(mmSock2.LocalPort() != 0u);
			NAT_CHECK(mmSock2.LocalPort() != freePort);
			NAT_CHECK(mmSock2.LastBindFellBackFromManualPort());
			mmSock2.Close();
			mmSock.Close();

			// 4b. GameplayPortReservation pins freePort when free, falls back gracefully when busy.
			Detail::GameplayPortReservation res1;
			{
				ScopedEnvOverride lb("FORGLORY_LOOPBACK_BIND", "1");
				NAT_CHECK(res1.EnsureReserved(freePort) == freePort);
				NAT_CHECK(!res1.LastBindFellBackFromManualPort());
				Detail::GameplayPortReservation res2;
				const uint16_t fbPort = res2.EnsureReserved(freePort);
				NAT_CHECK(fbPort != 0u && fbPort != freePort);
				NAT_CHECK(res2.LastBindFellBackFromManualPort());
				res2.Release();
				res1.Release();
			}

			// 4c. WiiuNetAdapter honors FORGLORY_MANUAL_PORT when free and falls back gracefully when busy.
			{
				const std::string portStr = std::to_string(freePort);
				ScopedEnvOverride mp("FORGLORY_MANUAL_PORT", portStr.c_str());

				Rollback::WiiuNetConfig cfg{};
				cfg.sessionId = 777u;
				cfg.localSlot = 0;
				cfg.numPlayers = 2;
				cfg.bindHost = "127.0.0.1";
				cfg.listenPort = 0u; // resolved from FORGLORY_MANUAL_PORT
				wiiunet::PeerEndpoint ep{};
				ep.slot = 1;
				ep.host = "127.0.0.1";
				ep.port = 49111u;
				cfg.peers.push_back(ep);

				Rollback::WiiuNetAdapter adapter1;
				std::string err1;
				NAT_CHECK(adapter1.OpenSocket(cfg, err1));
				NAT_CHECK(adapter1.RequestedListenPort() == freePort);
				NAT_CHECK(adapter1.BoundPort() == freePort);
				NAT_CHECK(!adapter1.ListenPortFellBackToEphemeral());

				// Now occupy freePort with adapter1 and open adapter2 requesting the same manual port -> fallback!
				Rollback::WiiuNetAdapter adapter2;
				std::string err2;
				NAT_CHECK(adapter2.OpenSocket(cfg, err2));
				NAT_CHECK(adapter2.RequestedListenPort() == freePort);
				NAT_CHECK(adapter2.BoundPort() != 0u);
				NAT_CHECK(adapter2.BoundPort() != freePort);
				NAT_CHECK(adapter2.ListenPortFellBackToEphemeral());

				adapter2.Shutdown(false);
				adapter1.Shutdown(false);
			}
		}

		std::printf("  [PASS] 12. Manual Port Forwarding (FORGLORY_MANUAL_PORT), Busy Fallback & Live SM4P PortCheck\n");
	}

	// 13. 100% BrawlOnline NAT/Networking Parity (all 6 gaps):
	//     - 3P/4P multi-IP CGNAT peer_connect_tokens (#109) + pre-0.3.38 legacy token compat
	//     - MatchQoS per-peer tracking + SetBulk(bool) + permanent #770 peer-data-only unmark + macOS SO_NET_SERVICE_TYPE
	//     - Persistent on-disk DNS fallback (<onlineDir>/server-address.json, #1047) for IPv4 & IPv6
	//     - Pre-match cancel kDisconnect burst (#831) aborting peer perform_handshake() immediately
	//     - LAN IP redaction in RollbackNet.cpp + birthday spray disabled when relay exists
	void TestNat100BrawlOnlineParityAllSixGaps()
	{
		using namespace ForGloryOnline::CoreBackend::NatTraversal;
		namespace Detail = ForGloryOnline::CoreBackend::Detail;

		// 12a. 3P/4P multi-IP CGNAT peer_connect_tokens (#109) + pre-0.3.38 legacy token backward compat.
		{
			BrawlOnlineCore::MatchHandover ho0{};
			ho0.matchId = "cgnat-4p-room";
			ho0.mode = BrawlOnlineCore::SearchMode::Teams;
			ho0.relayRoomId = 8842u;
			ho0.relayHost = "198.51.100.10";
			ho0.relayPort = 43210u;
			ho0.relayToken = 0x4444555566667777ull;
			ho0.connectToken = 0x123456789ABCDEF0ull;
			ho0.localSlot = 0;
			ho0.localPort = 44000u;

			auto mkP = [](int slot, bool local, const char* ip, uint16_t port, const char* tag) {
				BrawlOnlineCore::MatchedPlayer p{};
				p.slot = slot;
				p.isLocal = local;
				p.endpointIp = ip;
				p.endpointPort = port;
				p.lanPort = static_cast<uint16_t>(44000u + slot);
				p.displayName = tag;
				return p;
			};
			ho0.players = {
				mkP(0, true, "192.0.2.10", 41000u, "P0#1"),
				mkP(1, false, "198.51.100.11", 41001u, "P1#2"),
				mkP(2, false, "198.51.100.12", 41002u, "P2#3"),
				mkP(3, false, "198.51.100.13", 41003u, "P3#4"),
			};
			BrawlOnlineCore::MatchHandover ho2 = ho0;
			ho2.localSlot = 2;
			ho2.players[0].isLocal = false;
			ho2.players[2].isLocal = true;

			const wiiunet::RelayConfig rcfg0 = Detail::BuildPreMatchRelayConfig(ho0);
			const wiiunet::RelayConfig rcfg2 = Detail::BuildPreMatchRelayConfig(ho2);
			NAT_CHECK(rcfg0.peer_connect_tokens[1] != 0u);
			NAT_CHECK(rcfg0.peer_connect_tokens[2] != 0u);
			NAT_CHECK(rcfg0.peer_connect_tokens[3] != 0u);
			NAT_CHECK(rcfg0.peer_connect_tokens[2] == rcfg2.peer_connect_tokens[0]);
			NAT_CHECK(rcfg0.peer_connect_tokens[1] != rcfg0.peer_connect_tokens[2]);
			NAT_CHECK(rcfg0.peer_connect_tokens[2] != rcfg0.peer_connect_tokens[3]);
			NAT_CHECK(rcfg0.peer_connect_tokens[2] != rcfg0.connect_token);

			wiiunet::RelayConfig liveCfg = rcfg0;
			liveCfg.external_port = 0u; // ephemeral local port
			liveCfg.bind_host.clear();
			liveCfg.enable_upnp_natpmp = false;
			liveCfg.enable_qos = true;

			wiiunet::RelayClient rc;
			std::string err;
			NAT_CHECK(rc.open(liveCfg, err));
			const uint32_t initialTracked = rc.qos_tracked_dest_count();
			NAT_CHECK(initialTracked >= 4u); // primary relay + 3 remote WAN peers

			const uint64_t t0 = wiiunet::udp::steady_now_us();
			const uint32_t unseenCgnatIp = MakeIpv4Be(170, 83, 118, 99); // BrawlOnline #109 CGNAT pool
			auto sendPunchPair = [&](uint8_t slot, uint64_t tok, uint32_t srcIp, uint16_t srcPort, uint64_t ts) {
				for (auto kind : { wiiunet::RelayMsgType::kPunch, wiiunet::RelayMsgType::kPunchAck })
				{
					wiiunet::RelayPacket punch{};
					punch.type = kind;
					punch.match_id = liveCfg.match_id;
					punch.token = tok;
					punch.slot = slot;
					punch.dst_slot = 0u;
					punch.attempt = 1u;
					std::vector<uint8_t> wire;
					NAT_CHECK(wiiunet::encode_relay_packet(punch, wire));
					rc.inject_inbound_v4_for_test(wire.data(), wire.size(), srcIp, srcPort, ts);
				}
			};

			// Legacy match-wide token from an UNSEEN CGNAT IP in a 4P room MUST be rejected.
			sendPunchPair(2u, liveCfg.connect_token, unseenCgnatIp, 55123u, t0 + 10'000ull);
			NAT_CHECK(rc.peer_route(2) == wiiunet::RelayRouteKind::kUnconnected);

			// Wrong slot's token (slot 1 token claiming slot 2) from unseen CGNAT IP MUST be rejected.
			sendPunchPair(2u, liveCfg.peer_connect_tokens[1], unseenCgnatIp, 55123u, t0 + 20'000ull);
			NAT_CHECK(rc.peer_route(2) == wiiunet::RelayRouteKind::kUnconnected);

			// Slot 2's derived pairwise token from unseen CGNAT IP MUST be accepted into slot 2 ONLY!
			sendPunchPair(2u, liveCfg.peer_connect_tokens[2], unseenCgnatIp, 55123u, t0 + 30'000ull);
			rc.poll_once(t0 + 35'000ull);
			NAT_CHECK(rc.peer_route(2) == wiiunet::RelayRouteKind::kDirectP2P);
			NAT_CHECK(rc.peer_route(1) == wiiunet::RelayRouteKind::kUnconnected);
			NAT_CHECK(rc.peer_route(3) == wiiunet::RelayRouteKind::kUnconnected);
			// Learned CGNAT endpoint is automatically tracked by MatchQoS too!
			NAT_CHECK(rc.qos_tracked_dest_count() >= initialTracked + 1u);

			// Backward compatibility (minOnline=0.3.34): pre-0.3.38 peer punching from its KNOWN
			// endpoint with only the match-wide connect_token MUST still connect cleanly!
			sendPunchPair(1u, liveCfg.connect_token, MakeIpv4Be(198, 51, 100, 11), 41001u, t0 + 40'000ull);
			rc.poll_once(t0 + 45'000ull);
			NAT_CHECK(rc.peer_route(1) == wiiunet::RelayRouteKind::kDirectP2P);
			NAT_CHECK(rc.peer_route(3) == wiiunet::RelayRouteKind::kUnconnected);

			rc.close();
		}

		// 12b. MatchQoS per-peer + backup relay tracking, SetBulk(bool), permanent #770 unmark
		//      immune to relay kProbePong/kRelayRegisterAck, and macOS SO_NET_SERVICE_TYPE.
		{
			wiiunet::RelayConfig qcfg{};
			qcfg.match_id = 9101u;
			qcfg.local_slot = 0;
			qcfg.num_players = 2;
			qcfg.relay_host = "198.51.100.10";
			qcfg.relay_port = 43210u;
			qcfg.relay_token = 0xAA11BB22CC33DD44ull;
			qcfg.connect_token = 0x5566778899AABBCCull;
			qcfg.backup_relays.push_back(wiiunet::RelayRegionEndpoint{"eu-west", "198.51.100.11", 43210u, true});
			wiiunet::RelayPeerTarget peer1{};
			peer1.slot = 1;
			peer1.external_host = "203.0.113.20";
			peer1.external_port = 42000u;
			peer1.ipv6_host = "2600:1700::20";
			peer1.ipv6_port = 42000u;
			qcfg.peers.push_back(peer1);
			qcfg.enable_qos = true;
			qcfg.enable_upnp_natpmp = false;

			wiiunet::RelayClient rc;
			std::string err;
			NAT_CHECK(rc.open(qcfg, err));
			NAT_CHECK(rc.qos_is_active());
			NAT_CHECK(!rc.qos_is_bulk());
			// Primary relay + backup relay + direct IPv4 peer (plus direct IPv6 peer if IPv6 socket opened).
			NAT_CHECK(rc.qos_tracked_dest_count() >= 3u);

			// SetBulk(true) drops active voice marking temporarily; SetBulk(false) restores it.
			rc.set_qos_bulk(true);
			NAT_CHECK(rc.qos_is_bulk());
			NAT_CHECK(!rc.qos_is_active());
			rc.set_qos_bulk(false);
			NAT_CHECK(!rc.qos_is_bulk());
			NAT_CHECK(rc.qos_is_active());

			const uint64_t t0 = rc.opened_at_us();
			// Receive 1 authenticated peer kPunch -> establishes seen_inbound_rx.
			{
				wiiunet::RelayPacket punch{};
				punch.type = wiiunet::RelayMsgType::kPunch;
				punch.match_id = qcfg.match_id;
				punch.token = qcfg.connect_token;
				punch.slot = 1u;
				punch.probe_id = 1u;
				std::vector<uint8_t> wire;
				NAT_CHECK(wiiunet::encode_relay_packet(punch, wire));
				rc.inject_inbound_v4_for_test(wire.data(), wire.size(), MakeIpv4Be(203, 0, 113, 20), 42000u, t0 + 50'000ull);
			}
			NAT_CHECK(rc.qos_is_active());

			// Transmit outbound peer packet -> arms the 500ms mid-match wait timer (#770).
			const uint8_t dummyPayload[4] = { 0x53, 0x34, 0x4E, 0x54 };
			NAT_CHECK(rc.send_raw_payload_to_all_peers(dummyPayload, sizeof(dummyPayload), 1u) >= 1u);
			const uint64_t txNow = wiiunet::udp::steady_now_us();

			// Flood relay control packets (kProbePong + kRelayRegisterAck) across 600ms:
			// these MUST NOT touch qos.note_rx() or prevent the 500ms peer-silence unmark!
			const uint32_t relayIpBe = MakeIpv4Be(198, 51, 100, 10);
			for (uint64_t dtUs : { 100'000ull, 250'000ull, 400'000ull })
			{
				wiiunet::RelayPacket pong{};
				pong.type = wiiunet::RelayMsgType::kProbePong;
				pong.match_id = qcfg.match_id;
				pong.probe_id = 1u;
				std::vector<uint8_t> w1;
				NAT_CHECK(wiiunet::encode_relay_packet(pong, w1));
				rc.inject_inbound_v4_for_test(w1.data(), w1.size(), relayIpBe, 43210u, txNow + dtUs);

				wiiunet::RelayPacket rack{};
				rack.type = wiiunet::RelayMsgType::kRelayRegisterAck;
				rack.match_id = qcfg.match_id;
				rack.slot = 0u;
				std::vector<uint8_t> w2;
				NAT_CHECK(wiiunet::encode_relay_packet(rack, w2));
				rc.inject_inbound_v4_for_test(w2.data(), w2.size(), relayIpBe, 43210u, txNow + dtUs + 10'000ull);
			}
			// Past 500ms with zero peer RX -> MatchQoS MUST permanently unmark to BestEffort!
			rc.poll_once(txNow + 600'000ull);
			NAT_CHECK(!rc.qos_is_active());

			// Permanent downgrade latch: SetBulk(false) MUST NEVER re-enable Voice after unmark!
			rc.set_qos_bulk(true);
			rc.set_qos_bulk(false);
			NAT_CHECK(!rc.qos_is_active());
			rc.close();

			// Verify macOS SO_NET_SERVICE_TYPE voice/best-effort marking in udp_socket.h.
			const std::filesystem::path udpSockPath =
				std::filesystem::path(CEMU_REPO_ROOT_DIR) / "dependencies/wiiunet/include/wiiunet/udp_socket.h";
			std::ifstream ifs(udpSockPath, std::ios::binary);
			NAT_CHECK(ifs.is_open());
			std::ostringstream oss;
			oss << ifs.rdbuf();
			const std::string src = oss.str();
			NAT_CHECK(src.find("SO_NET_SERVICE_TYPE") != std::string::npos);
			NAT_CHECK(src.find("NET_SERVICE_TYPE_VO") != std::string::npos);
			NAT_CHECK(src.find("NET_SERVICE_TYPE_BE") != std::string::npos);
		}

		// 12c. Persistent on-disk DNS fallback (<onlineDir>/server-address.json, BrawlOnline #1047).
		{
			std::error_code ec;
			const auto tmpDir = std::filesystem::temp_directory_path(ec) /
				("4glory_dns_cache_test_" + std::to_string(wiiunet::udp::steady_now_us()));
			std::filesystem::create_directories(tmpDir, ec);
			const auto cachePath = tmpDir / "server-address.json";
			Detail::ResetMmDnsAndServerAddressCacheForTesting();
			Detail::SetServerAddressCachePathForTesting(cachePath);

			std::atomic<int> dnsMode{ 1 }; // 1 = IP1, 0 = fail, 2 = IP2
			auto installMockDns = [&]() {
				Detail::SetMmDnsResolverForTesting(
					[&](const std::string& host, sockaddr_storage& outAddr,
					    wiiunet::udp::SockLen& outLen, int& outFamily) -> bool {
						if (host != "mm.test-4glory.example")
							return false;
						const int m = dnsMode.load(std::memory_order_acquire);
						if (m == 0)
							return false;
						std::memset(&outAddr, 0, sizeof(outAddr));
						auto* sin4 = reinterpret_cast<sockaddr_in*>(&outAddr);
						sin4->sin_family = AF_INET;
						const char* ipText = (m == 1) ? "198.51.100.42" : "203.0.113.77";
						NAT_CHECK(::inet_pton(AF_INET, ipText, &sin4->sin_addr) == 1);
						outLen = static_cast<wiiunet::udp::SockLen>(sizeof(sockaddr_in));
						outFamily = AF_INET;
						return true;
					});
			};
			installMockDns();

			// Phase 1: Live DNS succeeds -> persists atomically to server-address.json.
			{
				Detail::MmUdpSocket sock;
				NAT_CHECK(sock.ConfigureEndpoint("mm.test-4glory.example", 43113u));
				bool opened = false;
				for (int i = 0; i < 60 && !opened; ++i)
				{
					opened = sock.EnsureOpen();
					if (!opened)
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				NAT_CHECK(opened);
				sock.Close();

				NAT_CHECK(std::filesystem::is_regular_file(cachePath, ec));
				std::ifstream ifs(cachePath, std::ios::binary);
				std::ostringstream oss;
				oss << ifs.rdbuf();
				const std::string jsonTxt = oss.str();
				NAT_CHECK(jsonTxt.find("mm.test-4glory.example") != std::string::npos);
				NAT_CHECK(jsonTxt.find("198.51.100.42") != std::string::npos);
			}

			// Phase 2: Simulated restart + total DNS outage -> falls back to persisted server-address.json!
			{
				dnsMode.store(0, std::memory_order_release);
				Detail::SetServerAddressCachePathForTesting(cachePath);
				installMockDns();

				Detail::MmUdpSocket sock;
				NAT_CHECK(sock.ConfigureEndpoint("mm.test-4glory.example", 43113u));
				bool openedViaFallback = false;
				for (int i = 0; i < 60 && !openedViaFallback; ++i)
				{
					openedViaFallback = sock.EnsureOpen();
					if (!openedViaFallback)
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				NAT_CHECK(openedViaFallback);
				sockaddr_storage cached{};
				wiiunet::udp::SockLen cachedLen = 0;
				int cachedFam = 0;
				uint64_t ageSecs = 999999ull;
				NAT_CHECK(Detail::LookupCachedServerAddress(
					"mm.test-4glory.example", AF_INET, cached, cachedLen, cachedFam, &ageSecs));
				NAT_CHECK(cachedFam == AF_INET);
				NAT_CHECK(reinterpret_cast<const sockaddr_in*>(&cached)->sin_addr.s_addr == MakeIpv4Be(198, 51, 100, 42));
				NAT_CHECK(ageSecs <= 60ull);
				sock.Close();
			}

			// Phase 3: DNS recovers with a moved server IP -> DNS wins and updates server-address.json!
			{
				dnsMode.store(2, std::memory_order_release);
				Detail::SetServerAddressCachePathForTesting(cachePath);
				installMockDns();

				Detail::MmUdpSocket sock;
				NAT_CHECK(sock.ConfigureEndpoint("mm.test-4glory.example", 43113u));
				bool openedNew = false;
				for (int i = 0; i < 60 && !openedNew; ++i)
				{
					openedNew = sock.EnsureOpen();
					if (!openedNew)
						std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				NAT_CHECK(openedNew);
				sock.Close();

				sockaddr_storage updated{};
				wiiunet::udp::SockLen updatedLen = 0;
				int updatedFam = 0;
				NAT_CHECK(Detail::LookupCachedServerAddress(
					"mm.test-4glory.example", AF_INET, updated, updatedLen, updatedFam));
				NAT_CHECK(reinterpret_cast<const sockaddr_in*>(&updated)->sin_addr.s_addr == MakeIpv4Be(203, 0, 113, 77));
			}

			// Phase 4: IPv6 persistence alongside IPv4 + raw IP literal rejection.
			{
				sockaddr_storage ss6{};
				auto* sin6 = reinterpret_cast<sockaddr_in6*>(&ss6);
				sin6->sin6_family = AF_INET6;
				NAT_CHECK(::inet_pton(AF_INET6, "2600:1700::42", &sin6->sin6_addr) == 1);
				Detail::RecordResolvedServerAddress("mm6.test-4glory.example", AF_INET6, ss6);

				// Raw IP literals MUST NOT be cached.
				sockaddr_storage rawIp{};
				auto* raw4 = reinterpret_cast<sockaddr_in*>(&rawIp);
				raw4->sin_family = AF_INET;
				raw4->sin_addr.s_addr = MakeIpv4Be(198, 51, 100, 99);
				Detail::RecordResolvedServerAddress("198.51.100.99", AF_INET, rawIp);
				sockaddr_storage dummy{};
				wiiunet::udp::SockLen dummyLen = 0;
				int dummyFam = 0;
				NAT_CHECK(!Detail::LookupCachedServerAddress("198.51.100.99", AF_INET, dummy, dummyLen, dummyFam));

				// Reload from disk and verify BOTH IPv4 (mm) and IPv6 (mm6) survived atomically!
				Detail::SetServerAddressCachePathForTesting(cachePath);
				wiiunet::Ipv6Endpoint ep6{};
				NAT_CHECK(Detail::LookupCachedServerIpv6("mm6.test-4glory.example", 43113u, ep6));
				NAT_CHECK(ep6.valid && ep6.port == 43113u);
				NAT_CHECK(wiiunet::format_ipv6_addr(ep6.addr) == "2600:1700::42");
				NAT_CHECK(Detail::LookupCachedServerAddress(
					"mm.test-4glory.example", AF_INET, dummy, dummyLen, dummyFam));
				NAT_CHECK(reinterpret_cast<const sockaddr_in*>(&dummy)->sin_addr.s_addr == MakeIpv4Be(203, 0, 113, 77));
			}

			Detail::ResetMmDnsAndServerAddressCacheForTesting();
			std::filesystem::remove_all(tmpDir, ec);
		}

		// 12d. Pre-match cancel kDisconnect burst (#831) aborts opponent perform_handshake() immediately!
		{
			wiiunet::RollbackTransport txA;
			wiiunet::RollbackTransport txB;
			wiiunet::NetImpairmentConfig noImp{};
			std::string err;
			NAT_CHECK(txA.open("127.0.0.1", 0u, {}, noImp, err));
			NAT_CHECK(txB.open("127.0.0.1", 0u, {}, noImp, err));
			wiiunet::PeerEndpoint epB{};
			epB.slot = 1; epB.host = "127.0.0.1"; epB.port = txB.bound_port();
			wiiunet::PeerEndpoint epA{};
			epA.slot = 0; epA.host = "127.0.0.1"; epA.port = txA.bound_port();
			NAT_CHECK(txA.set_peer(epB, err));
			NAT_CHECK(txB.set_peer(epA, err));

			wiiunet::HandshakeConfig hcfg{};
			hcfg.session_id = 0x55AA1234u;
			hcfg.local_slot = 1;
			hcfg.num_players = 2;
			hcfg.local_delay = 2;
			hcfg.max_rollback = 8;
			hcfg.timeout_ms = 10'000u; // Would stall 10s if kDisconnect were ignored!

			wiiunet::HandshakeResult resB{};
			const auto startTp = std::chrono::steady_clock::now();
			std::thread thrB([&]() {
				resB = txB.perform_handshake(hcfg);
			});

			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			std::array<uint8_t, wiiunet::kMaxDatagramBytes> discBuf{};
			wiiunet::WirePacket disc{};
			disc.type = wiiunet::PacketType::kDisconnect;
			disc.session_id = hcfg.session_id;
			disc.sender_slot = 0u;
			disc.seq = 1u;
			disc.ack_frame = -1;
			size_t discLen = 0u;
			NAT_CHECK(wiiunet::encode_wire_packet(disc, discBuf, discLen));
			for (int k = 0; k < 3; ++k)
			{
				(void)txA.send_to_slot(1, discBuf.data(), discLen, wiiunet::udp::steady_now_us(), true);
			}
			thrB.join();
			const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - startTp).count();

			NAT_CHECK(!resB.ok);
			NAT_CHECK(resB.peer_disconnected);
			NAT_CHECK(!resB.timed_out);
			NAT_CHECK(resB.mismatch_slot == 0);
			NAT_CHECK(elapsedMs < 2000);
			txA.close();
			txB.close();
		}

		// 12e. LAN IP log redaction in RollbackNet.cpp + birthday spray disabled when relay exists.
		{
			const std::filesystem::path rbPath =
				std::filesystem::path(CEMU_REPO_ROOT_DIR) / "src/Cafe/Rollback/RollbackNet.cpp";
			std::ifstream ifs(rbPath, std::ios::binary);
			NAT_CHECK(ifs.is_open());
			std::ostringstream oss;
			oss << ifs.rdbuf();
			const std::string src = oss.str();
			const size_t pos = src.find("mm mods-endpoint probe on");
			NAT_CHECK(pos != std::string::npos);
			const size_t endPos = src.find("EnsureSocketBound();", pos);
			NAT_CHECK(endPos != std::string::npos && endPos > pos);
			const std::string logChunk = src.substr(pos, endPos - pos);
			NAT_CHECK(logChunk.find("[redacted]") != std::string::npos);
			NAT_CHECK(logChunk.find("m_localLanHost") == std::string::npos);

			// With relay present (allow_birthday_spray=false), birthday spray is skipped while
			// PunchLowPorts (1024..1031) and symmetric-NAT stride probing remain active!
			const uint32_t wanPeer = MakeIpv4Be(198, 51, 100, 55);
			const auto planRelay = wiiunet::build_nat_punch_plan(
				wanPeer, 45000u, 12u, /*low_ports_due=*/true, /*enable_ttl2=*/true,
				/*enable_low_ports=*/true, /*enable_stride_prediction=*/true,
				/*relay_only=*/false, /*observed_stride=*/2, /*allow_birthday_spray=*/false);
			NAT_CHECK(planRelay.birthday_ports.empty());
			NAT_CHECK(planRelay.send_low_ports);
			NAT_CHECK(planRelay.low_ports.size() == 8u);
			NAT_CHECK(planRelay.low_ports.front() == 1024u && planRelay.low_ports.back() == 1031u);
			NAT_CHECK(!planRelay.predicted_ports.empty());
		}

		std::printf("  [PASS] 13. 100%% BrawlOnline NAT Parity (4P CGNAT, MatchQoS SetBulk/Unmark, server-address.json, Cancel #831, LAN Redact)\n");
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
	TestV0318RoomIpcAndRematchNatIpv6Parity();
	TestBrawlOnlineP0P1NatFixes();
	TestWaveENatPortBlockRelayStormFrame0AndChosenAdapter();
	TestManualPortForwardingAndPortCheck();
	TestNat100BrawlOnlineParityAllSixGaps();
	if (g_failures != 0)
	{
		std::fprintf(stderr, "CemuNatTraversalWiringTest FAILED (%d failures)\n", g_failures);
		return 1;
	}
	std::printf("CemuNatTraversalWiringTest: ALL PASSED\n");
	return 0;
}
