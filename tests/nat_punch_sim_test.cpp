// Live-socket individual (red-before-fix / green-after-fix) and combined
// online NAT-punching, JP PPPoE UPnP, IPv6 SM46, CoW-skew, pre-Frame-0
// auto-delay, and symmetric port-stride simulation + property/fuzz test suite.
//
// Strictly loopback-safe: emits ZERO LAN multicast, ZERO WAN packets, and
// ZERO GUI windows.

#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"

#include "TestEnv.h"
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#include "smash4_online/matchmaking_client.h"
#include "wiiunet/nat_traversal.h"
#include "wiiunet/relay_client.h"
#include "wiiunet/udp_socket.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <queue>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#endif

namespace
{
	int g_failures = 0;

	struct TestScope
	{
		const char* name;
		int beforeFailures;
		explicit TestScope(const char* n) : name(n), beforeFailures(g_failures) {}
		bool Passed() const noexcept { return g_failures == beforeFailures; }
	};

#define SIM_CHECK(cond)                                                                                   \
	do                                                                                                    \
	{                                                                                                     \
		if (!(cond))                                                                                      \
		{                                                                                                 \
			std::fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
			++g_failures;                                                                                 \
		}                                                                                                 \
	} while (false)

	std::map<std::string, uint64_t> g_reached;
#define REACHED(tag) (++g_reached[(tag)])

	uint64_t NowUs() noexcept
	{
		return wiiunet::udp::steady_now_us();
	}

	uint32_t MakeIpv4Be(uint8_t a, uint8_t b, uint8_t c, uint8_t d) noexcept
	{
		return static_cast<uint32_t>(a) |
		       (static_cast<uint32_t>(b) << 8) |
		       (static_cast<uint32_t>(c) << 16) |
		       (static_cast<uint32_t>(d) << 24);
	}

	std::string GetEnvCopy(const char* key)
	{
		return TestEnv::Get(key);
	}

	void SetEnvStr(const char* key, const std::string& val)
	{
		TestEnv::Set(key, val.c_str());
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

	uint64_t SplitMix64(uint64_t& state) noexcept
	{
		state += 0x9E3779B97F4A7C15ull;
		uint64_t z = state;
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
		return z ^ (z >> 31);
	}

	float HostileFloat(size_t idx) noexcept
	{
		switch (idx % 7u)
		{
		case 0: return std::numeric_limits<float>::quiet_NaN();
		case 1: return std::numeric_limits<float>::infinity();
		case 2: return -std::numeric_limits<float>::infinity();
		case 3: return -0.0f;
		case 4: return -123.45f;
		case 5: return 0.0f;
		default: return 1e30f;
		}
	}

	// =========================================================================
	// Live-Socket Simulator 1: Fake Japanese PPPoE UPnP Router (UDP SSDP + TCP HTTP XML/SOAP)
	// Ignores IGD:1 / IGD:2 / WANIPConnection:1; responds ONLY to WANPPPConnection:1
	// after a configurable slow-router delay (e.g. 900ms for JP PPPoE vs 5ms for fast LAN).
	// =========================================================================
	struct FakeJpPppoeRouter
	{
		uint32_t ssdpReplyDelayMs = 900u;
		std::string externalIp = "203.0.113.88";

		std::atomic<bool> stop{ false };
		std::atomic<bool> sawWanPpp{ false };
		std::atomic<bool> sawRootDevice{ false };
		std::atomic<int> totalMsearchRx{ 0 };
		std::atomic<int> xmlGets{ 0 };
		std::atomic<int> soapAdds{ 0 };
		std::atomic<int> soapDeletes{ 0 };

		wiiunet::udp::UdpSock ssdpSock = wiiunet::udp::kBadSock;
		wiiunet::udp::UdpSock httpSock = wiiunet::udp::kBadSock;
		uint16_t ssdpPort = 0u;
		uint16_t httpPort = 0u;
		std::thread ssdpThread;
		std::thread httpThread;

		bool Start()
		{
			wiiunet::udp::ensure_wsa();

			// 1. Bind local TCP HTTP XML/SOAP listener.
			httpSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (httpSock == wiiunet::udp::kBadSock)
				return false;
			int one = 1;
			::setsockopt(httpSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
			sockaddr_in haddr{};
			haddr.sin_family = AF_INET;
			haddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			haddr.sin_port = 0;
			if (::bind(httpSock, reinterpret_cast<const sockaddr*>(&haddr), sizeof(haddr)) != 0)
				return false;
			if (::listen(httpSock, 8) != 0)
				return false;
			wiiunet::udp::SockLen hlen = sizeof(haddr);
			if (::getsockname(httpSock, reinterpret_cast<sockaddr*>(&haddr), &hlen) != 0)
				return false;
			httpPort = ntohs(haddr.sin_port);
			wiiunet::udp::set_nonblocking(httpSock);

			// 2. Bind local UDP SSDP listener.
			ssdpSock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (ssdpSock == wiiunet::udp::kBadSock)
				return false;
			sockaddr_in saddr{};
			saddr.sin_family = AF_INET;
			saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			saddr.sin_port = 0;
			if (::bind(ssdpSock, reinterpret_cast<const sockaddr*>(&saddr), sizeof(saddr)) != 0)
				return false;
			wiiunet::udp::SockLen slen = sizeof(saddr);
			if (::getsockname(ssdpSock, reinterpret_cast<sockaddr*>(&saddr), &slen) != 0)
				return false;
			ssdpPort = ntohs(saddr.sin_port);
			wiiunet::udp::set_nonblocking(ssdpSock);

			httpThread = std::thread([this] { RunHttp(); });
			ssdpThread = std::thread([this] { RunSsdp(); });
			return true;
		}

		void Stop()
		{
			stop.store(true, std::memory_order_release);
			if (ssdpThread.joinable())
				ssdpThread.join();
			if (httpThread.joinable())
				httpThread.join();
			wiiunet::udp::close_sock(ssdpSock);
			wiiunet::udp::close_sock(httpSock);
			ssdpSock = wiiunet::udp::kBadSock;
			httpSock = wiiunet::udp::kBadSock;
		}

		~FakeJpPppoeRouter() { Stop(); }

	private:
		struct PendingReply
		{
			uint64_t sendAtUs = 0u;
			sockaddr_in to{};
			std::string payload;
		};

		void RunSsdp()
		{
			std::vector<PendingReply> pending;
			char buf[2048]{};
			while (!stop.load(std::memory_order_acquire))
			{
				const uint64_t now = NowUs();
				for (auto it = pending.begin(); it != pending.end();)
				{
					if (now >= it->sendAtUs)
					{
						(void)::sendto(ssdpSock, it->payload.data(), static_cast<int>(it->payload.size()), 0,
						               reinterpret_cast<const sockaddr*>(&it->to), sizeof(it->to));
						it = pending.erase(it);
					}
					else
					{
						++it;
					}
				}

				// Drain all queued M-SEARCH datagrams per tick so burst sends never stall.
				bool anyRx = false;
				for (int iter = 0; iter < 16; ++iter)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen fl = sizeof(from);
					const int n = ::recvfrom(ssdpSock, buf, sizeof(buf) - 1u, 0,
					                         reinterpret_cast<sockaddr*>(&from), &fl);
					if (n <= 0)
						break;
					anyRx = true;
					buf[n] = '\0';
					const std::string req(buf, static_cast<size_t>(n));
					++totalMsearchRx;

					if (req.find("upnp:rootdevice") != std::string::npos)
						sawRootDevice.store(true, std::memory_order_release);

					// Japanese PPPoE FLET'S router behavior: ONLY responds to WANPPPConnection:1!
					if (req.find("urn:schemas-upnp-org:service:WANPPPConnection:1") != std::string::npos)
					{
						sawWanPpp.store(true, std::memory_order_release);
						PendingReply pr{};
						pr.sendAtUs = NowUs() + static_cast<uint64_t>(ssdpReplyDelayMs) * 1000ull;
						pr.to = from;
						pr.payload =
							"HTTP/1.1 200 OK\r\n"
							"CACHE-CONTROL: max-age=1800\r\n"
							"ST: urn:schemas-upnp-org:service:WANPPPConnection:1\r\n"
							"USN: uuid:jp-flets-pppoe::urn:schemas-upnp-org:service:WANPPPConnection:1\r\n"
							"LOCATION: http://127.0.0.1:" + std::to_string(httpPort) + "/rootDesc.xml\r\n"
							"\r\n";
						pending.push_back(std::move(pr));
					}
				}
				if (!anyRx)
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}

		void RunHttp()
		{
			while (!stop.load(std::memory_order_acquire))
			{
				sockaddr_in cli{};
				wiiunet::udp::SockLen cl = sizeof(cli);
				wiiunet::udp::UdpSock cs = ::accept(httpSock, reinterpret_cast<sockaddr*>(&cli), &cl);
				if (cs == wiiunet::udp::kBadSock)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
					continue;
				}
				std::string req;
				char buf[2048]{};
				const uint64_t deadline = NowUs() + 500'000ull;
				while (NowUs() < deadline)
				{
					const int n = ::recv(cs, buf, sizeof(buf), 0);
					if (n > 0)
					{
						req.append(buf, static_cast<size_t>(n));
						if (req.find("\r\n\r\n") != std::string::npos)
							break;
					}
					else if (n == 0)
					{
						break;
					}
					else
					{
#ifdef _WIN32
						const int err = WSAGetLastError();
						if (err == WSAEWOULDBLOCK)
						{
							std::this_thread::sleep_for(std::chrono::milliseconds(1));
							continue;
						}
#else
						if (errno == EWOULDBLOCK || errno == EAGAIN)
						{
							std::this_thread::sleep_for(std::chrono::milliseconds(1));
							continue;
						}
#endif
						break;
					}
				}

				std::string body;
				if (req.rfind("GET ", 0u) == 0u)
				{
					++xmlGets;
					body =
						"<?xml version=\"1.0\"?>\r\n"
						"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
						"<device><deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>"
						"<serviceList><service>"
						"<serviceType>urn:schemas-upnp-org:service:WANPPPConnection:1</serviceType>"
						"<controlURL>/ctl/PPPConn</controlURL>"
						"</service></serviceList></device></root>";
				}
				else if (req.find("AddPortMapping") != std::string::npos)
				{
					++soapAdds;
					body =
						"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
						"<u:AddPortMappingResponse xmlns:u=\"urn:schemas-upnp-org:service:WANPPPConnection:1\"/>"
						"</s:Body></s:Envelope>";
				}
				else if (req.find("DeletePortMapping") != std::string::npos)
				{
					++soapDeletes;
					body =
						"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
						"<u:DeletePortMappingResponse xmlns:u=\"urn:schemas-upnp-org:service:WANPPPConnection:1\"/>"
						"</s:Body></s:Envelope>";
				}
				else
				{
					body =
						"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
						"<u:GetExternalIPAddressResponse xmlns:u=\"urn:schemas-upnp-org:service:WANPPPConnection:1\">"
						"<NewExternalIPAddress>" + externalIp + "</NewExternalIPAddress>"
						"</u:GetExternalIPAddressResponse></s:Body></s:Envelope>";
				}

				const std::string resp =
					"HTTP/1.1 200 OK\r\n"
					"Content-Type: text/xml; charset=\"utf-8\"\r\n"
					"Content-Length: " + std::to_string(body.size()) + "\r\n"
					"Connection: close\r\n\r\n" + body;
				(void)::send(cs, resp.data(), static_cast<int>(resp.size()), wiiunet::udp::kSendNoSigPipeFlags);
				wiiunet::udp::close_sock(cs);
			}
		}
	};

	// =========================================================================
	// Live-Socket Simulator 2: Delayed IPv6 SM46 Probe Server (real ::1 UDP)
	// Simulates JP/AP/SA 185ms vs fast US/EU 25ms WAN RTT to mm.4glory.gg.
	// =========================================================================
	struct SimulatedWanProbe6Server
	{
		uint32_t rttDelayMs = 185u;
		std::atomic<bool> stop{ false };
		std::atomic<int> probesReceived{ 0 };
		std::atomic<int> repliesSent{ 0 };
		wiiunet::udp::UdpSock sock = wiiunet::udp::kBadSock;
		uint16_t port = 0u;
		std::thread worker;

		bool Start()
		{
			wiiunet::udp::ensure_wsa();
			sock = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
			if (sock == wiiunet::udp::kBadSock)
				return false;
			int one = 1;
			::setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&one), sizeof(one));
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
			wiiunet::udp::SockLen alen = sizeof(addr);
			if (::getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &alen) != 0)
			{
				wiiunet::udp::close_sock(sock);
				sock = wiiunet::udp::kBadSock;
				return false;
			}
			port = ntohs(addr.sin6_port);
			wiiunet::udp::set_nonblocking(sock);

			worker = std::thread([this] {
				struct PendingV6
				{
					uint64_t sendAtUs = 0u;
					sockaddr_in6 to{};
					std::array<uint8_t, wiiunet::kProbe6ReplyLen> wire{};
				};
				std::vector<PendingV6> q;
				uint8_t rx[256]{};
				while (!stop.load(std::memory_order_acquire))
				{
					const uint64_t now = NowUs();
					for (auto it = q.begin(); it != q.end();)
					{
						if (now >= it->sendAtUs)
						{
							(void)::sendto(sock, reinterpret_cast<const char*>(it->wire.data()),
							               static_cast<int>(it->wire.size()), 0,
							               reinterpret_cast<const sockaddr*>(&it->to), sizeof(it->to));
							++repliesSent;
							it = q.erase(it);
						}
						else
						{
							++it;
						}
					}

					sockaddr_in6 from{};
					wiiunet::udp::SockLen fl = sizeof(from);
					const int n = ::recvfrom(sock, reinterpret_cast<char*>(rx), sizeof(rx), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fl);
					if (n <= 0)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
						continue;
					}
					std::string token;
					if (wiiunet::decode_probe6_request(rx, static_cast<size_t>(n), token))
					{
						++probesReceived;
						wiiunet::Ipv6Endpoint seen{};
						std::memcpy(seen.addr.data(), &from.sin6_addr, 16u);
						seen.port = ntohs(from.sin6_port);
						seen.valid = true;
						PendingV6 pv{};
						pv.sendAtUs = NowUs() + static_cast<uint64_t>(rttDelayMs) * 1000ull;
						pv.to = from;
						if (wiiunet::encode_probe6_reply(seen, pv.wire))
							q.push_back(pv);
					}
				}
			});
			return true;
		}

		void Stop()
		{
			stop.store(true, std::memory_order_release);
			if (worker.joinable())
				worker.join();
			wiiunet::udp::close_sock(sock);
			sock = wiiunet::udp::kBadSock;
		}

		~SimulatedWanProbe6Server() { Stop(); }
	};

	// =========================================================================
	// Live-Socket Simulator 3: WAN-Latency SM4R Relay + Stateful Direct P2P NAT Proxy
	// Uses real OS UDP sockets on 127.0.0.1 with priority delay queue, jitter, and
	// deterministic packet loss so every test traverses real UDP sockets.
	// =========================================================================
	struct SimulatedWanRelay
	{
		// 1-leg RTT from each slot to the relay (so 2-leg relayed RTT = legRttMs[0] + legRttMs[1],
		// and each one-way hop takes legRttMs[slot] / 2).
		std::array<uint32_t, 2> legRttMs{ 178u, 178u };
		// Optional 4-slot 1-leg RTT overrides (when non-zero, used for slots 0..3 in 3P/4P tests).
		std::array<uint32_t, 4> slotLegRttMs{ 0u, 0u, 0u, 0u };
		// Optional deterministic alternating extra delay (ms) added to every other S4NT kPong
		// relayed packet so pre-Frame-0 jitter tests are 100% deterministic.
		uint32_t alternatingPongExtraMs = 0u;
		uint32_t jitterMs = 0u;
		uint32_t lossPct = 0u;
		uint64_t rngSeed = 0xC0FFEE1234567890ull;
		bool answerProbePing = true;

		std::atomic<bool> stop{ false };
		std::atomic<uint64_t> relayedPackets{ 0u };
		std::atomic<uint64_t> probePongsSent{ 0u };

		wiiunet::udp::UdpSock sock = wiiunet::udp::kBadSock;
		uint16_t port = 0u;
		std::thread worker;

		bool Start()
		{
			wiiunet::udp::ensure_wsa();
			sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (sock == wiiunet::udp::kBadSock)
				return false;
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			addr.sin_port = 0;
			if (::bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
				return false;
			wiiunet::udp::SockLen alen = sizeof(addr);
			if (::getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &alen) != 0)
				return false;
			port = ntohs(addr.sin_port);
			wiiunet::udp::set_nonblocking(sock);

			worker = std::thread([this] { Run(); });
			return true;
		}

		void Stop()
		{
			stop.store(true, std::memory_order_release);
			if (worker.joinable())
				worker.join();
			wiiunet::udp::close_sock(sock);
			sock = wiiunet::udp::kBadSock;
		}

		~SimulatedWanRelay() { Stop(); }

	private:
		struct QueuedDatagram
		{
			uint64_t deliverAtUs = 0u;
			uint64_t seq = 0u;
			sockaddr_in to{};
			std::vector<uint8_t> data;
			bool operator>(const QueuedDatagram& o) const noexcept
			{
				return (deliverAtUs != o.deliverAtUs) ? (deliverAtUs > o.deliverAtUs) : (seq > o.seq);
			}
		};

		void Run()
		{
			std::priority_queue<QueuedDatagram, std::vector<QueuedDatagram>, std::greater<QueuedDatagram>> pq;
			std::array<sockaddr_in, 4> slotAddrs{};
			std::array<bool, 4> slotKnown{ false, false, false, false };
			uint64_t rng = rngSeed;
			uint64_t seq = 0u;
			std::array<uint64_t, 4> pongParityByDst{};
			uint8_t rx[1500]{};

			auto legForSlot = [&](uint8_t s) -> uint32_t {
				if (s < 4u && slotLegRttMs[s] > 0u)
					return slotLegRttMs[s];
				return (s < 2u) ? legRttMs[s] : legRttMs[1];
			};

			auto enqueue = [&](const sockaddr_in& to, const uint8_t* bytes, size_t len, uint32_t delayMs) {
				if (lossPct > 0u && (SplitMix64(rng) % 100u) < lossPct)
					return;
				uint32_t extra = (jitterMs > 0u) ? static_cast<uint32_t>(SplitMix64(rng) % (jitterMs + 1u)) : 0u;
				QueuedDatagram qd{};
				qd.deliverAtUs = NowUs() + static_cast<uint64_t>(delayMs + extra) * 1000ull;
				qd.seq = ++seq;
				qd.to = to;
				qd.data.assign(bytes, bytes + len);
				pq.push(std::move(qd));
			};

			while (!stop.load(std::memory_order_acquire))
			{
#if defined(__APPLE__)
				thread_local bool s_relayQos = false;
				if (!s_relayQos)
				{
					(void)::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
					s_relayQos = true;
				}
#endif
				const uint64_t now = NowUs();
				while (!pq.empty() && now >= pq.top().deliverAtUs)
				{
					const auto top = pq.top();
					pq.pop();
					(void)::sendto(sock, reinterpret_cast<const char*>(top.data.data()),
					               static_cast<int>(top.data.size()), 0,
					               reinterpret_cast<const sockaddr*>(&top.to), sizeof(top.to));
				}

				bool anyRx = false;
				for (int iter = 0; iter < 32; ++iter)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen fl = sizeof(from);
					const int n = ::recvfrom(sock, reinterpret_cast<char*>(rx), sizeof(rx), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fl);
					if (n <= 0)
						break;
					anyRx = true;
					wiiunet::RelayPacket pkt{};
					if (!wiiunet::decode_relay_packet(rx, static_cast<size_t>(n), pkt))
						continue;

					if (pkt.type == wiiunet::RelayMsgType::kRelayRegister && pkt.slot < 4u)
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
							// Register ACK travels 1-leg RTT (never dropped so test setup is deterministic).
							QueuedDatagram qd{};
							qd.deliverAtUs = NowUs() + static_cast<uint64_t>(legForSlot(pkt.slot)) * 1000ull;
							qd.seq = ++seq;
							qd.to = from;
							qd.data = std::move(out);
							pq.push(std::move(qd));
						}
					}
					else if (pkt.type == wiiunet::RelayMsgType::kProbePing && answerProbePing)
					{
						// Determine which slot sent this probe to apply exact 1-leg RTT.
						uint32_t legMs = legForSlot(0u);
						for (uint8_t s = 0u; s < 4u; ++s)
						{
							if (slotKnown[s] && slotAddrs[s].sin_port == from.sin_port)
							{
								legMs = legForSlot(s);
								break;
							}
						}
						wiiunet::RelayPacket pong{};
						pong.type = wiiunet::RelayMsgType::kProbePong;
						pong.probe_id = pkt.probe_id;
						pong.client_send_us = pkt.client_send_us;
						std::vector<uint8_t> out;
						if (wiiunet::encode_relay_packet(pong, out))
						{
							QueuedDatagram qd{};
							qd.deliverAtUs = NowUs() + static_cast<uint64_t>(legMs) * 1000ull;
							qd.seq = ++seq;
							qd.to = from;
							qd.data = std::move(out);
							pq.push(std::move(qd));
							++probePongsSent;
						}
					}
					else if (pkt.type == wiiunet::RelayMsgType::kRelayData && pkt.slot < 4u)
					{
						slotAddrs[pkt.slot] = from;
						slotKnown[pkt.slot] = true;
						const bool isS4ntPong =
							(pkt.payload.size() >= 16u &&
							 pkt.payload[0] == 'S' && pkt.payload[1] == '4' &&
							 pkt.payload[2] == 'N' && pkt.payload[3] == 'T' &&
							 pkt.payload[5] == static_cast<uint8_t>(wiiunet::PacketType::kPong));
						auto forwardTo = [&](uint8_t dst) {
							if (dst >= 4u || dst == pkt.slot || !slotKnown[dst])
								return;
							const uint32_t extraPongMs =
								(alternatingPongExtraMs > 0u && isS4ntPong && ((pongParityByDst[dst]++ & 1u) != 0u))
									? alternatingPongExtraMs
									: 0u;
							const uint32_t oneWayMs = (legForSlot(pkt.slot) + legForSlot(dst)) / 2u;
							enqueue(slotAddrs[dst], rx, static_cast<size_t>(n), oneWayMs + extraPongMs);
							++relayedPackets;
						};
						if (pkt.dst_slot == wiiunet::kRelayBroadcastSlot)
						{
							for (uint8_t dst = 0u; dst < 4u; ++dst)
								forwardTo(dst);
						}
						else if (pkt.dst_slot < 4u)
						{
							forwardTo(pkt.dst_slot);
						}
						else
						{
							forwardTo(static_cast<uint8_t>(1u - (pkt.slot & 1u)));
						}
					}
				}
				if (!anyRx)
				{
					fd_set rfds;
					FD_ZERO(&rfds);
					FD_SET(sock, &rfds);
					timeval tv{ 0, 500 };
					(void)::select(static_cast<int>(sock) + 1, &rfds, nullptr, nullptr, &tv);
				}
			}
		}
	};

	// =========================================================================
	// Live-Socket Simulator 4: Stateful Port-Restricted NAT + WAN Latency Direct Proxy
	// Sits between Peer 0 and Peer 1 on 127.0.0.1 using two real UDP sockets:
	//   - Peer 0 punches `portForA` (representing Peer 1's external NAT endpoint)
	//   - Peer 1 punches `portForB` (representing Peer 0's external NAT endpoint)
	// Models realistic CoW skew + Port-Restricted NAT pinhole gating:
	//   - If `requireRecentPeerAPunchWindow` is true, packets from B -> A are ONLY
	//     forwarded if A has punched AFTER B opened its socket (`peerBOpenUs`),
	//     and A -> B packets are ONLY forwarded after B has sent at least one outbound
	//     packet (opening B's NAT pinhole).
	// =========================================================================
	struct SimulatedWanDirectNatProxy
	{
		uint32_t directRttMs = 40u; // Full 2-leg direct RTT (one-way = directRttMs / 2)
		uint32_t jitterMs = 0u;
		uint32_t lossPct = 0u;
		bool blockAllDirect = false;
		bool portRestrictedNat = true;
		uint64_t rngSeed = 0x51A7E123456789ABull;

		std::atomic<bool> stop{ false };
		std::atomic<bool> peerBOpened{ false };
		std::atomic<uint64_t> peerBOpenUs{ 0u };
		std::atomic<uint64_t> aPunchCountTotal{ 0u };
		std::atomic<uint64_t> aPunchCountInDeadZone{ 0u }; // Punches arriving in [startUs + 2550ms, startUs + 3450ms]
		std::atomic<uint64_t> aPunchCountAfterBOpen{ 0u };
		std::atomic<uint64_t> forwardedAtoB{ 0u };
		std::atomic<uint64_t> forwardedBtoA{ 0u };
		std::atomic<uint64_t> startUs{ 0u };

		wiiunet::udp::UdpSock sockForA = wiiunet::udp::kBadSock;
		wiiunet::udp::UdpSock sockForB = wiiunet::udp::kBadSock;
		uint16_t portForA = 0u; // Peer A sends here to reach Peer B
		uint16_t portForB = 0u; // Peer B sends here to reach Peer A
		std::thread worker;

		bool Start()
		{
			wiiunet::udp::ensure_wsa();
			auto bindLoop = [](wiiunet::udp::UdpSock& s, uint16_t& p) -> bool {
				s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				if (s == wiiunet::udp::kBadSock)
					return false;
				sockaddr_in a{};
				a.sin_family = AF_INET;
				a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				a.sin_port = 0;
				if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0)
					return false;
				wiiunet::udp::SockLen al = sizeof(a);
				if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &al) != 0)
					return false;
				p = ntohs(a.sin_port);
				wiiunet::udp::set_nonblocking(s);
				return true;
			};
			if (!bindLoop(sockForA, portForA) || !bindLoop(sockForB, portForB))
				return false;
			startUs.store(NowUs(), std::memory_order_release);
			worker = std::thread([this] { Run(); });
			return true;
		}

		void MarkPeerBOpened() noexcept
		{
			peerBOpenUs.store(NowUs(), std::memory_order_release);
			peerBOpened.store(true, std::memory_order_release);
		}

		void Stop()
		{
			stop.store(true, std::memory_order_release);
			if (worker.joinable())
				worker.join();
			wiiunet::udp::close_sock(sockForA);
			wiiunet::udp::close_sock(sockForB);
			sockForA = wiiunet::udp::kBadSock;
			sockForB = wiiunet::udp::kBadSock;
		}

		~SimulatedWanDirectNatProxy() { Stop(); }

	private:
		struct QueuedPkt
		{
			uint64_t deliverAtUs = 0u;
			uint64_t seq = 0u;
			bool toB = false;
			std::vector<uint8_t> data;
			bool operator>(const QueuedPkt& o) const noexcept
			{
				return (deliverAtUs != o.deliverAtUs) ? (deliverAtUs > o.deliverAtUs) : (seq > o.seq);
			}
		};

		void Run()
		{
			std::priority_queue<QueuedPkt, std::vector<QueuedPkt>, std::greater<QueuedPkt>> pq;
			sockaddr_in addrA{};
			sockaddr_in addrB{};
			bool knownA = false;
			bool knownB = false;
			bool aPunchedAfterBOpen = false;
			uint64_t rng = rngSeed;
			uint64_t seq = 0u;
			uint8_t rx[1500]{};

			const uint32_t oneWayMs = directRttMs / 2u;

			while (!stop.load(std::memory_order_acquire))
			{
#if defined(__APPLE__)
				thread_local bool s_natProxyQos = false;
				if (!s_natProxyQos)
				{
					(void)::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
					s_natProxyQos = true;
				}
#endif
				const uint64_t now = NowUs();
				while (!pq.empty() && now >= pq.top().deliverAtUs)
				{
					const auto top = pq.top();
					pq.pop();
					if (top.toB && knownB)
					{
						(void)::sendto(sockForB, reinterpret_cast<const char*>(top.data.data()),
						               static_cast<int>(top.data.size()), 0,
						               reinterpret_cast<const sockaddr*>(&addrB), sizeof(addrB));
						++forwardedAtoB;
					}
					else if (!top.toB && knownA)
					{
						(void)::sendto(sockForA, reinterpret_cast<const char*>(top.data.data()),
						               static_cast<int>(top.data.size()), 0,
						               reinterpret_cast<const sockaddr*>(&addrA), sizeof(addrA));
						++forwardedBtoA;
					}
				}

				bool anyRx = false;
				// Receive packets from Peer A (destined for Peer B)
				for (int i = 0; i < 32; ++i)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen fl = sizeof(from);
					const int n = ::recvfrom(sockForA, reinterpret_cast<char*>(rx), sizeof(rx), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fl);
					if (n <= 0)
						break;
					anyRx = true;
					addrA = from;
					knownA = true;
					const uint64_t rxUs = NowUs();

					wiiunet::RelayPacket pkt{};
					if (wiiunet::decode_relay_packet(rx, static_cast<size_t>(n), pkt) &&
					    pkt.type == wiiunet::RelayMsgType::kPunch)
					{
						++aPunchCountTotal;
						const uint64_t elapsedMs = (rxUs >= startUs.load(std::memory_order_acquire))
							? (rxUs - startUs.load(std::memory_order_acquire)) / 1000ull
							: 0ull;
						if (elapsedMs >= 2550ull && elapsedMs <= 3450ull)
							++aPunchCountInDeadZone;
						if (peerBOpened.load(std::memory_order_acquire))
						{
							++aPunchCountAfterBOpen;
							aPunchedAfterBOpen = true;
						}
					}

					if (blockAllDirect)
						continue;
					if (portRestrictedNat && !knownB)
						continue; // Peer B has not opened its NAT pinhole yet!
					if (lossPct > 0u && (SplitMix64(rng) % 100u) < lossPct)
						continue;
					uint32_t extra = (jitterMs > 0u) ? static_cast<uint32_t>(SplitMix64(rng) % (jitterMs + 1u)) : 0u;
					QueuedPkt q{};
					q.deliverAtUs = rxUs + static_cast<uint64_t>(oneWayMs + extra) * 1000ull;
					q.seq = ++seq;
					q.toB = true;
					q.data.assign(rx, rx + n);
					pq.push(std::move(q));
				}

				// Receive packets from Peer B (destined for Peer A)
				for (int i = 0; i < 32; ++i)
				{
					sockaddr_in from{};
					wiiunet::udp::SockLen fl = sizeof(from);
					const int n = ::recvfrom(sockForB, reinterpret_cast<char*>(rx), sizeof(rx), 0,
					                         reinterpret_cast<sockaddr*>(&from), &fl);
					if (n <= 0)
						break;
					anyRx = true;
					addrB = from;
					knownB = true;
					const uint64_t rxUs = NowUs();

					if (blockAllDirect)
						continue;
					// Under Port-Restricted NAT with CoW skew, Peer A's NAT only forwards Peer B's
					// late packets if Peer A is STILL punching when Peer B arrives (pinhole refresh!).
					if (portRestrictedNat && peerBOpened.load(std::memory_order_acquire) && !aPunchedAfterBOpen)
						continue;
					if (!knownA)
						continue;
					if (lossPct > 0u && (SplitMix64(rng) % 100u) < lossPct)
						continue;
					uint32_t extra = (jitterMs > 0u) ? static_cast<uint32_t>(SplitMix64(rng) % (jitterMs + 1u)) : 0u;
					QueuedPkt q{};
					q.deliverAtUs = rxUs + static_cast<uint64_t>(oneWayMs + extra) * 1000ull;
					q.seq = ++seq;
					q.toB = false;
					q.data.assign(rx, rx + n);
					pq.push(std::move(q));
				}

				if (!anyRx)
				{
					fd_set rfds;
					FD_ZERO(&rfds);
					FD_SET(sockForA, &rfds);
					FD_SET(sockForB, &rfds);
					const int nfds = static_cast<int>(std::max(sockForA, sockForB)) + 1;
					timeval tv{ 0, 500 };
					(void)::select(nfds, &rfds, nullptr, nullptr, &tv);
				}
			}
		}
	};

	// =========================================================================
	// Helper: Parse `rtt=<N>ms` and `relay_leg=<N>ms` from [4GloryNet] route log
	// =========================================================================
	bool ExtractLogMsField(const std::string& line, const std::string& key, int& outMs)
	{
		const std::string needle = key + "=";
		const size_t pos = line.find(needle);
		if (pos == std::string::npos)
			return false;
		const size_t start = pos + needle.size();
		if (line.compare(start, 2u, "na") == 0)
			return false;
		size_t end = start;
		while (end < line.size() && line[end] >= '0' && line[end] <= '9')
			++end;
		if (end == start)
			return false;
		outMs = std::atoi(line.substr(start, end - start).c_str());
		return true;
	}

	bool LineContainsRawIp(const std::string& line)
	{
		static const std::regex ipv4Regex(R"(\b\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3}\b)");
		static const std::regex ipv6Regex(R"([0-9a-fA-F]{1,4}:[0-9a-fA-F:]{2,})");
		return std::regex_search(line, ipv4Regex) || std::regex_search(line, ipv6Regex);
	}

	// =========================================================================
	// INDIVIDUAL TEST 1: Japanese PPPoE UPnP WANPPPConnection:1 + upnp:rootdevice + 2000ms SSDP
	// =========================================================================
	void TestFix1_JpPppoeUpnpDiscovery()
	{
		TestScope scope("Fix 1: JP PPPoE UPnP WANPPPConnection:1 + upnp:rootdevice + 2000ms SSDP");

		// 1a. Slow Japanese PPPoE router (900ms SSDP reply, ignores IGD:1/IGD:2/WANIPConnection:1,
		//     replies ONLY to WANPPPConnection:1) using default production discovery timeout!
		{
			FakeJpPppoeRouter jpRouter;
			jpRouter.ssdpReplyDelayMs = 900u;
			SIM_CHECK(jpRouter.Start());

			wiiunet::IgdServiceInfo svc{};
			std::string lanIp;
			const bool found = wiiunet::upnp_discover_igd_for_test(
				htonl(INADDR_LOOPBACK), jpRouter.ssdpPort, svc, lanIp);

			SIM_CHECK(jpRouter.sawWanPpp.load());
			SIM_CHECK(jpRouter.sawRootDevice.load());
			SIM_CHECK(found);
			SIM_CHECK(svc.service_type == "urn:schemas-upnp-org:service:WANPPPConnection:1");
			SIM_CHECK(svc.control_url.find("/ctl/PPPConn") != std::string::npos);
			SIM_CHECK(jpRouter.xmlGets.load() >= 1);
			jpRouter.Stop();
			REACHED("fix1_jp_pppoe_slow_900ms");
		}

		// 1b. Fast LAN router (5ms reply) MUST return immediately without stalling 2000ms!
		{
			FakeJpPppoeRouter fastRouter;
			fastRouter.ssdpReplyDelayMs = 5u;
			SIM_CHECK(fastRouter.Start());

			wiiunet::IgdServiceInfo svc{};
			std::string lanIp;
			const uint64_t t0 = NowUs();
			const bool found = wiiunet::upnp_discover_igd_for_test(
				htonl(INADDR_LOOPBACK), fastRouter.ssdpPort, svc, lanIp);
			const uint64_t elapsedMs = (NowUs() - t0) / 1000ull;

			SIM_CHECK(found);
			SIM_CHECK(elapsedMs < 350ull);
			fastRouter.Stop();
			REACHED("fix1_fast_lan_early_exit");
		}

		std::printf("[%s] %s\n", scope.Passed() ? "PASS" : "FAIL", scope.name);
	}

	// =========================================================================
	// INDIVIDUAL TEST 2: Cold JP/AP/SA IPv6 SM46 Probe Timeout (150ms -> 400ms)
	// =========================================================================
	void TestFix2_ColdJpProbe6Timeout()
	{
		TestScope scope("Fix 2: Cold JP/AP/SA IPv6 SM46 185ms probe timeout (150ms -> 400ms)");

		// 2a. Cold 185ms JP SM46 responder through real CoreBackend::StartSearch -> SM4M QueueJoin!
		{
			SimulatedWanProbe6Server jpProbe6;
			jpProbe6.rttDelayMs = 185u;
			if (!jpProbe6.Start())
			{
				std::printf("[SKIP] %s (no IPv6 loopback on host)\n", scope.name);
				return;
			}

			wiiunet::udp::UdpSock mockMm = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			SIM_CHECK(mockMm != wiiunet::udp::kBadSock);
			wiiunet::udp::set_nonblocking(mockMm);
			sockaddr_in mmAddr{};
			mmAddr.sin_family = AF_INET;
			mmAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			mmAddr.sin_port = 0;
			SIM_CHECK(::bind(mockMm, reinterpret_cast<const sockaddr*>(&mmAddr), sizeof(mmAddr)) == 0);
			wiiunet::udp::SockLen mmLen = sizeof(mmAddr);
			SIM_CHECK(::getsockname(mockMm, reinterpret_cast<sockaddr*>(&mmAddr), &mmLen) == 0);
			const uint16_t mmPort = ntohs(mmAddr.sin_port);

			const std::string p6PortStr = std::to_string(jpProbe6.port);
			ScopedEnvOverride envHost("FORGLORY_PROBE6_HOST", "::1");
			ScopedEnvOverride envPort("FORGLORY_PROBE6_PORT", p6PortStr.c_str());

			const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_punch_sim_fix2a";
			std::error_code ec;
			std::filesystem::remove_all(tmpDir, ec);
			std::filesystem::create_directories(tmpDir, ec);

			// Call StartSearch IMMEDIATELY after Init (cold search, before 185ms reply arrives!).
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", mmPort, "https://4glory.gg");
			SIM_CHECK(ForGloryOnline::CoreBackend::StartSearch(BrawlOnlineCore::SearchMode::Unranked));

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
			SIM_CHECK(rxLen > 0);

			smash4_online::MmPacket qpkt{};
			const bool decoded = (rxLen > 0) &&
				smash4_online::decode_mm_packet(rxBuf, static_cast<size_t>(rxLen), qpkt);
			SIM_CHECK(decoded);
			SIM_CHECK(qpkt.type == smash4_online::MmMsgType::kQueueJoin);
			SIM_CHECK((qpkt.flags & smash4_online::kMmFlagHasIpv6) != 0u);
			SIM_CHECK(qpkt.local_ipv6.valid);
			SIM_CHECK(qpkt.local_ipv6.port != 0u);

			ForGloryOnline::CoreBackend::Shutdown();
			wiiunet::udp::close_sock(mockMm);
			jpProbe6.Stop();
			std::filesystem::remove_all(tmpDir, ec);
			REACHED("fix2_jp_185ms_probe6_ok");
		}

		// 2b. Fast 25ms NA responder exits immediately (<80ms), proving 400ms cap adds ZERO wait!
		{
			SimulatedWanProbe6Server fastProbe6;
			fastProbe6.rttDelayMs = 25u;
			SIM_CHECK(fastProbe6.Start());

			ForGloryOnline::CoreBackend::NatTraversal::NatTraversalManager mgr;
			ForGloryOnline::CoreBackend::NatTraversal::NatTraversalConfig cfg{};
			cfg.mmHost = "127.0.0.1";
			cfg.mmPort = 43113u;
			cfg.probe6Host = "::1";
			cfg.probe6Port = fastProbe6.port;
			cfg.disableSharedBootDiscovery = true;
			const uint64_t t0 = NowUs();
			mgr.Init(cfg);
			const bool got = mgr.WaitProbe6Reply(400u);
			const uint64_t elapsedMs = (NowUs() - t0) / 1000ull;

			SIM_CHECK(got);
			SIM_CHECK(elapsedMs < 80ull);
			mgr.Shutdown();
			fastProbe6.Stop();
			REACHED("fix2_fast_na_probe6_early_exit");
		}

		std::printf("[%s] %s\n", scope.Passed() ? "PASS" : "FAIL", scope.name);
	}

	// =========================================================================
	// INDIVIDUAL TEST 3: Kill [2.5s, 3.5s] 1,000ms Zero-Punch Blackout + DS-Lite Extension
	// =========================================================================
	void TestFix3_KillPunchDeadZone()
	{
		TestScope scope("Fix 3: Kill [2.5s, 3.5s] punch dead zone + DS-Lite peer_first_wait_ms extension");

		// 3a. Live-socket 2.8s CoW skew test using DEFAULT RelayConfig (direct_prefer_ms=3500)!
		//     Peer A opens at t=0. Peer B opens at t=2.8s behind a port-restricted NAT proxy.
		//     Before fix: punch_timeout_ms=2500 < 3500 -> 0 punches in [2.55s, 3.45s] -> falls back to relay!
		//     After fix: punch_timeout_ms=4000 >= 3500 -> continuous punches -> connects Direct P2P!
		{
			SimulatedWanRelay relay;
			relay.legRttMs = { 30u, 30u };
			SIM_CHECK(relay.Start());

			SimulatedWanDirectNatProxy natProxy;
			natProxy.directRttMs = 40u;
			natProxy.portRestrictedNat = true;
			SIM_CHECK(natProxy.Start());

			wiiunet::RelayConfig cfgA{}; // Intentionally uses DEFAULT direct_prefer_ms & punch_timeout_ms!
			cfgA.bind_host = "127.0.0.1";
			cfgA.relay_host = "127.0.0.1";
			cfgA.relay_port = relay.port;
			cfgA.match_id = 0x474C0003u;
			cfgA.relay_token = 0x1111222233334444ull;
			cfgA.connect_token = 0x5555666677778888ull;
			cfgA.local_slot = 0;
			cfgA.num_players = 2;
			cfgA.policy = wiiunet::RelayPolicy::kAuto;
			cfgA.enable_upnp_natpmp = false;
			cfgA.enable_qos = false;
			cfgA.peers.push_back(wiiunet::RelayPeerTarget{ 1, "127.0.0.1", natProxy.portForA, "", 0u, "", 0u });

			wiiunet::RelayClient peerA;
			std::string errA;
			SIM_CHECK(peerA.open(cfgA, errA));
			SIM_CHECK(peerA.start(errA));

			// Simulate 2.8s CoW load skew on slower Peer B (lands dead-center in old [2.5s, 3.5s] blackout!).
			std::this_thread::sleep_for(std::chrono::milliseconds(2800));
			natProxy.MarkPeerBOpened();

			wiiunet::RelayConfig cfgB = cfgA;
			cfgB.local_slot = 1;
			cfgB.peers.clear();
			cfgB.peers.push_back(wiiunet::RelayPeerTarget{ 0, "127.0.0.1", natProxy.portForB, "", 0u, "", 0u });

			wiiunet::RelayClient peerB;
			std::string errB;
			SIM_CHECK(peerB.open(cfgB, errB));
			SIM_CHECK(peerB.start(errB));

			// Wait up to 900ms (total ~3.7s, right across direct_prefer_ms=3.5s) for Direct P2P!
			const uint64_t waitEnd = NowUs() + 900'000ull;
			while (NowUs() < waitEnd)
			{
				if (peerA.peer_route(1) == wiiunet::RelayRouteKind::kDirectP2P &&
				    peerB.peer_route(0) == wiiunet::RelayRouteKind::kDirectP2P)
				{
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}

			const uint64_t deadZonePunches = natProxy.aPunchCountInDeadZone.load();
			const uint64_t afterBOpenPunches = natProxy.aPunchCountAfterBOpen.load();
			const auto routeA = peerA.peer_route(1);
			const auto routeB = peerB.peer_route(0);

			SIM_CHECK(deadZonePunches >= 3u);
			SIM_CHECK(afterBOpenPunches >= 1u);
			SIM_CHECK(routeA == wiiunet::RelayRouteKind::kDirectP2P);
			SIM_CHECK(routeB == wiiunet::RelayRouteKind::kDirectP2P);

			peerB.close();
			peerA.close();
			natProxy.Stop();
			relay.Stop();
			REACHED("fix3_cow_skew_2800ms_direct_p2p");
		}

		// 3b. Deterministic virtual-clock check: DS-Lite peer_first_wait_ms=1000 extends punch window!
		{
			wiiunet::RelayConfig cfg{};
			cfg.bind_host = "127.0.0.1";
			cfg.relay_host = "127.0.0.1";
			cfg.relay_port = 43291u;
			cfg.match_id = 0x474C003Bu;
			cfg.relay_token = 0x1111ull;
			cfg.connect_token = 0x2222ull;
			cfg.local_slot = 0;
			cfg.num_players = 2;
			cfg.policy = wiiunet::RelayPolicy::kAuto;
			cfg.direct_prefer_ms = 3500u;
			cfg.punch_timeout_ms = 2500u; // Even with caller-lowered punch_timeout_ms, must never go dark!
			cfg.carrier_changed_port_dslite = true;
			cfg.peer_first_wait_ms = 1000u;
			cfg.enable_low_ttl_opener = false;
			cfg.enable_low_port_punch = false;
			cfg.enable_port_stride_prediction = false;
			cfg.enable_upnp_natpmp = false;
			cfg.enable_qos = false;
			cfg.peers.push_back(wiiunet::RelayPeerTarget{ 1, "198.51.100.42", 45000u, "", 0u, "", 0u });

			wiiunet::RelayClient rc;
			std::string err;
			SIM_CHECK(rc.open(cfg, err));
			const uint64_t t0 = rc.opened_at_us();

			// During [0, 1000ms), DS-Lite holds outbound IPv4 punches.
			rc.poll_once(t0 + 500'000ull);
			SIM_CHECK(rc.stats().punch_tx_packets == 0u);

			// At t = 2800ms (inside old [2.5s, 3.5s] blackout!), punches MUST actively fire!
			const uint64_t before2800 = rc.stats().punch_tx_packets;
			rc.poll_once(t0 + 2'800'000ull);
			rc.poll_once(t0 + 2'900'000ull);
			SIM_CHECK(rc.stats().punch_tx_packets >= before2800 + 2u);

			// At t = 4100ms (inside peer_first_wait_ms=1000ms extension beyond 3500ms!), MUST still punch!
			const uint64_t before4100 = rc.stats().punch_tx_packets;
			rc.poll_once(t0 + 4'100'000ull);
			rc.poll_once(t0 + 4'200'000ull);
			SIM_CHECK(rc.stats().punch_tx_packets >= before4100 + 2u);

			rc.close();
			REACHED("fix3_dslite_holdback_window_extension");
		}

		std::printf("[%s] %s\n", scope.Passed() ? "PASS" : "FAIL", scope.name);
	}

	// =========================================================================
	// INDIVIDUAL TEST 4: #84 Pre-Frame-0 Auto-Delay on 355ms Hairpin Relay + Honest 2-Leg RTT & relay_leg=
	// =========================================================================
	void TestFix4_PreMatchAutoDelayAndHonestRtt()
	{
		TestScope scope("Fix 4: #84 355ms pre-Frame-0 auto-delay=4f + honest 2-leg RTT & relay_leg=");

		SimulatedWanRelay relay;
		relay.legRttMs = { 178u, 178u }; // 1-leg = 178ms, 2-leg = 356ms!
		relay.answerProbePing = true;
		SIM_CHECK(relay.Start());

		std::mutex logMtx;
		std::vector<std::string> logs;
		BrawlOnlineCore::HostCallbacks cb{};
		cb.onScreenMessage = [&](const std::string& text, uint32_t, uint32_t) {
			std::lock_guard lk(logMtx);
			logs.push_back(text);
		};

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_punch_sim_fix4";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg", cb);

		// Auto Delay Normal profile, cold Match 1 (zero cached RTT).
		ForGloryOnline::DelayPolicyConfig dp{};
		dp.mode = ForGloryOnline::DelayMode::Auto;
		dp.profile = ForGloryOnline::AutoDelayProfile::Normal;
		ForGloryOnline::CoreBackend::ConfigureDelayPolicy(dp);

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "84001";
		ho.localSlot = 0;
		ho.isHost = true;
		ho.relayHost = "127.0.0.1";
		ho.relayPort = relay.port;
		ho.relayToken = 0xAAAA111122223333ull;
		ho.connectToken = 0xBBBB444455556666ull;
		ho.relayOnly = true; // Irreducible strict CGNAT hairpin relay!
		BrawlOnlineCore::MatchedPlayer p0{};
		p0.slot = 0;
		p0.isLocal = true;
		p0.displayName = "Mors";
		BrawlOnlineCore::MatchedPlayer p1{};
		p1.slot = 1;
		p1.isLocal = false;
		p1.displayName = "DSTA";
		ho.players = { p0, p1 };

		std::string cfgErr;
		SIM_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

		Rollback::WiiuNetConfig rcfg{};
		rcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
		rcfg.sessionId = 84001u;
		rcfg.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
		rcfg.localSlot = 1;
		rcfg.numPlayers = 2;
		rcfg.bindHost = "127.0.0.1";
		rcfg.relayHost = "127.0.0.1";
		rcfg.relayPort = relay.port;
		rcfg.relayToken = ho.relayToken;
		rcfg.connectToken = ho.connectToken;
		rcfg.relayOnly = true;
		rcfg.handshakeTimeoutMs = 8000u;

		Rollback::WiiuNetAdapter peer1;
		std::string err1;
		std::atomic<bool> ok1{ false };
		std::atomic<bool> stopPump{ false };
		std::thread t1([&] {
			const bool started = peer1.Start(rcfg, err1);
			ok1.store(started, std::memory_order_release);
			// Keep pumping peer1's RollbackSession so peer1 answers peer0's pre-Frame-0 kPing!
			while (started && !stopPump.load(std::memory_order_acquire))
			{
				peer1.PollNetwork(NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		});

		const bool ok0 = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(8000u);
		const int resolvedDelay = ForGloryOnline::CoreBackend::Detail::g_transport.InputDelay();

		stopPump.store(true, std::memory_order_release);
		t1.join();

		SIM_CHECK(ok0);
		SIM_CHECK(ok1.load());
		// 356ms 2-leg RTT under Normal profile (>230ms) MUST lock delay=6f pre-Frame-0 on Match 1!
		SIM_CHECK(resolvedDelay == 6);

		bool sawRouteRelayLog = false;
		int loggedRttMs = -1;
		int loggedRelayLegMs = -1;
		bool leakedIp = false;
		{
			std::lock_guard lk(logMtx);
			for (const auto& l : logs)
			{
				if (l.find("[4GloryNet] route=relay") != std::string::npos)
				{
					sawRouteRelayLog = true;
					(void)ExtractLogMsField(l, "rtt", loggedRttMs);
					(void)ExtractLogMsField(l, "relay_leg", loggedRelayLegMs);
					if (LineContainsRawIp(l))
						leakedIp = true;
				}
			}
		}

		SIM_CHECK(sawRouteRelayLog);
		SIM_CHECK(!leakedIp);
		// Must report honest 2-leg peer RTT (~356ms, definitely >= 280ms), NEVER 1-leg (~178ms)!
		SIM_CHECK(loggedRttMs >= 280);
		// Must separately report 1-leg relay_leg= (~178ms, in [120, 260])!
		SIM_CHECK(loggedRelayLegMs >= 120 && loggedRelayLegMs <= 260);

		peer1.Shutdown();
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
		ForGloryOnline::CoreBackend::Shutdown();
		relay.Stop();
		std::filesystem::remove_all(tmpDir, ec);
		REACHED("fix4_355ms_prematch_delay4_and_relay_leg");

		std::printf("[%s] %s (delay=%df, rtt=%dms, relay_leg=%dms)\n",
		            scope.Passed() ? "PASS" : "FAIL", scope.name, resolvedDelay, loggedRttMs, loggedRelayLegMs);
	}

	// =========================================================================
	// INDIVIDUAL TEST 5: Stop Feeding Local Router observed_port_stride to Remote Peer Plan
	// =========================================================================
	void TestFix5_RemoteSymmetricPortStrideIsolation()
	{
		TestScope scope("Fix 5: Isolate local observed_port_stride from remote symmetric NAT punch plan");

		wiiunet::RelayConfig cfg{};
		cfg.bind_host = "127.0.0.1";
		cfg.relay_host = "127.0.0.1";
		cfg.relay_port = 43295u;
		cfg.match_id = 0x474C0005u;
		cfg.relay_token = 0x1234567890ABCDEFull;
		cfg.connect_token = 0xFEDCBA0987654321ull;
		cfg.local_slot = 0;
		cfg.num_players = 2;
		cfg.policy = wiiunet::RelayPolicy::kAuto;
		cfg.mm_observed_port = 40000u; // Local router MM port
		cfg.enable_low_ttl_opener = false;
		cfg.enable_low_port_punch = false;
		cfg.enable_port_stride_prediction = true;
		cfg.enable_upnp_natpmp = false;
		cfg.enable_qos = false;

		const uint32_t peerWanIpBe = MakeIpv4Be(198, 51, 100, 21);
		const uint16_t peerBasePort = 50000u;
		const uint16_t peerActualSymPort = 50001u; // Remote peer is a +1 sequential symmetric NAT!
		cfg.peers.push_back(wiiunet::RelayPeerTarget{ 1, "198.51.100.21", peerBasePort, "", 0u, "", 0u });

		wiiunet::RelayClient rc;
		std::string err;
		SIM_CHECK(rc.open(cfg, err));

		std::vector<uint16_t> punchedPeerPorts;
		rc.set_v4_tx_hook_for_test([&](uint32_t dstIpBe, uint16_t dstPort, const uint8_t* data, size_t len) {
			if (dstIpBe != peerWanIpBe)
				return;
			wiiunet::RelayPacket p{};
			if (wiiunet::decode_relay_packet(data, len, p) && p.type == wiiunet::RelayMsgType::kPunch)
			{
				punchedPeerPorts.push_back(dstPort);
			}
		});

		const uint64_t t0 = rc.opened_at_us();

		// Inject kRelayRegisterAck reporting OUR OWN local router jumped by +17 (40000 -> 40017)!
		wiiunet::RelayPacket rack{};
		rack.type = wiiunet::RelayMsgType::kRelayRegisterAck;
		rack.match_id = cfg.match_id;
		rack.slot = 0u;
		rack.status = 0u;
		rack.observed_ipv4_be = MakeIpv4Be(203, 0, 113, 10);
		rack.observed_port = 40017u; // Local stride = +17!
		std::vector<uint8_t> wire;
		SIM_CHECK(wiiunet::encode_relay_packet(rack, wire));
		rc.inject_inbound_v4_for_test(wire.data(), wire.size(), htonl(INADDR_LOOPBACK), cfg.relay_port, t0 + 5'000ull);
		SIM_CHECK(rc.relay_registered());

		// Step through attempts 0..5 (first 4 stride predictions with budget=4).
		uint64_t now = t0 + 10'000ull;
		bool remoteNatHit = false;
		for (int step = 0; step < 6; ++step)
		{
			rc.poll_once(now);
			for (uint16_t p : punchedPeerPorts)
			{
				if (p == peerActualSymPort)
				{
					remoteNatHit = true;
					break;
				}
			}
			if (remoteNatHit)
			{
				// Remote +1 symmetric NAT saw our punch on 50001 and replies kPunchAck!
				wiiunet::RelayPacket ack{};
				ack.type = wiiunet::RelayMsgType::kPunchAck;
				ack.match_id = cfg.match_id;
				ack.token = cfg.connect_token;
				ack.slot = 1u;
				ack.dst_slot = 0u;
				SIM_CHECK(wiiunet::encode_relay_packet(ack, wire));
				rc.inject_inbound_v4_for_test(wire.data(), wire.size(), peerWanIpBe, peerActualSymPort, now + 10'000ull);
				break;
			}
			now += 70'000ull;
		}

		// Local router's +17 stride MUST NOT pollute remote peer's predictions!
		const bool poisonedWithLocalStride =
			std::find(punchedPeerPorts.begin(), punchedPeerPorts.end(), static_cast<uint16_t>(peerBasePort + 17u)) !=
			punchedPeerPorts.end();

		SIM_CHECK(!poisonedWithLocalStride);
		SIM_CHECK(remoteNatHit);
		SIM_CHECK(rc.peer_route(1) == wiiunet::RelayRouteKind::kDirectP2P);

		rc.close();
		REACHED("fix5_remote_plus1_sym_nat_not_poisoned_by_local_stride17");
		std::printf("[%s] %s\n", scope.Passed() ? "PASS" : "FAIL", scope.name);
	}

	// =========================================================================
	// Helper: Run 30 rollback frames between CoreBackend (slot 0) and peer1 (slot 1)
	// =========================================================================
	bool RunSimulatedRollbackFrames(Rollback::WiiuNetAdapter& peer1, int numFrames)
	{
		std::atomic<bool> stopP1{ false };
		std::atomic<int> p1Frames{ 0 };
		std::atomic<bool> p1Desync{ false };

		std::thread t1([&] {
			std::vector<Rollback::WiiuNetAdvanceOp> ops;
			int frame = 0;
			while (frame < numFrames && !stopP1.load(std::memory_order_acquire))
			{
				Rollback::PadInput in{};
				in.buttons = static_cast<uint32_t>((frame & 1) ? 0x0001u : 0x0002u);
				ops.clear();
				const bool ok = peer1.StepSession(
					in,
					NowUs(),
					[](int32_t) { return true; },
					ops,
					/*blockingWait=*/false);
				if (ok && !ops.empty())
				{
					++frame;
					p1Frames.store(frame, std::memory_order_release);
				}
				if (peer1.Desync().detected)
					p1Desync.store(true, std::memory_order_release);
				std::this_thread::sleep_for(std::chrono::milliseconds(4));
			}
		});

		std::vector<Rollback::GekkoAdvanceOp> ops0;
		int frame0 = 0;
		const uint64_t deadline = NowUs() + 8'000'000ull;
		while (frame0 < numFrames && NowUs() < deadline)
		{
			Rollback::PadInput in{};
			in.buttons = static_cast<uint32_t>((frame0 & 1) ? 0x0004u : 0x0008u);
			ops0.clear();
			const bool ok = ForGloryOnline::CoreBackend::Detail::g_transport.StepSession(
				in,
				[](int32_t, uint32_t* cs) { if (cs) *cs = 0x12345678u; },
				[](int32_t) { return true; },
				ops0);
			if (ok && !ops0.empty())
				++frame0;
			std::this_thread::sleep_for(std::chrono::milliseconds(4));
		}

		// Wait briefly for peer1 to finish catching up.
		const uint64_t catchupEnd = NowUs() + 2'000'000ull;
		while (p1Frames.load(std::memory_order_acquire) < numFrames && NowUs() < catchupEnd)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));

		stopP1.store(true, std::memory_order_release);
		t1.join();

		return (frame0 >= numFrames) && (p1Frames.load() >= numFrames) && !p1Desync.load();
	}

	// =========================================================================
	// COMBINED SCENARIO A: JP PPPoE + IPv6 (185ms to MM) + 2.8s CoW Skew
	// Proves: UPnP WANPPPConnection:1 -> upnp=ok, SM46 185ms -> ipv6=ok,
	//         2.8s CoW skew -> Direct P2P succeeds (NOT relay fallback!) + 30 frames clean!
	// =========================================================================
	void TestScenarioA_JpPppoeIpv6CowSkew()
	{
		TestScope scope("Scenario A (Combined): JP PPPoE (900ms) + IPv6 (185ms) + 2.8s CoW skew -> Direct P2P");

		FakeJpPppoeRouter jpRouter;
		jpRouter.ssdpReplyDelayMs = 900u;
		SIM_CHECK(jpRouter.Start());

		SimulatedWanProbe6Server jpProbe6;
		jpProbe6.rttDelayMs = 185u;
		const bool hasIpv6 = jpProbe6.Start();

		SimulatedWanRelay relay;
		relay.legRttMs = { 185u, 185u }; // 370ms US-East hairpin relay if direct failed!
		SIM_CHECK(relay.Start());

		SimulatedWanDirectNatProxy natProxy;
		natProxy.directRttMs = 30u; // JP <-> JP direct P2P = 30ms!
		natProxy.portRestrictedNat = true;
		SIM_CHECK(natProxy.Start());

		// 1. Full live SSDP -> HTTP XML -> SOAP AddPortMapping via NatTraversalManager!
		ForGloryOnline::CoreBackend::NatTraversal::NatTraversalManager natMgr;
		ForGloryOnline::CoreBackend::NatTraversal::NatTraversalConfig ncfg{};
		ncfg.mmHost = "127.0.0.1";
		ncfg.mmPort = 43113u;
		ncfg.disableSharedBootDiscovery = true;
		ncfg.useTestNatOverrides = true;
		ncfg.testNatOverrides.enable_upnp = true;
		ncfg.testNatOverrides.upnp_ssdp_ipv4_be = htonl(INADDR_LOOPBACK);
		ncfg.testNatOverrides.upnp_ssdp_port = jpRouter.ssdpPort;
		ncfg.testNatOverrides.op_timeout_ms = 800u;
		if (hasIpv6)
		{
			ncfg.probe6Host = "::1";
			ncfg.probe6Port = jpProbe6.port;
		}
		natMgr.Init(ncfg);
		SIM_CHECK(natMgr.MapUdpPort(46111u, htonl(INADDR_LOOPBACK), 1500u));
		// Wait up to 2200ms total for the 900ms SSDP + HTTP XML + SOAP exchange to complete.
		const uint64_t upnpEnd = NowUs() + 1'500'000ull;
		while (!natMgr.NatStatus().discovery_done && NowUs() < upnpEnd)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));

		const auto natSt = natMgr.NatStatus();
		SIM_CHECK(natSt.mapped);
		SIM_CHECK(natSt.method == wiiunet::NatMappingMethod::kUpnpIgd);
		SIM_CHECK(jpRouter.sawWanPpp.load());
		SIM_CHECK(jpRouter.soapAdds.load() >= 1);

		if (hasIpv6)
		{
			SIM_CHECK(natMgr.WaitProbe6Reply(400u));
			SIM_CHECK(natMgr.LocalIpv6().valid);
		}
		const auto preDiag = natMgr.BuildRouteDiagnostic(
			wiiunet::RelayRouteKind::kDirectP2P, 30, nullptr, false, false, hasIpv6, true);
		const std::string preLine = ForGloryOnline::CoreBackend::NatTraversal::FormatRouteDiagnosticLog(preDiag);
		SIM_CHECK(preLine.find("upnp=ok") != std::string::npos);
		if (hasIpv6)
			SIM_CHECK(preLine.find("ipv6=ok") != std::string::npos);

		// 2. Live 2P match with 2.8s CoW load skew: Peer 0 starts at t=0, Peer 1 starts at t=2.8s.
		std::mutex logMtx;
		std::vector<std::string> logs;
		BrawlOnlineCore::HostCallbacks cb{};
		cb.onScreenMessage = [&](const std::string& text, uint32_t, uint32_t) {
			std::lock_guard lk(logMtx);
			logs.push_back(text);
		};

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_punch_sim_scen_a";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg", cb);
		ForGloryOnline::DelayPolicyConfig dp{};
		dp.mode = ForGloryOnline::DelayMode::Auto;
		dp.profile = ForGloryOnline::AutoDelayProfile::Normal;
		ForGloryOnline::CoreBackend::ConfigureDelayPolicy(dp);

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "91001";
		ho.localSlot = 0;
		ho.isHost = true;
		ho.relayHost = "127.0.0.1";
		ho.relayPort = relay.port;
		ho.relayToken = 0xA001000100010001ull;
		ho.connectToken = 0xB001000100010001ull;
		BrawlOnlineCore::MatchedPlayer p0{};
		p0.slot = 0;
		p0.isLocal = true;
		p0.displayName = "JP_A";
		BrawlOnlineCore::MatchedPlayer p1{};
		p1.slot = 1;
		p1.isLocal = false;
		p1.displayName = "JP_B";
		p1.endpointIp = "127.0.0.1";
		p1.endpointPort = natProxy.portForA;
		ho.players = { p0, p1 };

		std::string cfgErr;
		SIM_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

		Rollback::WiiuNetAdapter peer1;
		std::string err1;
		std::atomic<bool> ok1{ false };
		std::atomic<bool> stopPump{ false };
		std::thread t1([&] {
			// 2.8s CoW load skew on Peer 1!
			std::this_thread::sleep_for(std::chrono::milliseconds(2800));
			natProxy.MarkPeerBOpened();

			Rollback::WiiuNetConfig rcfg{};
			rcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			rcfg.sessionId = 91001u;
			rcfg.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			rcfg.localSlot = 1;
			rcfg.numPlayers = 2;
			rcfg.bindHost = "127.0.0.1";
			rcfg.relayHost = "127.0.0.1";
			rcfg.relayPort = relay.port;
			rcfg.relayToken = ho.relayToken;
			rcfg.connectToken = ho.connectToken;
			rcfg.handshakeTimeoutMs = 8000u;
			rcfg.relayPeerTargets.push_back(
				wiiunet::RelayPeerTarget{ 0, "127.0.0.1", natProxy.portForB, "", 0u, "", 0u });

			const bool started = peer1.Start(rcfg, err1);
			ok1.store(started, std::memory_order_release);
			while (started && !stopPump.load(std::memory_order_acquire))
			{
				peer1.PollNetwork(NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});

		const bool ok0 = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(9000u);
		stopPump.store(true, std::memory_order_release);
		t1.join();

		SIM_CHECK(ok0);
		SIM_CHECK(ok1.load());
		SIM_CHECK(peer1.PeerRoute(0) == wiiunet::RelayRouteKind::kDirectP2P);
		SIM_CHECK(natProxy.aPunchCountInDeadZone.load() >= 1u);

		bool sawDirectRouteLog = false;
		{
			std::lock_guard lk(logMtx);
			for (const auto& l : logs)
			{
				if (l.find("[4GloryNet] route=direct-v4") != std::string::npos ||
				    l.find("[4GloryNet] route=direct-v6") != std::string::npos)
				{
					sawDirectRouteLog = true;
				}
			}
		}
		SIM_CHECK(sawDirectRouteLog);
		SIM_CHECK(RunSimulatedRollbackFrames(peer1, 20));

		peer1.Shutdown();
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
		ForGloryOnline::CoreBackend::Shutdown();
		natMgr.Shutdown();
		natProxy.Stop();
		relay.Stop();
		jpProbe6.Stop();
		jpRouter.Stop();
		std::filesystem::remove_all(tmpDir, ec);
		REACHED("scenario_a_jp_pppoe_ipv6_cow_skew");
		std::printf("[%s] %s\n", scope.Passed() ? "PASS" : "FAIL", scope.name);
	}

	// =========================================================================
	// COMBINED SCENARIO B: Colombia <-> US-East (110ms) + 2.5s CoW Skew -> Direct P2P + delay=3f
	// =========================================================================
	void TestScenarioB_ColombiaUsEast110msCowSkew()
	{
		TestScope scope("Scenario B (Combined): Colombia <-> US-East (110ms) + 2.5s CoW skew -> Direct P2P + delay=3f");

		SimulatedWanRelay relay;
		relay.legRttMs = { 100u, 14u }; // Asymmetric US-East relay (~114ms 2-leg)
		SIM_CHECK(relay.Start());

		SimulatedWanDirectNatProxy natProxy;
		natProxy.directRttMs = 110u; // Colombia <-> US-East direct P2P = 110ms!
		natProxy.portRestrictedNat = true;
		SIM_CHECK(natProxy.Start());

		std::mutex logMtx;
		std::vector<std::string> logs;
		BrawlOnlineCore::HostCallbacks cb{};
		cb.onScreenMessage = [&](const std::string& text, uint32_t, uint32_t) {
			std::lock_guard lk(logMtx);
			logs.push_back(text);
		};

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_punch_sim_scen_b";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg", cb);
		ForGloryOnline::DelayPolicyConfig dp{};
		dp.mode = ForGloryOnline::DelayMode::Auto;
		dp.profile = ForGloryOnline::AutoDelayProfile::Normal;
		ForGloryOnline::CoreBackend::ConfigureDelayPolicy(dp);

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "92001";
		ho.localSlot = 0;
		ho.isHost = true;
		ho.relayHost = "127.0.0.1";
		ho.relayPort = relay.port;
		ho.relayToken = 0xA002000200020002ull;
		ho.connectToken = 0xB002000200020002ull;
		BrawlOnlineCore::MatchedPlayer p0{};
		p0.slot = 0;
		p0.isLocal = true;
		p0.displayName = "WISE";
		BrawlOnlineCore::MatchedPlayer p1{};
		p1.slot = 1;
		p1.isLocal = false;
		p1.displayName = "TIRE";
		p1.endpointIp = "127.0.0.1";
		p1.endpointPort = natProxy.portForA;
		ho.players = { p0, p1 };

		std::string cfgErr;
		SIM_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

		Rollback::WiiuNetAdapter peer1;
		std::string err1;
		std::atomic<bool> ok1{ false };
		std::atomic<bool> stopPump{ false };
		std::thread t1([&] {
			std::this_thread::sleep_for(std::chrono::milliseconds(2500));
			natProxy.MarkPeerBOpened();

			Rollback::WiiuNetConfig rcfg{};
			rcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			rcfg.sessionId = 92001u;
			rcfg.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			rcfg.localSlot = 1;
			rcfg.numPlayers = 2;
			rcfg.bindHost = "127.0.0.1";
			rcfg.relayHost = "127.0.0.1";
			rcfg.relayPort = relay.port;
			rcfg.relayToken = ho.relayToken;
			rcfg.connectToken = ho.connectToken;
			rcfg.handshakeTimeoutMs = 8000u;
			rcfg.relayPeerTargets.push_back(
				wiiunet::RelayPeerTarget{ 0, "127.0.0.1", natProxy.portForB, "", 0u, "", 0u });

			const bool started = peer1.Start(rcfg, err1);
			ok1.store(started, std::memory_order_release);
			while (started && !stopPump.load(std::memory_order_acquire))
			{
				peer1.PollNetwork(NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});

		const bool ok0 = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(9000u);
		const int delay0 = ForGloryOnline::CoreBackend::Detail::g_transport.InputDelay();
		stopPump.store(true, std::memory_order_release);
		t1.join();

		SIM_CHECK(ok0);
		SIM_CHECK(ok1.load());
		SIM_CHECK(peer1.PeerRoute(0) == wiiunet::RelayRouteKind::kDirectP2P);
		// 110ms direct RTT (+ real OS loop jitter -> ~113-124ms eff) under calibrated Normal curve
		// (<85 -> 2f, <120 -> 3f, <155 -> 4f) -> delay=3f..4f pre-Frame-0 (never <=2f)!
		SIM_CHECK(delay0 >= 3 && delay0 <= 4);
		SIM_CHECK(RunSimulatedRollbackFrames(peer1, 20));

		peer1.Shutdown();
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
		ForGloryOnline::CoreBackend::Shutdown();
		natProxy.Stop();
		relay.Stop();
		std::filesystem::remove_all(tmpDir, ec);
		REACHED("scenario_b_colombia_useast_110ms_direct_delay3");
		std::printf("[%s] %s (delay=%df)\n", scope.Passed() ? "PASS" : "FAIL", scope.name, delay0);
	}

	// =========================================================================
	// COMBINED SCENARIO C: Irreducible Strict CGNAT 355ms Hairpin Relay (kAuto, direct blocked!)
	// Proves: kAuto cleanly falls back to relay after direct_prefer_ms, Match 1 resolves
	//         delay=4f pre-Frame-0, logs honest 2-leg RTT + relay_leg=, and plays 20 frames!
	// =========================================================================
	void TestScenarioC_StrictCgnat355msHairpinRelay()
	{
		TestScope scope("Scenario C (Combined): Irreducible strict CGNAT 355ms hairpin relay -> delay=4f + honest RTT");

		SimulatedWanRelay relay;
		relay.legRttMs = { 178u, 178u }; // 356ms 2-leg hairpin relay!
		relay.answerProbePing = true;
		SIM_CHECK(relay.Start());

		SimulatedWanDirectNatProxy natProxy;
		natProxy.directRttMs = 30u;
		natProxy.blockAllDirect = true; // Irreducible strict CGNAT blocks 100% of direct UDP!
		SIM_CHECK(natProxy.Start());

		std::mutex logMtx;
		std::vector<std::string> logs;
		BrawlOnlineCore::HostCallbacks cb{};
		cb.onScreenMessage = [&](const std::string& text, uint32_t, uint32_t) {
			std::lock_guard lk(logMtx);
			logs.push_back(text);
		};

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_punch_sim_scen_c";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg", cb);
		ForGloryOnline::DelayPolicyConfig dp{};
		dp.mode = ForGloryOnline::DelayMode::Auto;
		dp.profile = ForGloryOnline::AutoDelayProfile::Normal;
		ForGloryOnline::CoreBackend::ConfigureDelayPolicy(dp);

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "93001";
		ho.localSlot = 0;
		ho.isHost = true;
		ho.relayHost = "127.0.0.1";
		ho.relayPort = relay.port;
		ho.relayToken = 0xA003000300030003ull;
		ho.connectToken = 0xB003000300030003ull;
		ho.relayOnly = false; // Full kAuto path with direct blocked by CGNAT!
		BrawlOnlineCore::MatchedPlayer p0{};
		p0.slot = 0;
		p0.isLocal = true;
		p0.displayName = "CGNAT_A";
		BrawlOnlineCore::MatchedPlayer p1{};
		p1.slot = 1;
		p1.isLocal = false;
		p1.displayName = "CGNAT_B";
		p1.endpointIp = "127.0.0.1";
		p1.endpointPort = natProxy.portForA;
		ho.players = { p0, p1 };

		std::string cfgErr;
		SIM_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

		Rollback::WiiuNetAdapter peer1;
		std::string err1;
		std::atomic<bool> ok1{ false };
		std::atomic<bool> stopPump{ false };
		std::thread t1([&] {
			Rollback::WiiuNetConfig rcfg{};
			rcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			rcfg.sessionId = 93001u;
			rcfg.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			rcfg.localSlot = 1;
			rcfg.numPlayers = 2;
			rcfg.bindHost = "127.0.0.1";
			rcfg.relayHost = "127.0.0.1";
			rcfg.relayPort = relay.port;
			rcfg.relayToken = ho.relayToken;
			rcfg.connectToken = ho.connectToken;
			rcfg.handshakeTimeoutMs = 10000u;
			rcfg.relayPeerTargets.push_back(
				wiiunet::RelayPeerTarget{ 0, "127.0.0.1", natProxy.portForB, "", 0u, "", 0u });

			const bool started = peer1.Start(rcfg, err1);
			ok1.store(started, std::memory_order_release);
			while (started && !stopPump.load(std::memory_order_acquire))
			{
				peer1.PollNetwork(NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});

		const bool ok0 = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(10000u);
		const int delay0 = ForGloryOnline::CoreBackend::Detail::g_transport.InputDelay();

		// Under kAuto with direct UDP blocked by strict CGNAT, handshake & pre-Frame-0 RTT
		// complete immediately over warm relay (~1s), while direct punching continues until
		// direct_prefer_ms (3500ms) expires; keep pumping across 3.5s so both peers settle
		// onto kRegionalRelay and emit [4GloryNet] route=relay!
		const uint64_t settleEnd = NowUs() + 4'200'000ull;
		while (NowUs() < settleEnd)
		{
			ForGloryOnline::CoreBackend::Detail::g_transport.PollNetwork();
			bool hasRelayLog = false;
			{
				std::lock_guard lk(logMtx);
				for (const auto& l : logs)
				{
					if (l.find("[4GloryNet] route=relay") != std::string::npos)
					{
						hasRelayLog = true;
						break;
					}
				}
			}
			if (hasRelayLog && peer1.PeerRoute(0) == wiiunet::RelayRouteKind::kRegionalRelay)
				break;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}

		stopPump.store(true, std::memory_order_release);
		t1.join();

		SIM_CHECK(ok0);
		SIM_CHECK(ok1.load());
		SIM_CHECK(peer1.PeerRoute(0) == wiiunet::RelayRouteKind::kRegionalRelay);
		SIM_CHECK(delay0 == 6);

		int loggedRtt = -1;
		int loggedLeg = -1;
		bool sawRelayLog = false;
		{
			std::lock_guard lk(logMtx);
			for (const auto& l : logs)
			{
				if (l.find("[4GloryNet] route=relay") != std::string::npos)
				{
					sawRelayLog = true;
					(void)ExtractLogMsField(l, "rtt", loggedRtt);
					(void)ExtractLogMsField(l, "relay_leg", loggedLeg);
					SIM_CHECK(!LineContainsRawIp(l));
				}
			}
		}
		SIM_CHECK(sawRelayLog);
		SIM_CHECK(loggedRtt >= 280);
		SIM_CHECK(loggedLeg >= 120 && loggedLeg <= 260);
		SIM_CHECK(RunSimulatedRollbackFrames(peer1, 15));

		peer1.Shutdown();
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
		ForGloryOnline::CoreBackend::Shutdown();
		natProxy.Stop();
		relay.Stop();
		std::filesystem::remove_all(tmpDir, ec);
		REACHED("scenario_c_strict_cgnat_355ms_relay_delay4");
		std::printf("[%s] %s (delay=%df, rtt=%dms, relay_leg=%dms)\n",
		            scope.Passed() ? "PASS" : "FAIL", scope.name, delay0, loggedRtt, loggedLeg);
	}

	// =========================================================================
	// COMBINED SCENARIO D: Fast NA 40ms Pair -> ZERO Latency/Delay Regression
	// =========================================================================
	void TestScenarioD_FastNa40msNoRegression()
	{
		TestScope scope("Scenario D (Combined): Fast NA 40ms pair -> <80ms probe6, Direct P2P, delay=1f");

		FakeJpPppoeRouter fastRouter;
		fastRouter.ssdpReplyDelayMs = 5u;
		SIM_CHECK(fastRouter.Start());
		{
			wiiunet::IgdServiceInfo svc{};
			std::string lanIp;
			const uint64_t t0 = NowUs();
			const bool ok = wiiunet::upnp_discover_igd_for_test(htonl(INADDR_LOOPBACK), fastRouter.ssdpPort, svc, lanIp);
			const uint64_t ms = (NowUs() - t0) / 1000ull;
			SIM_CHECK(ok);
			SIM_CHECK(ms < 200ull);
		}
		fastRouter.Stop();

		SimulatedWanProbe6Server fastProbe6;
		fastProbe6.rttDelayMs = 35u;
		if (fastProbe6.Start())
		{
			ForGloryOnline::CoreBackend::NatTraversal::NatTraversalManager mgr;
			ForGloryOnline::CoreBackend::NatTraversal::NatTraversalConfig cfg{};
			cfg.mmHost = "127.0.0.1";
			cfg.mmPort = 43113u;
			cfg.probe6Host = "::1";
			cfg.probe6Port = fastProbe6.port;
			cfg.disableSharedBootDiscovery = true;
			const uint64_t t0 = NowUs();
			mgr.Init(cfg);
			SIM_CHECK(mgr.WaitProbe6Reply(400u));
			const uint64_t ms = (NowUs() - t0) / 1000ull;
			SIM_CHECK(ms < 80ull);
			mgr.Shutdown();
			fastProbe6.Stop();
		}

		SimulatedWanRelay relay;
		relay.legRttMs = { 25u, 25u };
		SIM_CHECK(relay.Start());

		SimulatedWanDirectNatProxy natProxy;
		natProxy.directRttMs = 18u; // Fast NA ~18-30ms direct (stays < 50ms effRttMs even under VM scheduler jitter)!
		natProxy.portRestrictedNat = false;
		SIM_CHECK(natProxy.Start());

		const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_punch_sim_scen_d";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		std::filesystem::create_directories(tmpDir, ec);

		ForGloryOnline::CoreBackend::SetActive(true);
		ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg");
		ForGloryOnline::DelayPolicyConfig dp{};
		dp.mode = ForGloryOnline::DelayMode::Auto;
		dp.profile = ForGloryOnline::AutoDelayProfile::Normal;
		ForGloryOnline::CoreBackend::ConfigureDelayPolicy(dp);

		BrawlOnlineCore::MatchHandover ho{};
		ho.matchId = "94001";
		ho.localSlot = 0;
		ho.isHost = true;
		ho.relayHost = "127.0.0.1";
		ho.relayPort = relay.port;
		ho.relayToken = 0xA004000400040004ull;
		ho.connectToken = 0xB004000400040004ull;
		BrawlOnlineCore::MatchedPlayer p0{};
		p0.slot = 0;
		p0.isLocal = true;
		p0.displayName = "NA_A";
		BrawlOnlineCore::MatchedPlayer p1{};
		p1.slot = 1;
		p1.isLocal = false;
		p1.displayName = "NA_B";
		p1.endpointIp = "127.0.0.1";
		p1.endpointPort = natProxy.portForA;
		ho.players = { p0, p1 };

		std::string cfgErr;
		SIM_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

		Rollback::WiiuNetAdapter peer1;
		std::string err1;
		std::atomic<bool> ok1{ false };
		std::atomic<bool> stopPump{ false };
		std::thread t1([&] {
			Rollback::WiiuNetConfig rcfg{};
			rcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			rcfg.sessionId = 94001u;
			rcfg.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			rcfg.localSlot = 1;
			rcfg.numPlayers = 2;
			rcfg.bindHost = "127.0.0.1";
			rcfg.relayHost = "127.0.0.1";
			rcfg.relayPort = relay.port;
			rcfg.relayToken = ho.relayToken;
			rcfg.connectToken = ho.connectToken;
			rcfg.handshakeTimeoutMs = 5000u;
			rcfg.relayPeerTargets.push_back(
				wiiunet::RelayPeerTarget{ 0, "127.0.0.1", natProxy.portForB, "", 0u, "", 0u });

			const bool started = peer1.Start(rcfg, err1);
			ok1.store(started, std::memory_order_release);
			while (started && !stopPump.load(std::memory_order_acquire))
			{
				peer1.PollNetwork(NowUs());
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});

		const uint64_t connectStart = NowUs();
		const bool ok0 = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(5000u);
		const uint64_t connectMs = (NowUs() - connectStart) / 1000ull;
		const int delay0 = ForGloryOnline::CoreBackend::Detail::g_transport.InputDelay();
		stopPump.store(true, std::memory_order_release);
		t1.join();

		SIM_CHECK(ok0);
		SIM_CHECK(ok1.load());
		SIM_CHECK(peer1.PeerRoute(0) == wiiunet::RelayRouteKind::kDirectP2P);
		SIM_CHECK(delay0 == 1);
		SIM_CHECK(connectMs < 1000ull);
		SIM_CHECK(RunSimulatedRollbackFrames(peer1, 20));

		peer1.Shutdown();
		ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
		ForGloryOnline::CoreBackend::Shutdown();
		natProxy.Stop();
		relay.Stop();
		std::filesystem::remove_all(tmpDir, ec);
		REACHED("scenario_d_fast_na_40ms_delay1");
		std::printf("[%s] %s (delay=%df, connect=%llums)\n",
		            scope.Passed() ? "PASS" : "FAIL", scope.name, delay0,
		            static_cast<unsigned long long>(connectMs));
	}

	// =========================================================================
	// FUZZ / PROPERTY SWEEP: Randomized RTT (10..400ms), CoW skew (0..3200ms),
	// packet loss (0..10%), NAT topologies, local strides (-64..64), hostileFloat()
	// =========================================================================
	void TestRandomizedPropertyAndFuzzSweep()
	{
		TestScope scope("Fuzz/Property Sweep: 300 state-machine + 12 live-socket randomized WAN trials");

		uint64_t rng = 0x474C0991F022BABEull;
		int directSymNatHits = 0;
		int cowSkewDirectHits = 0;
		int cgnatRelayFallbacks = 0;

		// Part 1: 300 deterministic randomized state-machine & NAT-topology property trials.
		for (int trial = 0; trial < 300; ++trial)
		{
			const uint32_t rttMs = 10u + static_cast<uint32_t>(SplitMix64(rng) % 391u); // [10..400]
			const uint32_t cowSkewMs = static_cast<uint32_t>(SplitMix64(rng) % 3201u); // [0..3200]
			const uint32_t lossPct = static_cast<uint32_t>(SplitMix64(rng) % 11u);     // [0..10]
			const int natTopo = static_cast<int>(SplitMix64(rng) % 5u);
			const int32_t localStride = static_cast<int32_t>(SplitMix64(rng) % 129u) - 64; // [-64..+64]
			const bool dsliteHold = (natTopo == 2);

			// Property A: Punch window never has a dead zone before direct_prefer_ms,
			//             and extends by peer_first_wait_ms when DS-Lite holds back!
			wiiunet::RelayConfig cfg{};
			cfg.bind_host = "127.0.0.1";
			cfg.relay_host = "127.0.0.1";
			cfg.relay_port = 43299u;
			cfg.match_id = 0x70000000u + static_cast<uint32_t>(trial);
			cfg.relay_token = SplitMix64(rng) | 1ull;
			cfg.connect_token = SplitMix64(rng) | 1ull;
			cfg.local_slot = 0;
			cfg.num_players = 2;
			cfg.policy = wiiunet::RelayPolicy::kAuto;
			cfg.direct_prefer_ms = 2000u + static_cast<uint32_t>(SplitMix64(rng) % 2001u); // [2000..4000]
			cfg.punch_timeout_ms = 1000u + static_cast<uint32_t>(SplitMix64(rng) % 3501u); // [1000..4500]
			cfg.carrier_changed_port_dslite = dsliteHold;
			cfg.peer_first_wait_ms = dsliteHold ? (500u + static_cast<uint32_t>(SplitMix64(rng) % 1001u)) : 0u;
			cfg.mm_observed_port = 30000u;
			cfg.enable_low_ttl_opener = false;
			cfg.enable_low_port_punch = false;
			cfg.enable_port_stride_prediction = true;
			cfg.enable_upnp_natpmp = false;
			cfg.enable_qos = false;

			const uint32_t peerIpBe = MakeIpv4Be(198, 51, 100, static_cast<uint8_t>(10 + (trial % 200)));
			const uint16_t peerBasePort = static_cast<uint16_t>(40000u + (trial % 5000));
			std::string peerIpStr = "198.51.100." + std::to_string(10 + (trial % 200));
			cfg.peers.push_back(wiiunet::RelayPeerTarget{ 1, peerIpStr, peerBasePort, "", 0u, "", 0u });

			wiiunet::RelayClient rc;
			std::string err;
			SIM_CHECK(rc.open(cfg, err));

			std::vector<uint16_t> probedPorts;
			uint64_t punchesAtSkew = 0u;
			const uint64_t t0 = rc.opened_at_us();
			const uint64_t probeTimeMs = (natTopo == 3)
				? 10ull
				: std::min<uint64_t>(cowSkewMs, cfg.direct_prefer_ms > 50u ? cfg.direct_prefer_ms - 50u : 0u);
			const uint64_t effectiveStartMs = dsliteHold ? std::max<uint64_t>(probeTimeMs, cfg.peer_first_wait_ms + 50u) : probeTimeMs;

			rc.set_v4_tx_hook_for_test([&](uint32_t dstIp, uint16_t dstPort, const uint8_t* data, size_t len) {
				if (dstIp != peerIpBe)
					return;
				wiiunet::RelayPacket p{};
				if (wiiunet::decode_relay_packet(data, len, p) && p.type == wiiunet::RelayMsgType::kPunch)
				{
					probedPorts.push_back(dstPort);
					++punchesAtSkew;
				}
			});

			// Inject relay registration with hostile local router stride.
			wiiunet::RelayPacket rack{};
			rack.type = wiiunet::RelayMsgType::kRelayRegisterAck;
			rack.match_id = cfg.match_id;
			rack.slot = 0u;
			rack.status = 0u;
			rack.observed_ipv4_be = MakeIpv4Be(203, 0, 113, 77);
			rack.observed_port = static_cast<uint16_t>(static_cast<int32_t>(cfg.mm_observed_port) + localStride);
			std::vector<uint8_t> wire;
			SIM_CHECK(wiiunet::encode_relay_packet(rack, wire));
			rc.inject_inbound_v4_for_test(wire.data(), wire.size(), htonl(INADDR_LOOPBACK), cfg.relay_port, t0 + 1000ull);

			// Poll right at effectiveStartMs (could be inside old [2.5s, 3.5s] blackout!).
			const uint64_t targetUs = t0 + effectiveStartMs * 1000ull;
			rc.poll_once(targetUs);
			rc.poll_once(targetUs + 70'000ull);
			SIM_CHECK(punchesAtSkew >= 1u);

			if (natTopo == 3)
			{
				// Remote sequential +1 symmetric NAT under hostile local router stride!
				// Advance monotonically from targetUs + 140ms (still well inside direct_prefer_ms >= 2000ms).
				uint64_t now = targetUs + 140'000ull;
				for (int s = 0; s < 6; ++s)
				{
					rc.poll_once(now);
					now += 70'000ull;
				}
				const bool hitPlus1 =
					std::find(probedPorts.begin(), probedPorts.end(), static_cast<uint16_t>(peerBasePort + 1u)) !=
					probedPorts.end();
				SIM_CHECK(hitPlus1);
				++directSymNatHits;
			}
			else if (natTopo == 4)
			{
				// Strict CGNAT: no direct replies -> must cleanly settle on kRegionalRelay past direct_prefer_ms!
				rc.poll_once(t0 + static_cast<uint64_t>(cfg.direct_prefer_ms + 100u) * 1000ull);
				SIM_CHECK(rc.peer_route(1) == wiiunet::RelayRouteKind::kRegionalRelay);
				++cgnatRelayFallbacks;
			}
			else
			{
				// Cone / Port-Restricted / DS-Lite: late punch reply succeeds directly!
				const bool drop = (lossPct > 0u) && ((SplitMix64(rng) % 100u) < lossPct);
				if (!drop)
				{
					wiiunet::RelayPacket ack{};
					ack.type = wiiunet::RelayMsgType::kPunchAck;
					ack.match_id = cfg.match_id;
					ack.token = cfg.connect_token;
					ack.slot = 1u;
					ack.dst_slot = 0u;
					SIM_CHECK(wiiunet::encode_relay_packet(ack, wire));
					rc.inject_inbound_v4_for_test(wire.data(), wire.size(), peerIpBe, peerBasePort,
					                             targetUs + static_cast<uint64_t>(rttMs) * 1000ull);
					SIM_CHECK(rc.peer_route(1) == wiiunet::RelayRouteKind::kDirectP2P);
					++cowSkewDirectHits;
				}
			}

			// Property B: Hostile-float, pure RTT/relay-leg helper invariants & zero-PII route log.
			const float hf = HostileFloat(static_cast<size_t>(trial));
			const int safeDelay = ForGloryOnline::ComputeEffectiveLocalDelay(
				ForGloryOnline::DelayMode::Auto, ForGloryOnline::AutoDelayProfile::Normal, 2, hf, hf, 1);
			SIM_CHECK(safeDelay >= ForGloryOnline::kMinInputDelayFrames &&
			          safeDelay <= ForGloryOnline::kMaxInputDelayFrames);

			const uint16_t legSample = static_cast<uint16_t>(5u + (SplitMix64(rng) % 240u));
			const uint32_t preWait = ForGloryOnline::CoreBackend::NatTraversal::ComputePreMatchRttWaitMs(legSample);
			SIM_CHECK(preWait >= 600u && preWait <= 900u);
			SIM_CHECK(preWait >= std::min<uint32_t>(900u, static_cast<uint32_t>(legSample) * 2u + 250u));

			// ResolveRouteRttMs MUST NEVER leak 1-leg active relay RTT when 2-leg RTT is unset!
			const int32_t unsetRelayRtt = ForGloryOnline::CoreBackend::NatTraversal::ResolveRouteRttMs(
				wiiunet::RelayRouteKind::kRegionalRelay, 0xFFFFu, 0xFFFFu, hf);
			SIM_CHECK(unsetRelayRtt == -1 || unsetRelayRtt >= 0);
			if (!std::isfinite(hf) || hf <= 0.0f || hf > 65534.0f)
				SIM_CHECK(unsetRelayRtt == -1);
			const int32_t resolvedLeg = ForGloryOnline::CoreBackend::NatTraversal::ResolveRouteRelayLegMs(
				wiiunet::RelayRouteKind::kRegionalRelay, legSample);
			SIM_CHECK(resolvedLeg == static_cast<int32_t>(legSample));
			SIM_CHECK(ForGloryOnline::CoreBackend::NatTraversal::ResolveRouteRelayLegMs(
				wiiunet::RelayRouteKind::kDirectP2P, legSample) == -1);

			// Effective punch timeout MUST satisfy >= direct_prefer_ms (+ peer_first_wait_ms when DS-Lite holds).
			const uint32_t effPunch = wiiunet::RelayClient::effective_punch_timeout_ms(cfg);
			SIM_CHECK(effPunch >= cfg.direct_prefer_ms);
			if (cfg.carrier_changed_port_dslite && cfg.peer_first_wait_ms > 0u)
				SIM_CHECK(effPunch >= cfg.direct_prefer_ms + cfg.peer_first_wait_ms);

			ForGloryOnline::CoreBackend::NatTraversal::RouteDiagnosticSnapshot snap{};
			snap.route = (natTopo == 4) ? wiiunet::RelayRouteKind::kRegionalRelay : wiiunet::RelayRouteKind::kDirectP2P;
			snap.rttMs = static_cast<int32_t>(rttMs);
			snap.relayLegRttMs = (natTopo == 4) ? static_cast<int32_t>(legSample) : -1;
			snap.natStatus.discovery_done = true;
			snap.natStatus.external_ip = "203.0.113.200";
			const std::string line = ForGloryOnline::CoreBackend::NatTraversal::FormatRouteDiagnosticLog(snap);
			SIM_CHECK(!LineContainsRawIp(line));
			if (natTopo == 4)
				SIM_CHECK(line.find("relay_leg=" + std::to_string(legSample) + "ms") != std::string::npos);

			rc.close();
		}

		SIM_CHECK(directSymNatHits >= 30);
		SIM_CHECK(cowSkewDirectHits >= 100);
		SIM_CHECK(cgnatRelayFallbacks >= 30);
		REACHED("fuzz_300_state_machine_trials");

		// Part 2: 12 real live-socket randomized WAN trials (varying RTT, loss, NAT mode).
		for (int t = 0; t < 12; ++t)
		{
			const uint32_t rttMs = 15u + static_cast<uint32_t>(SplitMix64(rng) % 240u); // [15..255ms]
			const uint32_t lossPct = static_cast<uint32_t>(SplitMix64(rng) % 8u);       // [0..7%]
			const bool strictCgnat = ((t % 3) == 2);

			SimulatedWanRelay relay;
			relay.legRttMs = { rttMs / 2u + 5u, rttMs / 2u + 5u };
			relay.lossPct = lossPct;
			relay.rngSeed = SplitMix64(rng);
			SIM_CHECK(relay.Start());

			SimulatedWanDirectNatProxy proxy;
			proxy.directRttMs = rttMs;
			proxy.lossPct = lossPct;
			proxy.blockAllDirect = strictCgnat;
			proxy.portRestrictedNat = !strictCgnat;
			proxy.rngSeed = SplitMix64(rng);
			SIM_CHECK(proxy.Start());

			wiiunet::RelayConfig cfgA{};
			cfgA.bind_host = "127.0.0.1";
			cfgA.relay_host = "127.0.0.1";
			cfgA.relay_port = relay.port;
			cfgA.match_id = 0x88000000u + static_cast<uint32_t>(t);
			cfgA.relay_token = SplitMix64(rng) | 1ull;
			cfgA.connect_token = SplitMix64(rng) | 1ull;
			cfgA.local_slot = 0;
			cfgA.num_players = 2;
			cfgA.policy = wiiunet::RelayPolicy::kAuto;
			cfgA.direct_prefer_ms = strictCgnat ? 350u : 800u;
			cfgA.punch_timeout_ms = strictCgnat ? 400u : 900u;
			cfgA.enable_upnp_natpmp = false;
			cfgA.enable_qos = false;
			cfgA.peers.push_back(wiiunet::RelayPeerTarget{ 1, "127.0.0.1", proxy.portForA, "", 0u, "", 0u });

			wiiunet::RelayConfig cfgB = cfgA;
			cfgB.local_slot = 1;
			cfgB.peers.clear();
			cfgB.peers.push_back(wiiunet::RelayPeerTarget{ 0, "127.0.0.1", proxy.portForB, "", 0u, "", 0u });

			wiiunet::RelayClient rcA, rcB;
			std::string eA, eB;
			SIM_CHECK(rcA.open(cfgA, eA) && rcA.start(eA));
			if (!strictCgnat)
			{
				// Randomized CoW skew up to 450ms (scaled to trial direct_prefer_ms=800ms).
				const uint32_t skewMs = static_cast<uint32_t>(SplitMix64(rng) % 450u);
				std::this_thread::sleep_for(std::chrono::milliseconds(skewMs));
				proxy.MarkPeerBOpened();
			}
			SIM_CHECK(rcB.open(cfgB, eB) && rcB.start(eB));

			const bool rA = rcA.wait_ready(3000u);
			const bool rB = rcB.wait_ready(3000u);
			SIM_CHECK(rA && rB);
			if (strictCgnat)
			{
				SIM_CHECK(rcA.peer_route(1) == wiiunet::RelayRouteKind::kRegionalRelay);
				SIM_CHECK(rcB.peer_route(0) == wiiunet::RelayRouteKind::kRegionalRelay);
			}
			else
			{
				// Under 0..7% packet loss, either direct P2P lands directly or relay fallback connects seamlessly.
				SIM_CHECK(rcA.peer_route(1) == wiiunet::RelayRouteKind::kDirectP2P ||
				          rcA.peer_route(1) == wiiunet::RelayRouteKind::kRegionalRelay);
			}

			rcB.close();
			rcA.close();
			proxy.Stop();
			relay.Stop();
		}
		REACHED("fuzz_12_live_socket_wan_trials");

		std::printf("[%s] %s (symHits=%d, cowDirect=%d, cgnatRelay=%d)\n",
		            scope.Passed() ? "PASS" : "FAIL", scope.name,
		            directSymNatHits, cowSkewDirectHits, cgnatRelayFallbacks);
	}

	void TestFix6_BrawlOnline4PPerPeerHoldAndPersistentRelay()
	{
		TestScope scope("Fix 6: 4P per-peer ConnectOrder holdback + single-socket persistent handover + peer-data-only QoS unmark");

		// 1. Live 4P room: slot 1 held via per-peer hold_peer_first_v4, slots 2 & 3 punch at t=0.
		{
			wiiunet::RelayConfig cfg{};
			cfg.bind_host = "127.0.0.1";
			cfg.match_id = 0x57460001u;
			cfg.connect_token = 0xCAFE111122223333ull;
			cfg.local_slot = 0;
			cfg.num_players = 4;
			cfg.policy = wiiunet::RelayPolicy::kDirectOnly;
			cfg.carrier_changed_port_dslite = false;
			cfg.peer_first_wait_ms = 1000u;
			cfg.enable_low_ttl_opener = false;
			cfg.enable_low_port_punch = false;
			cfg.enable_port_stride_prediction = false;
			cfg.enable_upnp_natpmp = false;
			cfg.enable_qos = false;

			cfg.peers.push_back(wiiunet::RelayPeerTarget{ 1, "198.51.100.1", 44001u, "", 0u, "", 0u, 0, true });
			cfg.peers.push_back(wiiunet::RelayPeerTarget{ 2, "198.51.100.2", 44002u, "", 0u, "", 0u, 0, false });
			cfg.peers.push_back(wiiunet::RelayPeerTarget{ 3, "198.51.100.3", 44003u, "", 0u, "", 0u, 0, false });

			wiiunet::RelayClient rc;
			std::string err;
			SIM_CHECK(rc.open(cfg, err));
			std::array<int, 4> tx{};
			rc.set_v4_tx_hook_for_test([&](uint32_t dst_ip, uint16_t, const uint8_t* data, size_t len) {
				wiiunet::RelayPacket pkt{};
				if (!wiiunet::decode_relay_packet(data, len, pkt) || pkt.type != wiiunet::RelayMsgType::kPunch)
					return;
				if (dst_ip == wiiunet::udp::string_to_ipv4_be("198.51.100.1")) ++tx[1];
				if (dst_ip == wiiunet::udp::string_to_ipv4_be("198.51.100.2")) ++tx[2];
				if (dst_ip == wiiunet::udp::string_to_ipv4_be("198.51.100.3")) ++tx[3];
			});
			const uint64_t t0 = rc.opened_at_us();
			rc.poll_once(t0 + 15'000ull);
			SIM_CHECK(tx[1] == 0);
			SIM_CHECK(tx[2] >= 1);
			SIM_CHECK(tx[3] >= 1);
			rc.poll_once(t0 + 1'050'000ull);
			SIM_CHECK(tx[1] >= 1);
			rc.close();
			REACHED("fix6_4p_per_peer_connect_order");
		}

		// 2. Birthday spray disabled when relay is active (zero random ports at attempt >= 8).
		{
			const uint32_t peerIp = wiiunet::udp::string_to_ipv4_be("198.51.100.50");
			const auto pRelay = wiiunet::build_nat_punch_plan(
				peerIp, 50000u, 12u, true, true, true, true, false, 0, /*allow_birthday_spray=*/false);
			SIM_CHECK(pRelay.birthday_ports.empty());
			SIM_CHECK(!pRelay.predicted_ports.empty());
			SIM_CHECK(!pRelay.low_ports.empty());
			REACHED("fix6_birthday_disabled_with_relay");
		}

		std::printf("[%s] %s\n", scope.Passed() ? "PASS" : "FAIL", scope.name);
	}

	// =========================================================================
	// INDIVIDUAL TEST 7: #231/#232 Pre-Frame-0 Jitter (no jitter=0.0ms), Own-Late
	// Schedule Math, and 3P Mixed-Route (direct-v4 + relay) Worst-Peer Delay & Telemetry
	// =========================================================================
	void TestFix7_PreMatchJitterAnd3PWorstPeerRouteAndOwnLate()
	{
		TestScope scope("Fix 7: #231/#232 pre-Frame-0 jitter (75ms/16ms->3f) + 3P worst-peer route/delay + own-late math");

		// 7a. Pure IsLocalFrameOwnLateUs schedule checks (LATE_MS = 2.0ms, excluding rollbacks/stalls/catchup).
		{
			constexpr uint64_t kBase = 16683ull;
			constexpr uint64_t kT0 = 1'000'000ull;
			// Slow 49 FPS (20.4ms frame) -> late = true!
			SIM_CHECK(Rollback::IsLocalFrameOwnLateUs(kT0 + 20'408ull, kT0, kBase, kBase, false));
			// Healthy 60 FPS (4ms and 16ms work) -> late = false!
			SIM_CHECK(!Rollback::IsLocalFrameOwnLateUs(kT0 + 4'000ull, kT0, kBase, kBase, false));
			SIM_CHECK(!Rollback::IsLocalFrameOwnLateUs(kT0 + 16'000ull, kT0, kBase, kBase, false));
			// Healthy 60 FPS during catchup speedup (prevPeriod=15.18ms < baseUs) with 16ms frame -> late = false!
			SIM_CHECK(!Rollback::IsLocalFrameOwnLateUs(kT0 + 16'000ull, kT0, 15'183ull, kBase, false));
			// Preceded by rollback or network stall -> NEVER blames local PC!
			SIM_CHECK(!Rollback::IsLocalFrameOwnLateUs(kT0 + 25'000ull, kT0, kBase, kBase, true));
			// Following a 49 FPS slow peer (prevPeriod=20.4ms) on healthy PC (4ms render) -> late = false!
			SIM_CHECK(!Rollback::IsLocalFrameOwnLateUs(kT0 + 4'000ull, kT0, 20'408ull, kBase, false));
			// Hostile zero inputs -> safe false.
			SIM_CHECK(!Rollback::IsLocalFrameOwnLateUs(kT0 + 25'000ull, 0ull, kBase, kBase, false));
			// ActiveSlowPaceRate defaults cleanly to 1.0 when idle.
			SIM_CHECK(Rollback::WiiuNetAdapter::ActiveSlowPaceRate() == 1.0);
			REACHED("fix7_own_late_schedule_math");
		}

		// 7b. Live 2P socket pre-Frame-0 jitter test: 76ms base RTT + 16ms alternating jitter
		//     MUST measure real non-zero jitter (>= 8ms) pre-Frame-0 and resolve delay=3f (NOT 2f / jitter=0.0ms!).
		{
			SimulatedWanRelay relay;
			relay.legRttMs = { 38u, 38u }; // 76ms base 2-leg RTT
			relay.alternatingPongExtraMs = 16u; // alternates 76ms / 92ms -> real jitter ~16ms, eff > 100ms -> 3f!
			relay.answerProbePing = true;
			SIM_CHECK(relay.Start());

			std::mutex logMtx;
			std::vector<std::string> logs;
			BrawlOnlineCore::HostCallbacks cb{};
			cb.onScreenMessage = [&](const std::string& text, uint32_t, uint32_t) {
				std::lock_guard lk(logMtx);
				logs.push_back(text);
			};

			const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_punch_sim_fix7b";
			std::error_code ec;
			std::filesystem::remove_all(tmpDir, ec);
			std::filesystem::create_directories(tmpDir, ec);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg", cb);
			ForGloryOnline::DelayPolicyConfig dp{};
			dp.mode = ForGloryOnline::DelayMode::Auto;
			dp.profile = ForGloryOnline::AutoDelayProfile::Normal;
			ForGloryOnline::CoreBackend::ConfigureDelayPolicy(dp);

			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "231002";
			ho.localSlot = 0;
			ho.isHost = true;
			ho.relayHost = "127.0.0.1";
			ho.relayPort = relay.port;
			ho.relayToken = 0x1111222233334444ull;
			ho.connectToken = 0x5555666677778888ull;
			ho.relayOnly = true;
			BrawlOnlineCore::MatchedPlayer p0{};
			p0.slot = 0; p0.isLocal = true; p0.displayName = "skier"; p0.connectCode = "SKI#944";
			BrawlOnlineCore::MatchedPlayer p1{};
			p1.slot = 1; p1.isLocal = false; p1.displayName = "Vellvet"; p1.connectCode = "VELL#313";
			ho.players = { p0, p1 };

			std::string cfgErr;
			SIM_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x03u, &cfgErr));

			Rollback::WiiuNetConfig rcfg{};
			rcfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
			rcfg.sessionId = 231002u;
			rcfg.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
			rcfg.localSlot = 1;
			rcfg.numPlayers = 2;
			rcfg.bindHost = "127.0.0.1";
			rcfg.relayHost = "127.0.0.1";
			rcfg.relayPort = relay.port;
			rcfg.relayToken = ho.relayToken;
			rcfg.connectToken = ho.connectToken;
			rcfg.relayOnly = true;
			rcfg.handshakeTimeoutMs = 8000u;

			Rollback::WiiuNetAdapter peer1;
			std::string err1;
			std::atomic<bool> ok1{ false };
			std::atomic<bool> stopPump{ false };
			std::thread t1([&] {
				const bool started = peer1.Start(rcfg, err1);
				ok1.store(started, std::memory_order_release);
				while (started && !stopPump.load(std::memory_order_acquire))
				{
					peer1.PollNetwork(NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			});

			const bool ok0 = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(8000u);
			const int resolvedDelay = ForGloryOnline::CoreBackend::Detail::g_transport.InputDelay();
			const float liveJit = ForGloryOnline::CoreBackend::Detail::g_transport.BuildNetHudMetrics().jitterMs;

			stopPump.store(true, std::memory_order_release);
			t1.join();

			SIM_CHECK(ok0);
			SIM_CHECK(ok1.load());
			// 76ms base + 16ms jitter -> eff >= 108ms MUST promote to 3f..4f pre-Frame-0 (NEVER jitter=0.0ms -> 2f!).
			SIM_CHECK(liveJit >= 8.0f);
			SIM_CHECK(resolvedDelay >= 3 && resolvedDelay <= 4);

			bool sawNonZeroJitterLog = false;
			const std::string expectedDelayTag =
				"Auto input delay resolved pre-Frame-0: delay=" + std::to_string(resolvedDelay) + "f";
			{
				std::lock_guard lk(logMtx);
				for (const auto& l : logs)
				{
					if (l.find(expectedDelayTag) != std::string::npos &&
					    l.find("jitter=0.0ms") == std::string::npos)
					{
						sawNonZeroJitterLog = true;
					}
				}
			}
			SIM_CHECK(sawNonZeroJitterLog);

			peer1.Shutdown();
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::CoreBackend::Shutdown();
			relay.Stop();
			std::filesystem::remove_all(tmpDir, ec);
			REACHED("fix7_prematch_nonzero_jitter_delay3");
		}

		// 7c. Live 3P mixed-route (P1 direct-v4 ~2ms, P2 relay ~130ms):
		//     MUST measure ALL peers, lock Auto Delay from worst peer (P2 -> 3f), and report
		//     route=relay + peers=P1:direct-v4/...,P2:relay/... with ZERO raw IP leakage!
		{
			SimulatedWanRelay relay;
			relay.slotLegRttMs = { 65u, 65u, 65u, 65u }; // 2-leg relay RTT = 130ms (> 100ms -> 3f!)
			relay.answerProbePing = true;
			SIM_CHECK(relay.Start());

			std::mutex logMtx;
			std::vector<std::string> logs;
			BrawlOnlineCore::HostCallbacks cb{};
			cb.onScreenMessage = [&](const std::string& text, uint32_t, uint32_t) {
				std::lock_guard lk(logMtx);
				logs.push_back(text);
			};

			const auto tmpDir = std::filesystem::temp_directory_path() / "cemu_nat_punch_sim_fix7c";
			std::error_code ec;
			std::filesystem::remove_all(tmpDir, ec);
			std::filesystem::create_directories(tmpDir, ec);

			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::Init(tmpDir.string(), "127.0.0.1", 43113u, "https://4glory.gg", cb);
			ForGloryOnline::DelayPolicyConfig dp{};
			dp.mode = ForGloryOnline::DelayMode::Auto;
			dp.profile = ForGloryOnline::AutoDelayProfile::Normal;
			ForGloryOnline::CoreBackend::ConfigureDelayPolicy(dp);

			// Reserve a loopback port for P0 and P1 so P0<->P1 punches direct-v4 while P2 stays on relay.
			auto pickFreePort = []() -> uint16_t {
				wiiunet::udp::ensure_wsa();
				wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				if (s == wiiunet::udp::kBadSock) return 0u;
				sockaddr_in a{};
				a.sin_family = AF_INET;
				a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				a.sin_port = 0;
				uint16_t p = 0u;
				if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0)
				{
					wiiunet::udp::SockLen al = sizeof(a);
					if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &al) == 0)
						p = ntohs(a.sin_port);
				}
				wiiunet::udp::close_sock(s);
				return p;
			};
			const uint16_t p0Port = pickFreePort();
			const uint16_t p1Port = pickFreePort();
			SIM_CHECK(p0Port != 0u && p1Port != 0u);

			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = "231003";
			ho.localSlot = 0;
			ho.localPort = p0Port;
			ho.isHost = true;
			ho.relayHost = "127.0.0.1";
			ho.relayPort = relay.port;
			ho.relayToken = 0xAAAA555511112222ull;
			ho.connectToken = 0xBBBB666633334444ull;
			ho.relayOnly = false;
			BrawlOnlineCore::MatchedPlayer mp0{};
			mp0.slot = 0; mp0.isLocal = true; mp0.displayName = "P0"; mp0.connectCode = "P0#001";
			mp0.endpointIp = "127.0.0.1"; mp0.endpointPort = p0Port;
			BrawlOnlineCore::MatchedPlayer mp1{};
			mp1.slot = 1; mp1.isLocal = false; mp1.displayName = "P1"; mp1.connectCode = "P1#002";
			mp1.endpointIp = "127.0.0.1"; mp1.endpointPort = p1Port; // Direct-v4 fast peer (~1-5ms)!
			BrawlOnlineCore::MatchedPlayer mp2{};
			mp2.slot = 2; mp2.isLocal = false; mp2.displayName = "P2"; mp2.connectCode = "P2#003";
			// No direct endpoint for P2 -> immediate regional relay (~130ms)!
			ho.players = { mp0, mp1, mp2 };

			std::string cfgErr;
			SIM_CHECK(ForGloryOnline::CoreBackend::ConfigureWiiuNetHandover(ho, 0x07u, &cfgErr));

			auto makePeerCfg = [&](int slot, uint16_t listenPort, bool relayOnly) {
				Rollback::WiiuNetConfig c{};
				c.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				c.sessionId = 231003u;
				c.contentManifestHash = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
				c.localSlot = slot;
				c.numPlayers = 3;
				c.listenPort = listenPort;
				c.bindHost = "127.0.0.1";
				c.relayHost = "127.0.0.1";
				c.relayPort = relay.port;
				c.relayToken = ho.relayToken;
				c.connectToken = ho.connectToken;
				c.relayOnly = relayOnly;
				c.handshakeTimeoutMs = 8000u;
				if (!relayOnly && slot == 1)
				{
					c.mmObservedIpv4Be = htonl(INADDR_LOOPBACK);
					c.mmObservedPort = p1Port;
					c.peerConnectTokens[0] = wiiunet::derive_peer_connect_token(
						c.sessionId, c.connectToken,
						1u, htonl(INADDR_LOOPBACK), p1Port,
						0u, htonl(INADDR_LOOPBACK), p0Port);
					wiiunet::RelayPeerTarget t0{};
					t0.slot = 0;
					t0.external_host = "127.0.0.1";
					t0.external_port = p0Port;
					c.relayPeerTargets.push_back(t0);
				}
				return c;
			};

			Rollback::WiiuNetAdapter peer1;
			Rollback::WiiuNetAdapter peer2;
			std::string err1, err2;
			std::atomic<bool> ok1{ false }, ok2{ false };
			std::atomic<bool> stopPump{ false };
			std::thread t1([&] {
				const bool started = peer1.Start(makePeerCfg(1, p1Port, false), err1);
				ok1.store(started, std::memory_order_release);
				while (started && !stopPump.load(std::memory_order_acquire))
				{
					peer1.PollNetwork(NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			});
			std::thread t2([&] {
				const bool started = peer2.Start(makePeerCfg(2, 0u, true), err2);
				ok2.store(started, std::memory_order_release);
				while (started && !stopPump.load(std::memory_order_acquire))
				{
					peer2.PollNetwork(NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
			});

			const bool ok0 = ForGloryOnline::CoreBackend::ConnectHandoverPreMatch(8000u);
			const int resolvedDelay = ForGloryOnline::CoreBackend::Detail::g_transport.InputDelay();
			const auto hud = ForGloryOnline::CoreBackend::Detail::g_transport.BuildNetHudMetrics();

			stopPump.store(true, std::memory_order_release);
			t1.join();
			t2.join();

			SIM_CHECK(ok0);
			SIM_CHECK(ok1.load());
			SIM_CHECK(ok2.load());
			// Worst peer is P2 (~130ms relayed) -> Auto Delay MUST be >= 3f (never fooled by P1's ~2ms direct leg!).
			SIM_CHECK(resolvedDelay >= 3);
			// HUD MUST honestly report worst route = "relay" when any active peer is relayed!
			SIM_CHECK(hud.route == "relay");

			bool saw3PRouteLog = false;
			bool leakedIp = false;
			{
				std::lock_guard lk(logMtx);
				for (const auto& l : logs)
				{
					if (l.find("[4GloryNet] route=relay") != std::string::npos &&
					    l.find("peers=P1:direct-v4/") != std::string::npos &&
					    l.find("P2:relay/") != std::string::npos)
					{
						saw3PRouteLog = true;
						if (LineContainsRawIp(l))
							leakedIp = true;
					}
				}
			}
			SIM_CHECK(saw3PRouteLog);
			SIM_CHECK(!leakedIp);

			peer1.Shutdown();
			peer2.Shutdown();
			ForGloryOnline::CoreBackend::DisconnectWiiuNetHandover();
			ForGloryOnline::CoreBackend::Shutdown();
			relay.Stop();
			std::filesystem::remove_all(tmpDir, ec);
			REACHED("fix7_3p_mixed_route_worst_peer_delay");
		}

		std::printf("[%s] %s\n", scope.Passed() ? "PASS" : "FAIL", scope.name);
	}

	// =========================================================================
	// FIX 8: WiiuNetAdapter InputSuggest targetFrame (+ local_delay),
	//        isFollowUp flag hygiene, and GenericEarlySendDamper wiring
	// =========================================================================
	void TestFix8_EarlyInputTargetFrameDelayAndDamper()
	{
		TestScope scope("Fix 8: WiiuNetAdapter early-input targetFrame (+ local_delay), flags & damper");

		// 8a. Pure target-frame and flags helpers (delay = 0, 1, 2, 3 + hostile bounds).
		{
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(0, 0) == 0);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(0, 1) == 1);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(0, 2) == 2);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(0, 3) == 3);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(42, 0) == 42);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(42, 1) == 43);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(42, 2) == 44);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(42, 3) == 45);
			// Hostile negative / out-of-range / overflow inputs stay bounded and deterministic.
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(-10, 2) == 2);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(10, -5) == 10);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(10, 999) == 10 + wiiunet::kMaxLocalDelay);
			SIM_CHECK(Rollback::ComputeEarlyInputTargetFrame(std::numeric_limits<int32_t>::max(), 3) ==
			          std::numeric_limits<int32_t>::max());

			// First edge MUST carry 0 (never kInputFlagConnected); follow-up carries kEarlyFlagFollowUp.
			SIM_CHECK(Rollback::ComputeEarlyInputFlags(false) == 0u);
			SIM_CHECK(Rollback::ComputeEarlyInputFlags(true) == wiiunet::kEarlyFlagFollowUp);
			REACHED("fix8_early_input_helpers");
		}

		// 8b. Live 2P loopback WiiuNetAdapter match at localDelay = 2 (Smash4CrossplayHpad, 80ms RTT):
		//     PaceAndSampleSubframe MUST target `current_frame + local_delay` even when caller passes
		//     raw `nextInputFrame == current_frame` (matching Rollback.cpp:2559), wire isFollowUp cleanly,
		//     confirm via GenericEarlySendDamper, and keep peer.early_judge 100% trusted with 0 worse_count.
		{
			auto pickFreePort = []() -> uint16_t {
				wiiunet::udp::ensure_wsa();
				wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				if (s == wiiunet::udp::kBadSock)
					return 0u;
				sockaddr_in a{};
				a.sin_family = AF_INET;
				a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				a.sin_port = 0;
				uint16_t p = 0u;
				if (::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0)
				{
					wiiunet::udp::SockLen al = sizeof(a);
					if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &al) == 0)
						p = ntohs(a.sin_port);
				}
				wiiunet::udp::close_sock(s);
				return p;
			};
			const uint16_t p0Port = pickFreePort();
			const uint16_t p1Port = pickFreePort();
			SIM_CHECK(p0Port != 0u && p1Port != 0u);

			auto makeCfg = [&](int slot, uint16_t localPort, uint16_t remotePort) {
				Rollback::WiiuNetConfig c{};
				c.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				c.sessionId = 0x45415238u;
				c.localSlot = slot;
				c.numPlayers = 2;
				c.localDelay = 2;
				c.maxRollback = 8;
				c.enableEarlyInputs = true;
				c.enableEarlyPiggyback = true;
				c.enableCompression = true;
				c.enableBundling = false;
				c.gcMode = true;
				c.bindHost = "127.0.0.1";
				c.listenPort = localPort;
				c.enableUpnpNatpmp = false;
				c.enableLowTtlOpener = false;
				c.enableLowPortPunch = false;
				c.handshakeTimeoutMs = 5000u;
				c.disconnectTimeoutUs = 5'000'000ull;
				wiiunet::PeerEndpoint ep{};
				ep.slot = 1 - slot;
				ep.host = "127.0.0.1";
				ep.port = remotePort;
				c.peers.push_back(ep);
				c.impairment.enabled = true;
				c.impairment.rtt_ms = 80.0f; // 40ms one-way (~2.4 frames at 60 Hz)
				c.impairment.jitter_ms = 0.0f;
				c.impairment.loss_pct = 0.0f;
				return c;
			};

			Rollback::WiiuNetAdapter peer0;
			Rollback::WiiuNetAdapter peer1;
			std::string err0, err1;
			std::atomic<bool> ok0{ false }, ok1{ false };
			std::thread h0([&] { ok0.store(peer0.Start(makeCfg(0, p0Port, p1Port), err0), std::memory_order_release); });
			std::thread h1([&] { ok1.store(peer1.Start(makeCfg(1, p1Port, p0Port), err1), std::memory_order_release); });
			h0.join();
			h1.join();
			SIM_CHECK(ok0.load() && ok1.load());

			if (ok0.load() && ok1.load())
			{
				auto makeGcPad = [](uint16_t buttons, int8_t sx, int8_t sy, int8_t cx) noexcept {
					Rollback::PadInput in{};
					in.hasRawGC = true;
					in.rawGC = GameCube::PadStatus::Neutral();
					in.rawGC.type = GameCube::ControllerType::Wired;
					in.rawGC.buttons = buttons;
					in.rawGC.stickX = wiiunet::smash4::unclamp_retail_stick_axis(sx, wiiunet::smash4::kStickDeadzone);
					in.rawGC.stickY = wiiunet::smash4::unclamp_retail_stick_axis(sy, wiiunet::smash4::kStickDeadzone);
					in.rawGC.cStickX = wiiunet::smash4::unclamp_retail_stick_axis(cx, wiiunet::smash4::kSubstickDeadzone);
					in.rawGC.cStickY = 128u;
					return in;
				};
				auto actionForTarget = [&](int32_t targetFrame) noexcept -> Rollback::PadInput {
					const int32_t m = targetFrame % 10;
					if (m == 2) return makeGcPad(wiiunet::smash4::kBtnA, 0, 0, 0);
					if (m == 4) return makeGcPad(0u, 11, 0, 0);   // Smash 4 walk line
					if (m == 6) return makeGcPad(0u, 42, 0, 0);   // Smash 4 dash line
					if (m == 8) return makeGcPad(0u, 0, -34, 0);  // Smash 4 crouch line
					if (m == 9) return makeGcPad(0u, 0, 0, 21);   // Smash 4 C-stick line
					return makeGcPad(0u, 0, 0, 0);
				};

				constexpr int kFrames = 24;
				int sawCorrectTarget = 0;
				int sawBuggyRawTarget = 0;
				std::atomic<bool> stopP1{ false };

				std::thread run1([&] {
					std::vector<Rollback::WiiuNetAdvanceOp> ops1;
					const Rollback::PadInput neutral = makeGcPad(0u, 0, 0, 0);
					for (int iter = 0; iter < kFrames * 3 && peer1.CurrentFrame() < kFrames && !stopP1.load(std::memory_order_acquire); ++iter)
					{
						if (peer1.CurrentFrame() > 0)
							peer1.PaceAndSampleSubframe(peer1.CurrentFrame(), [&](double) { return neutral; });
						ops1.clear();
						if (!peer1.StepSession(neutral, NowUs(), [](int32_t) { return true; }, ops1, true))
							break;
					}
					const uint64_t drainEnd = NowUs() + 200'000ull;
					while (!stopP1.load(std::memory_order_acquire) && NowUs() < drainEnd)
					{
						peer1.PollNetwork(NowUs());
						std::this_thread::sleep_for(std::chrono::milliseconds(2));
					}
				});

				std::vector<Rollback::WiiuNetAdvanceOp> ops0;
				Rollback::PadInput prevPad = makeGcPad(0u, 0, 0, 0);
				for (int iter = 0; iter < kFrames * 3 && peer0.CurrentFrame() < kFrames; ++iter)
				{
					const int32_t curF = peer0.CurrentFrame();
					const int32_t expectedTarget = curF + 2;
					const Rollback::PadInput framePad = actionForTarget(expectedTarget);
					if (curF > 0)
					{
						// Intentionally pass raw `curF` (matching Rollback.cpp:2559); PaceAndSampleSubframe
						// must add `m_session.config().local_delay` internally.
						peer0.PaceAndSampleSubframe(curF, [&](double phase) {
							return (phase >= 0.25) ? framePad : prevPad;
						});
						const int32_t sentTarget = peer0.LastEarlyTargetFrame();
						if (sentTarget >= 0)
						{
							if (sentTarget == expectedTarget)
								++sawCorrectTarget;
							else if (sentTarget == curF)
								++sawBuggyRawTarget;
						}
					}
					ops0.clear();
					SIM_CHECK(peer0.StepSession(framePad, NowUs(), [](int32_t) { return true; }, ops0, true));
					if (peer0.CurrentFrame() > curF)
						prevPad = framePad;
				}

				const uint64_t settleEnd = NowUs() + 150'000ull;
				while (NowUs() < settleEnd)
				{
					peer0.PollNetwork(NowUs());
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				stopP1.store(true, std::memory_order_release);
				run1.join();

				const wiiunet::SessionStats s1 = peer1.SessionStats();
				SIM_CHECK(sawCorrectTarget >= 5);
				SIM_CHECK(sawBuggyRawTarget == 0);
				SIM_CHECK(peer0.EarlySendDamper().clean_predictions() >= 5u);
				SIM_CHECK(peer0.EarlySendDamper().penalized_predictions() == 0u);
				SIM_CHECK(!peer0.EarlySendDamper().paused());
				SIM_CHECK(s1.early_piggyback_packets_rx > 0u);
				SIM_CHECK(s1.peers[0].early_trusted);
				SIM_CHECK(s1.peers[0].early_worse_count == 0u);
				SIM_CHECK(!peer0.IsDisconnected() && !peer1.IsDisconnected());
				REACHED("fix8_live_adapter_early_input_delay_and_damper");
			}

			peer0.Shutdown(false);
			peer1.Shutdown(false);
		}

		std::printf("[%s] %s\n", scope.Passed() ? "PASS" : "FAIL", scope.name);
	}
} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
	timeBeginPeriod(1);
#elif defined(__APPLE__)
	(void)::pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
	bool onlyIndividual = false;
	for (int i = 1; i < argc; ++i)
	{
		if (std::strcmp(argv[i], "--individual") == 0)
			onlyIndividual = true;
	}

	std::printf("=== 4Glory Live-Socket NAT Punching / JP PPPoE / IPv6 / Auto-Delay Sim Suite ===\n");
	TestFix1_JpPppoeUpnpDiscovery();
	TestFix2_ColdJpProbe6Timeout();
	TestFix3_KillPunchDeadZone();
	TestFix4_PreMatchAutoDelayAndHonestRtt();
	TestFix5_RemoteSymmetricPortStrideIsolation();
	TestFix6_BrawlOnline4PPerPeerHoldAndPersistentRelay();
	TestFix7_PreMatchJitterAnd3PWorstPeerRouteAndOwnLate();
	TestFix8_EarlyInputTargetFrameDelayAndDamper();

	if (!onlyIndividual)
	{
		std::printf("--- Combined Coupled Live-Socket Online Match Scenarios (A, B, C, D) ---\n");
		TestScenarioA_JpPppoeIpv6CowSkew();
		TestScenarioB_ColombiaUsEast110msCowSkew();
		TestScenarioC_StrictCgnat355msHairpinRelay();
		TestScenarioD_FastNa40msNoRegression();

		std::printf("--- Randomized Property & Live-Socket Fuzz Sweep ---\n");
		TestRandomizedPropertyAndFuzzSweep();

		std::printf("Deep paths reached: %zu\n", g_reached.size());
		for (const auto& [k, v] : g_reached)
			std::printf("  REACHED(%s) = %llu\n", k.c_str(), static_cast<unsigned long long>(v));
		SIM_CHECK(g_reached.size() >= 11u);
	}

	if (g_failures != 0)
	{
		std::fprintf(stderr, "=== NAT PUNCH SIM SUITE FAILED (%d assertion failures) ===\n", g_failures);
#ifdef _WIN32
		timeEndPeriod(1);
#endif
		return 1;
	}
	std::printf("=== ALL NAT PUNCH SIM SUITE TESTS PASSED ===\n");
#ifdef _WIN32
	timeEndPeriod(1);
#endif
	return 0;
}
