#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"

#include <filesystem>
namespace fs = std::filesystem;

#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Rollback/RollbackNet.h"

#include "smash4_online/host.h"
#include "smash4_online/matchmaking_client.h"
#include "smash4_online/persistence.h"
#include "smash4_online/replay_format.h"
#include "smash4_online/wave1_policy.h"
#include "wiiunet/udp_socket.h"

#include <picojson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace ForGloryOnline::CoreBackend
{
	namespace
	{
		constexpr const char* kDefaultMmHost = "mm.4glory.gg";
		constexpr uint16_t kDefaultMmPort = 43113u;
		constexpr const char* kDefaultAccountsUrl = "https://4glory.gg";
		constexpr const char* kDefaultRegion = "us-east";

		std::atomic<bool> g_active{ false };
		std::mutex g_mtx;
		std::mutex g_cbMtx;
		bool g_initialized = false;
		BrawlOnlineCore::HostCallbacks g_callbacks{};

		std::filesystem::path g_onlineDir;
		std::string g_mmHost = kDefaultMmHost;
		uint16_t g_mmPort = kDefaultMmPort;
		bool g_mmHostExplicit = false;
		bool g_mmPortExplicit = false;
		std::string g_accountsUrl = kDefaultAccountsUrl;
		std::string g_region = kDefaultRegion;
		std::string g_relayHostOverride;
		uint16_t g_relayPortOverride = 0u;
		uint16_t g_maxPingMs = 120u;
		bool g_relayOnly = false;
		std::array<uint8_t, 32> g_activeManifestSha256{};
		std::string g_currentScene = "Boot";
		uint8_t g_roomScreen = 1u; // 1=Menus, 2=OnlineCss, 3=Room, 4=Searching/Busy, 5=Match

		// ---- Helpers ----
		const char* LookupEnv4Glory(const char* suffix) noexcept
		{
			if (!suffix || !suffix[0])
				return nullptr;
			std::string k1 = std::string("FORGLORY_") + suffix;
			if (const char* v = std::getenv(k1.c_str()); v && v[0])
				return v;
			std::string k2 = std::string("SM4SHNET_") + suffix;
			if (const char* v = std::getenv(k2.c_str()); v && v[0])
				return v;
			return nullptr;
		}

		bool ParseEnvBool4Glory(const char* suffix, bool defVal) noexcept
		{
			bool parsed = defVal;
			if (smash4_online::parse_bool_flag(LookupEnv4Glory(suffix), parsed))
				return parsed;
			return defVal;
		}

		std::string TrimAscii(std::string_view raw)
		{
			return detail::TrimAsciiCopy(raw);
		}

		std::string ToLowerAscii(std::string_view raw)
		{
			return detail::TrimLowerAscii(raw);
		}

		bool ParseHostPort(std::string_view raw, std::string& outHost, uint16_t& outPort, uint16_t defaultPort)
		{
			std::string s = TrimAscii(raw);
			if (s.empty())
				return false;
			if (s.rfind("udp://", 0) == 0 || s.rfind("tcp://", 0) == 0)
				s.erase(0, 6);
			if (s.empty())
				return false;
			if (s.front() == '[')
			{
				const size_t close = s.find(']');
				if (close == std::string::npos || close <= 1u)
					return false;
				outHost = s.substr(1u, close - 1u);
				outPort = defaultPort;
				if (close + 1u < s.size() && s[close + 1u] == ':')
				{
					const unsigned long p = std::strtoul(s.c_str() + close + 2u, nullptr, 10);
					if (p == 0ul || p > 65535ul)
						return false;
					outPort = static_cast<uint16_t>(p);
				}
				return true;
			}
			const size_t colon = s.rfind(':');
			if (colon != std::string::npos && s.find(':') == colon)
			{
				outHost = s.substr(0u, colon);
				const unsigned long p = std::strtoul(s.c_str() + colon + 1u, nullptr, 10);
				if (outHost.empty() || p == 0ul || p > 65535ul)
					return false;
				outPort = static_cast<uint16_t>(p);
				return true;
			}
			outHost = s;
			outPort = defaultPort;
			return !outHost.empty();
		}

		bool ParseHexSha256(std::string_view hex, std::array<uint8_t, 32>& out) noexcept
		{
			if (hex.size() != 64u)
				return false;
			auto nibble = [](char c) -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
				if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
				return -1;
			};
			for (size_t i = 0; i < 32u; ++i)
			{
				const int hi = nibble(hex[i * 2u]);
				const int lo = nibble(hex[i * 2u + 1u]);
				if (hi < 0 || lo < 0)
					return false;
				out[i] = static_cast<uint8_t>((hi << 4) | lo);
			}
			return true;
		}

		uint64_t MonotonicNowMs() noexcept
		{
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		uint64_t UnixNowMs() noexcept
		{
			return static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::system_clock::now().time_since_epoch()).count());
		}

		std::string FormatUtcIso8601Now()
		{
			const auto now = std::chrono::system_clock::now();
			const std::time_t tt = std::chrono::system_clock::to_time_t(now);
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
			std::tm tmUtc{};
#if defined(_WIN32)
			gmtime_s(&tmUtc, &tt);
#else
			gmtime_r(&tt, &tmUtc);
#endif
			char buf[40]{};
			std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
				tmUtc.tm_year + 1900, tmUtc.tm_mon + 1, tmUtc.tm_mday,
				tmUtc.tm_hour, tmUtc.tm_min, tmUtc.tm_sec,
				static_cast<long long>(ms < 0 ? 0 : ms));
			return std::string(buf);
		}

		uint16_t MapVpadButtonsToSmash4Hpad(uint32_t vpadBits) noexcept
		{
			uint16_t h = 0u;
			if (vpadBits & 0x8000u) h |= wiiunet::smash4::kBtnA;
			if (vpadBits & 0x4000u) h |= wiiunet::smash4::kBtnB;
			if (vpadBits & 0x2000u) h |= wiiunet::smash4::kBtnX;
			if (vpadBits & 0x1000u) h |= wiiunet::smash4::kBtnY;
			if (vpadBits & 0x0800u) h |= wiiunet::smash4::kBtnLeft;
			if (vpadBits & 0x0400u) h |= wiiunet::smash4::kBtnRight;
			if (vpadBits & 0x0200u) h |= wiiunet::smash4::kBtnUp;
			if (vpadBits & 0x0100u) h |= wiiunet::smash4::kBtnDown;
			if (vpadBits & 0x0008u) h |= wiiunet::smash4::kBtnStart;
			if (vpadBits & 0x00C0u) h |= wiiunet::smash4::kBtnZ;
			if (vpadBits & 0x0010u) h |= wiiunet::smash4::kBtnR;
			if (vpadBits & 0x0020u) h |= wiiunet::smash4::kBtnL;
			return h;
		}

		std::string BytesToHexLower(const uint8_t* data, size_t n)
		{
			static constexpr char kHex[] = "0123456789abcdef";
			std::string s;
			s.resize(n * 2u);
			for (size_t i = 0; i < n; ++i)
			{
				s[i * 2u] = kHex[(data[i] >> 4) & 0xFu];
				s[i * 2u + 1u] = kHex[data[i] & 0xFu];
			}
			return s;
		}

		void HexToBytesLoose(const std::string& hex, uint8_t* out, size_t maxBytes) noexcept
		{
			auto nib = [](char c) -> uint8_t {
				if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
				if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
				if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
				return 0u;
			};
			for (size_t i = 0; i < maxBytes && i * 2u + 1u < hex.size(); ++i)
				out[i] = static_cast<uint8_t>((nib(hex[i * 2u]) << 4) | nib(hex[i * 2u + 1u]));
		}

		uint64_t GenerateClientId(std::string_view uid, std::string_view tag) noexcept
		{
			uint64_t h = 14695981039346656037ull;
			auto mix = [&](uint8_t b) {
				h ^= static_cast<uint64_t>(b);
				h *= 1099511628211ull;
			};
			for (char c : uid) mix(static_cast<uint8_t>(c));
			for (char c : tag) mix(static_cast<uint8_t>(c));
			const uint64_t t = static_cast<uint64_t>(
				std::chrono::steady_clock::now().time_since_epoch().count());
			const uint64_t pid =
#if defined(_WIN32)
				static_cast<uint64_t>(::_getpid());
#else
				static_cast<uint64_t>(::getpid());
#endif
			const uint64_t x = t ^ (pid << 17);
			for (int i = 0; i < 8; ++i)
				mix(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
			return (h == 0ull) ? 1ull : h;
		}

		void EmitLog(const std::string& msg)
		{
			BrawlOnlineCore::HostCallbacks cb;
			{
				std::lock_guard lk(g_cbMtx);
				cb = g_callbacks;
			}
			if (cb.onScreenMessage)
				cb.onScreenMessage(msg, 3000u, 0xFFFFFFFFu);
		}

		bool ParseQueueModeFromName(std::string_view raw, smash4_online::MatchQueueMode& outMode, uint8_t& outMaxPlayers) noexcept
		{
			const std::string s = ToLowerAscii(raw);
			if (s == "unranked" || s == "unranked_1v1" || s == "for_glory_1v1" || s == "1v1")
			{
				outMode = smash4_online::MatchQueueMode::kForGlory1v1;
				outMaxPlayers = 2u;
				return true;
			}
			if (s == "ranked" || s == "ranked_1v1")
			{
				outMode = smash4_online::MatchQueueMode::kRanked1v1;
				outMaxPlayers = 2u;
				return true;
			}
			if (s == "twos" || s == "2v2" || s == "unranked_2v2" || s == "for_glory_team" || s == "teams")
			{
				outMode = smash4_online::MatchQueueMode::kForGloryTeam;
				outMaxPlayers = 4u;
				return true;
			}
			if (s == "for_glory_smash" || s == "unranked_ffa" || s == "ffa")
			{
				outMode = smash4_online::MatchQueueMode::kForGlorySmash;
				outMaxPlayers = 4u;
				return true;
			}
			if (s == "for_fun_smash" || s == "casual_ffa")
			{
				outMode = smash4_online::MatchQueueMode::kForFunSmash;
				outMaxPlayers = 4u;
				return true;
			}
			if (s == "for_fun_team" || s == "casual_2v2")
			{
				outMode = smash4_online::MatchQueueMode::kForFunTeam;
				outMaxPlayers = 4u;
				return true;
			}
			if (s == "direct")
			{
				outMode = smash4_online::MatchQueueMode::kDirect;
				outMaxPlayers = 2u;
				return true;
			}
			return false;
		}

		smash4_online::MatchQueueMode SearchModeToQueueMode(BrawlOnlineCore::SearchMode mode, uint8_t& outMaxPlayers) noexcept
		{
			switch (mode)
			{
			case BrawlOnlineCore::SearchMode::Ranked:
				outMaxPlayers = 2u;
				return smash4_online::MatchQueueMode::kRanked1v1;
			case BrawlOnlineCore::SearchMode::Direct:
				outMaxPlayers = 2u;
				return smash4_online::MatchQueueMode::kDirect;
			case BrawlOnlineCore::SearchMode::Twos:
			case BrawlOnlineCore::SearchMode::Teams:
			case BrawlOnlineCore::SearchMode::Party:
				outMaxPlayers = 4u;
				return smash4_online::MatchQueueMode::kForGloryTeam;
			case BrawlOnlineCore::SearchMode::Unranked:
			default:
				outMaxPlayers = 2u;
				return smash4_online::MatchQueueMode::kForGlory1v1;
			}
		}

		BrawlOnlineCore::SearchMode QueueModeToSearchMode(smash4_online::MatchQueueMode mode) noexcept
		{
			switch (mode)
			{
			case smash4_online::MatchQueueMode::kRanked1v1:
				return BrawlOnlineCore::SearchMode::Ranked;
			case smash4_online::MatchQueueMode::kDirect:
				return BrawlOnlineCore::SearchMode::Direct;
			case smash4_online::MatchQueueMode::kForGloryTeam:
			case smash4_online::MatchQueueMode::kForFunTeam:
				return BrawlOnlineCore::SearchMode::Twos;
			case smash4_online::MatchQueueMode::kWithFriends:
				return BrawlOnlineCore::SearchMode::Teams;
			case smash4_online::MatchQueueMode::kForGlory1v1:
			default:
				return BrawlOnlineCore::SearchMode::Unranked;
			}
		}

		// ---- Non-blocking UDP socket for SM4M matchmaking ----
		class MmUdpSocket
		{
		public:
			MmUdpSocket() = default;
			~MmUdpSocket() { Close(); }

			bool ConfigureEndpoint(const std::string& host, uint16_t port)
			{
				if (host.empty() || port == 0u)
					return false;
				if (m_host == host && m_port == port && m_sock != wiiunet::udp::kBadSock && m_peerResolved)
					return true;
				Close();
				m_host = host;
				m_port = port;
				return true;
			}

			bool EnsureOpen()
			{
				if (m_sock != wiiunet::udp::kBadSock && m_peerResolved)
					return true;
				if (m_host.empty() || m_port == 0u)
					return false;

				wiiunet::udp::ensure_wsa();
				std::string unbracketed = m_host;
				if (unbracketed.size() >= 2u && unbracketed.front() == '[' && unbracketed.back() == ']')
					unbracketed = unbracketed.substr(1u, unbracketed.size() - 2u);

				std::memset(&m_peerAddr, 0, sizeof(m_peerAddr));
				m_peerAddrLen = 0;
				m_peerResolved = false;

				sockaddr_in sin4{};
				sin4.sin_family = AF_INET;
				sin4.sin_port = htons(m_port);
				if (::inet_pton(AF_INET, unbracketed.c_str(), &sin4.sin_addr) == 1)
				{
					std::memcpy(&m_peerAddr, &sin4, sizeof(sin4));
					m_peerAddrLen = static_cast<wiiunet::udp::SockLen>(sizeof(sin4));
					m_family = AF_INET;
					m_peerResolved = true;
				}
				else
				{
					sockaddr_in6 sin6{};
					sin6.sin6_family = AF_INET6;
					sin6.sin6_port = htons(m_port);
					if (::inet_pton(AF_INET6, unbracketed.c_str(), &sin6.sin6_addr) == 1)
					{
						std::memcpy(&m_peerAddr, &sin6, sizeof(sin6));
						m_peerAddrLen = static_cast<wiiunet::udp::SockLen>(sizeof(sin6));
						m_family = AF_INET6;
						m_peerResolved = true;
					}
					else
					{
						addrinfo hints{};
						hints.ai_family = AF_UNSPEC;
						hints.ai_socktype = SOCK_DGRAM;
						hints.ai_protocol = IPPROTO_UDP;
						char portBuf[16]{};
						std::snprintf(portBuf, sizeof(portBuf), "%u", static_cast<unsigned>(m_port));
						addrinfo* res = nullptr;
						if (::getaddrinfo(unbracketed.c_str(), portBuf, &hints, &res) == 0 && res)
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
							if (chosen->ai_addrlen <= sizeof(m_peerAddr))
							{
								std::memcpy(&m_peerAddr, chosen->ai_addr, chosen->ai_addrlen);
								m_peerAddrLen = static_cast<wiiunet::udp::SockLen>(chosen->ai_addrlen);
								m_family = chosen->ai_family;
								m_peerResolved = true;
							}
							::freeaddrinfo(res);
						}
					}
				}

				if (!m_peerResolved)
					return false;

				m_sock = ::socket(m_family, SOCK_DGRAM, IPPROTO_UDP);
				if (m_sock == wiiunet::udp::kBadSock)
				{
					m_peerResolved = false;
					return false;
				}
				wiiunet::udp::set_nonblocking(m_sock);
				wiiunet::udp::disable_connreset(m_sock);
				wiiunet::udp::disable_sigpipe(m_sock);

				if (m_family == AF_INET)
				{
					sockaddr_in bindAddr{};
					bindAddr.sin_family = AF_INET;
					bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
					bindAddr.sin_port = 0;
					(void)::bind(m_sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr));
				}
				else if (m_family == AF_INET6)
				{
					sockaddr_in6 bindAddr6{};
					bindAddr6.sin6_family = AF_INET6;
					bindAddr6.sin6_addr = in6addr_any;
					bindAddr6.sin6_port = 0;
					(void)::bind(m_sock, reinterpret_cast<const sockaddr*>(&bindAddr6), sizeof(bindAddr6));
				}

				m_localIpv4Be = DetectLocalIpv4ForTarget();
				return true;
			}

			void Close() noexcept
			{
				if (m_sock != wiiunet::udp::kBadSock)
				{
					wiiunet::udp::close_sock(m_sock);
					m_sock = wiiunet::udp::kBadSock;
				}
				m_peerResolved = false;
			}

			bool SendDatagram(const uint8_t* data, size_t len) noexcept
			{
				if (!data || len == 0u || !EnsureOpen())
					return false;
				const int sent = ::sendto(
					m_sock,
					reinterpret_cast<const char*>(data),
					static_cast<int>(len),
					wiiunet::udp::kSendNoSigPipeFlags,
					reinterpret_cast<const sockaddr*>(&m_peerAddr),
					m_peerAddrLen);
				if (sent > 0)
				{
					m_txCount.fetch_add(1u, std::memory_order_relaxed);
					return true;
				}
				return false;
			}

			bool RecvDatagram(uint8_t* buf, size_t cap, size_t& outLen) noexcept
			{
				outLen = 0u;
				if (!buf || cap == 0u || m_sock == wiiunet::udp::kBadSock)
					return false;
				sockaddr_storage from{};
				wiiunet::udp::SockLen fromLen = static_cast<wiiunet::udp::SockLen>(sizeof(from));
				const int n = ::recvfrom(
					m_sock,
					reinterpret_cast<char*>(buf),
					static_cast<int>(cap),
					0,
					reinterpret_cast<sockaddr*>(&from),
					&fromLen);
				if (n > 0)
				{
					outLen = static_cast<size_t>(n);
					m_rxCount.fetch_add(1u, std::memory_order_relaxed);
					return true;
				}
				return false;
			}

			uint32_t LocalIpv4Be() const noexcept { return m_localIpv4Be; }
			uint64_t TxCount() const noexcept { return m_txCount.load(std::memory_order_relaxed); }
			uint64_t RxCount() const noexcept { return m_rxCount.load(std::memory_order_relaxed); }
			bool IsOpen() const noexcept { return m_sock != wiiunet::udp::kBadSock && m_peerResolved; }

		private:
			uint32_t DetectLocalIpv4ForTarget() const noexcept
			{
				if (m_family != AF_INET)
					return 0u;
				const auto* peer4 = reinterpret_cast<const sockaddr_in*>(&m_peerAddr);
				const uint32_t peerNet = peer4->sin_addr.s_addr;
				if ((peerNet & 0xFFu) == 127u)
					return peerNet;
				wiiunet::udp::UdpSock probe = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				if (probe == wiiunet::udp::kBadSock)
					return 0u;
				uint32_t localNet = 0u;
				if (::connect(probe, reinterpret_cast<const sockaddr*>(peer4), sizeof(sockaddr_in)) == 0)
				{
					sockaddr_in local{};
					wiiunet::udp::SockLen len = static_cast<wiiunet::udp::SockLen>(sizeof(local));
					if (::getsockname(probe, reinterpret_cast<sockaddr*>(&local), &len) == 0)
						localNet = local.sin_addr.s_addr;
				}
				wiiunet::udp::close_sock(probe);
				return localNet;
			}

			wiiunet::udp::UdpSock m_sock = wiiunet::udp::kBadSock;
			int m_family = AF_INET;
			sockaddr_storage m_peerAddr{};
			wiiunet::udp::SockLen m_peerAddrLen = 0;
			bool m_peerResolved = false;
			std::string m_host;
			uint16_t m_port = 0u;
			uint32_t m_localIpv4Be = 0u;
			std::atomic<uint64_t> m_txCount{ 0u };
			std::atomic<uint64_t> m_rxCount{ 0u };
		};

		class GameplayPortReservation
		{
		public:
			GameplayPortReservation() = default;
			~GameplayPortReservation() { Release(); }

			uint16_t EnsureReserved() noexcept
			{
				if (m_sock != wiiunet::udp::kBadSock && m_port != 0u)
					return m_port;
				wiiunet::udp::ensure_wsa();
				wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
				if (s == wiiunet::udp::kBadSock)
					return 0u;
				sockaddr_in addr{};
				addr.sin_family = AF_INET;
				addr.sin_addr.s_addr = htonl(INADDR_ANY);
				addr.sin_port = 0;
				if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
				{
					wiiunet::udp::close_sock(s);
					return 0u;
				}
				wiiunet::udp::SockLen len = static_cast<wiiunet::udp::SockLen>(sizeof(addr));
				if (::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
				{
					wiiunet::udp::close_sock(s);
					return 0u;
				}
				m_sock = s;
				m_port = ntohs(addr.sin_port);
				return m_port;
			}

			uint16_t ReleaseForBind() noexcept
			{
				const uint16_t p = m_port;
				if (m_sock != wiiunet::udp::kBadSock)
				{
					wiiunet::udp::close_sock(m_sock);
					m_sock = wiiunet::udp::kBadSock;
				}
				return p;
			}

			void Release() noexcept
			{
				if (m_sock != wiiunet::udp::kBadSock)
				{
					wiiunet::udp::close_sock(m_sock);
					m_sock = wiiunet::udp::kBadSock;
				}
				m_port = 0u;
			}

			uint16_t Port() const noexcept { return m_port; }

		private:
			wiiunet::udp::UdpSock m_sock = wiiunet::udp::kBadSock;
			uint16_t m_port = 0u;
		};

		// ---- Thin Rollback::ITransportAdapter backed by libwiiunet ----
		class WiiuNetCoreTransport final : public Rollback::ITransportAdapter
		{
		public:
			void ConfigureDelayPolicy(const DelayPolicyConfig& pol) noexcept
			{
				std::lock_guard lk(m_mtx);
				m_delayPolicy = pol;
				m_userDelayOverridden = false;
				m_cfg.localDelay = ComputeEffectiveLocalDelay(
					m_delayPolicy.mode, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
					m_lastMeasuredPeerRttMs, m_lastMmDefaultDelay);
				(void)m_adapter.UpdateLocalDelayBeforeStart(m_cfg.localDelay);
			}

			DelayPolicyConfig ActiveDelayPolicy() const noexcept
			{
				std::lock_guard lk(m_mtx);
				return m_delayPolicy;
			}

			bool ConfigureFromPlan(const smash4_online::MatchHandoverPlan& plan,
			                       uint32_t relayExpiryS,
			                       uint64_t connectToken,
			                       uint8_t gcSlotMask,
			                       GameplayPortReservation* portRes,
			                       std::string* errOut)
			{
				std::lock_guard lk(m_mtx);
				m_portReservation = portRes;
				m_cfg = Rollback::WiiuNetConfig{};
				m_cfg.mode = Rollback::WiiuNetWireMode::Smash4CrossplayHpad;
				m_cfg.sessionId = (plan.match_id != 0u) ? plan.match_id : 1u;
				m_cfg.localSlot = static_cast<int>(plan.local_slot);
				m_cfg.numPlayers = std::clamp<int>(plan.num_players, 2, wiiunet::kMaxPlayers);
				m_lastMmDefaultDelay = std::clamp<int>(plan.input_delay, kMinInputDelayFrames, kMaxInputDelayFrames);
				const float liveRtt = SampleLivePeerRttMsLocked();
				if (liveRtt > 0.0f && std::isfinite(liveRtt))
					m_lastMeasuredPeerRttMs = liveRtt;
				m_autoDelayAppliedForMatch = false;
				if (m_userDelayOverridden)
				{
					m_cfg.localDelay = std::clamp<int>(m_userOverrideDelayFrames, kMinInputDelayFrames, kMaxInputDelayFrames);
				}
				else
				{
					m_cfg.localDelay = ComputeEffectiveLocalDelay(
						m_delayPolicy.mode, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
						m_lastMeasuredPeerRttMs, m_lastMmDefaultDelay);
				}
				m_cfg.maxRollback = std::clamp<int>(plan.max_rollback, 1, 12);
				m_cfg.gcMode = (gcSlotMask != 0u);
				m_cfg.disconnectTimeoutUs = 15'000'000ull;
				m_cfg.localSessionSeed = plan.session_seed;
				m_cfg.explicitSessionSeed = (plan.session_seed != 0u);
				m_cfg.contentManifestHash = plan.manifest_sha256;
				m_cfg.relayExpiryS = relayExpiryS;
				m_cfg.connectToken = connectToken;
				m_cfg.listenPort = 0u;
				m_activeSlotMask = static_cast<uint8_t>((1u << m_cfg.numPlayers) - 1u);
				m_gcSlotMask = (gcSlotMask != 0u) ? gcSlotMask : m_activeSlotMask;
				m_remoteName.clear();
				m_remoteCode.clear();

				for (const auto& peer : plan.peers)
				{
					if (peer.is_local)
						continue;
					if (m_remoteName.empty())
					{
						m_remoteName = peer.display_name;
						m_remoteCode = peer.connect_code;
					}
					if (!peer.relay_host.empty() && peer.relay_port != 0u && m_cfg.relayHost.empty())
					{
						m_cfg.relayHost = peer.relay_host;
						m_cfg.relayPort = peer.relay_port;
						m_cfg.relayToken = peer.relay_token;
						m_cfg.relayRoomId = m_cfg.sessionId;
					}
					if (!plan.relay_only && !peer.direct_host.empty() && peer.direct_port != 0u)
					{
						wiiunet::PeerEndpoint ep{};
						ep.slot = static_cast<int>(peer.slot);
						ep.host = peer.direct_host;
						ep.port = peer.direct_port;
						m_cfg.peers.push_back(std::move(ep));
					}
				}
				if (m_cfg.peers.empty() && m_cfg.relayHost.empty())
				{
					if (errOut)
						*errOut = "handover has no direct or relay peer endpoint";
					return false;
				}
				m_configured.store(true, std::memory_order_release);
				return true;
			}

			bool ConfigureFromHandover(const BrawlOnlineCore::MatchHandover& ho,
			                           const std::array<uint8_t, 32>& manifestSha256,
			                           uint8_t gcSlotMask,
			                           GameplayPortReservation* portRes,
			                           std::string* errOut)
			{
				smash4_online::MatchHandoverPlan plan{};
				plan.match_id = static_cast<uint32_t>(std::strtoul(ho.matchId.c_str(), nullptr, 10));
				if (plan.match_id == 0u)
					plan.match_id = 1u;
				plan.local_slot = static_cast<uint8_t>(std::clamp(ho.localSlot, 0, wiiunet::kMaxPlayers - 1));
				plan.num_players = static_cast<uint8_t>(std::clamp<size_t>(ho.players.size(), 2u, wiiunet::kMaxPlayers));
				plan.input_delay = 1u;
				plan.max_rollback = 8u;
				plan.manifest_sha256 = manifestSha256;
				for (const auto& p : ho.players)
				{
					smash4_online::HandoverPeerSpec hp{};
					hp.slot = static_cast<uint8_t>(std::clamp(p.slot, 0, wiiunet::kMaxPlayers - 1));
					hp.is_local = p.isLocal;
					hp.display_name = p.displayName;
					hp.connect_code = p.connectCode;
					hp.direct_host = p.endpointIp;
					hp.direct_port = p.endpointPort;
					plan.peers.push_back(std::move(hp));
				}
				const bool ok = ConfigureFromPlan(plan, 0u, 0ull, gcSlotMask, portRes, errOut);
				if (ok && ho.localPort != 0u)
				{
					std::lock_guard lk(m_mtx);
					m_cfg.listenPort = ho.localPort;
				}
				return ok;
			}

			void DisconnectHandover() noexcept
			{
				std::lock_guard lk(m_mtx);
				m_lastMeasuredPeerRttMs = 0.0f;
				m_autoDelayAppliedForMatch = false;
				m_configured.store(false, std::memory_order_release);
				m_savedFrame0 = false;
				m_adapter.Shutdown();
			}

			// ---- Rollback::ITransportAdapter ----
			bool IsConfigured() const override { return m_configured.load(std::memory_order_acquire); }
			bool IsConnected() const override { return m_adapter.IsConnected(); }
			bool HasPeerDisconnected() const override { return m_adapter.IsDisconnected(); }
			int LocalPlayer() const override { return m_cfg.localSlot; }
			int NumPlayers() const override { return m_cfg.numPlayers; }
			uint8_t ActiveSlotMask() const override { return m_activeSlotMask; }
			bool IsGCMode() const override { return m_cfg.gcMode; }
			uint8_t GcSlotMask() const override { return m_gcSlotMask; }
			uint32_t GcLocalPort() const override { return m_gcLocalPort; }
			int InputDelay() const override
			{
				std::lock_guard lk(m_mtx);
				return m_cfg.localDelay;
			}
			void SetInputDelay(int delay) override
			{
				std::lock_guard lk(m_mtx);
				const int clamped = std::clamp(delay, kMinInputDelayFrames, kMaxInputDelayFrames);
				m_userDelayOverridden = true;
				m_userOverrideDelayFrames = clamped;
				m_cfg.localDelay = clamped;
				(void)m_adapter.UpdateLocalDelayBeforeStart(clamped);
			}
			int32_t CurrentFrame() const override { return m_adapter.CurrentFrame(); }
			int32_t ConfirmedFrame() const override { return m_adapter.ConfirmedFrame(); }
			uint64_t SessionRtc() const override { return 1767225600ULL; }

			bool StartSession(uint64_t /*localRamHash*/, uint64_t /*localThrHash*/, uint64_t timeoutMs) override
			{
				m_savedFrame0 = false;
				if (m_adapter.IsConnected())
				{
					m_adapter.PreparePreservedTransportForFrame0();
					return true;
				}
				Rollback::WiiuNetConfig cfgCopy{};
				{
					std::lock_guard lk(m_mtx);
					if (!m_configured.load(std::memory_order_acquire))
						return false;
					if (m_cfg.listenPort == 0u && m_portReservation)
					{
						const uint16_t releasedPort = m_portReservation->ReleaseForBind();
						if (releasedPort != 0u)
							m_cfg.listenPort = releasedPort;
					}
					else if (m_portReservation && m_cfg.listenPort == m_portReservation->Port())
					{
						(void)m_portReservation->ReleaseForBind();
					}
					cfgCopy = m_cfg;
					cfgCopy.handshakeTimeoutMs = static_cast<uint32_t>(std::clamp<uint64_t>(timeoutMs, 1000u, 30000u));
				}
				std::string err;
				if (!m_adapter.Start(cfgCopy, err))
					return false;
				m_adapter.ArmFrame0ReadyBarrier();
				return true;
			}

			void StopSession(bool preserveTransport) override
			{
				std::lock_guard lk(m_mtx);
				m_savedFrame0 = false;
				if (!preserveTransport)
				{
					m_configured.store(false, std::memory_order_release);
					m_adapter.Shutdown();
				}
			}

			void PollNetwork() override
			{
				if (!m_adapter.IsConnected())
					return;
				m_adapter.PollNetwork(Rollback::WiiuNetAdapter::NowUs());
				std::lock_guard lk(m_mtx);
				const float liveRtt = SampleLivePeerRttMsLocked();
				if (liveRtt > 0.0f && std::isfinite(liveRtt))
				{
					m_lastMeasuredPeerRttMs = liveRtt;
					if (!m_autoDelayAppliedForMatch && !m_userDelayOverridden &&
					    m_delayPolicy.mode == DelayMode::Auto && m_adapter.CurrentFrame() <= 0)
					{
						const int nextDelay = ComputeEffectiveLocalDelay(
							DelayMode::Auto, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
							liveRtt, m_lastMmDefaultDelay);
						m_autoDelayAppliedForMatch = true;
						if (nextDelay != m_cfg.localDelay && m_adapter.UpdateLocalDelayBeforeStart(nextDelay))
							m_cfg.localDelay = nextDelay;
					}
				}
			}

			bool StepSession(
				const Rollback::PadInput& localInput,
				const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
				const std::function<bool(int32_t frame)>& onLoad,
				std::vector<Rollback::GekkoAdvanceOp>& outOps) override
			{
				if (!m_savedFrame0 && onSave)
				{
					m_savedFrame0 = true;
					onSave(0, nullptr);
				}
				outOps.clear();
				m_scratchOps.clear();
				if (!m_adapter.StepSession(localInput, Rollback::WiiuNetAdapter::NowUs(), onLoad, m_scratchOps, true))
					return false;
				outOps.reserve(m_scratchOps.size());
				for (const auto& wop : m_scratchOps)
				{
					Rollback::GekkoAdvanceOp op{};
					op.frame = wop.frame;
					op.rollingBack = wop.rollingBack;
					op.saveAfter = wop.saveAfter;
					op.saveFrame = wop.saveFrame;
					op.numPlayers = wop.numPlayers;
					op.activeSlotMask = wop.activeSlotMask;
					for (int s = 0; s < Rollback::kMaxNetPlayers; ++s)
					{
						op.inputs[s] = wop.inputs[s];
						op.gcInputs[s] = wop.gcInputs[s];
					}
					outOps.push_back(op);
				}
				return !outOps.empty();
			}

			void PaceAndSampleSubframe(uint64_t nextInputFrame,
			                           const std::function<Rollback::PadInput(double phase)>& sampleLocal) override
			{
				m_adapter.PaceAndSampleSubframe(static_cast<int32_t>(nextInputFrame), sampleLocal);
			}

			void OnFrameChecksum(int32_t frame, uint64_t ramHash, uint32_t gameplayCrc) override
			{
				if (!m_adapter.IsConnected())
					return;
				const uint64_t effectiveHash =
					(m_cfg.mode == Rollback::WiiuNetWireMode::Smash4CrossplayHpad)
						? static_cast<uint64_t>(gameplayCrc)
						: ramHash;
				m_adapter.SubmitFrameChecksum(frame, effectiveHash, gameplayCrc, Rollback::WiiuNetAdapter::NowUs());
			}

			Rollback::NetHudMetrics BuildNetHudMetrics() const override
			{
				std::lock_guard lk(m_mtx);
				Rollback::NetHudMetrics m{};
				const auto st = m_adapter.AdapterStats();
				m.connected = m_adapter.IsConnected();
				m.peerDisconnected = m_adapter.IsDisconnected();
				m.localSlot = m_cfg.localSlot;
				m.remoteName = m_remoteName;
				m.remoteCode = m_remoteCode;
				m.avgPingMs = static_cast<int>(std::lround(PeerRttMsLocked()));
				m.maxRollbackDepth = st.maxRollbackDepth;
				m.rollbacksTriggered = st.rollbacksTriggered;
				m.inputDelay = m_cfg.localDelay;
				m.desyncs = st.desyncsDetected;
				m.simFrame = static_cast<uint64_t>(std::max<int32_t>(0, m_adapter.CurrentFrame()));
				return m;
			}

			Rollback::NetStats Stats() const override
			{
				const auto st = m_adapter.AdapterStats();
				Rollback::NetStats ns{};
				ns.framesSimulated = st.framesSimulated;
				ns.rollbacksTriggered = st.rollbacksTriggered;
				ns.rollbackFramesTotal = st.rollbackFramesTotal;
				ns.maxRollbackDepth = st.maxRollbackDepth;
				ns.stallWaits = st.stallWaits;
				ns.packetsSent = st.packetsSent;
				ns.packetsReceived = st.packetsReceived;
				ns.suggestionsSent = st.suggestionsSent;
				ns.suggestionsReceived = st.suggestionsReceived;
				ns.desyncsDetected = st.desyncsDetected;
				return ns;
			}

			void Shutdown() override { DisconnectHandover(); }

		private:
			float PeerRttMsLocked() const noexcept
			{
				const float live = SampleLivePeerRttMsLocked();
				return (live > 0.0f) ? live : (m_adapter.IsConnected() ? m_lastMeasuredPeerRttMs : 0.0f);
			}

			float PeerRttMs() const noexcept
			{
				std::lock_guard lk(m_mtx);
				return PeerRttMsLocked();
			}

			float SampleLivePeerRttMsLocked() const noexcept
			{
				if (!m_adapter.IsConnected())
					return 0.0f;
				const auto st = m_adapter.SessionStats();
				float worstRtt = 0.0f;
				for (int i = 0; i < wiiunet::kMaxPlayers; ++i)
				{
					if (i != m_cfg.localSlot && st.peers[i].connected &&
					    st.peers[i].rtt_ms > 0.0f && std::isfinite(st.peers[i].rtt_ms))
					{
						worstRtt = std::max(worstRtt, st.peers[i].rtt_ms);
					}
				}
				return worstRtt;
			}

			mutable std::mutex m_mtx;
			std::atomic<bool> m_configured{ false };
			Rollback::WiiuNetConfig m_cfg{};
			DelayPolicyConfig m_delayPolicy{};
			int m_lastMmDefaultDelay = 1;
			float m_lastMeasuredPeerRttMs = 0.0f;
			bool m_autoDelayAppliedForMatch = false;
			bool m_userDelayOverridden = false;
			int m_userOverrideDelayFrames = 2;
			Rollback::WiiuNetAdapter m_adapter;
			std::vector<Rollback::WiiuNetAdvanceOp> m_scratchOps;
			GameplayPortReservation* m_portReservation = nullptr;
			uint8_t m_activeSlotMask = 0x03u;
			uint8_t m_gcSlotMask = 0x03u;
			uint32_t m_gcLocalPort = 0u;
			std::string m_remoteName;
			std::string m_remoteCode;
			bool m_savedFrame0 = false;
		};

		// ---- Minimal INetHost adapter for smash4_online::MatchmakingClient ----
		class CoreNetHost final : public smash4_online::INetHost
		{
		public:
			uint64_t monotonic_now_ms() const noexcept override { return MonotonicNowMs(); }
			std::array<uint8_t, 32> active_manifest_sha256() const noexcept override { return g_activeManifestSha256; }
			bool is_non_vanilla_mod_active() const noexcept override
			{
				return smash4_online::derive_non_vanilla_mod_active(g_activeManifestSha256);
			}
			bool configure_handover(const smash4_online::MatchHandoverPlan& plan, std::string* /*err_out*/) override
			{
				m_lastPlan = plan;
				m_hasLastPlan = true;
				return true;
			}
			bool connect_handover_pre_match(uint64_t /*timeout_ms*/) override { return false; }
			void disconnect_handover() override { m_hasLastPlan = false; }
			bool has_active_handover() const noexcept override { return m_hasLastPlan; }
			bool is_transport_connected() const noexcept override { return false; }
			bool is_peer_disconnected() const noexcept override { return false; }
			void poll_transport_only() override {}
			bool send_setup_action(uint8_t, uint8_t, std::span<const uint8_t>, uint32_t) override { return false; }
			size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>&) override { return 0u; }
			void post_json_https_async(smash4_online::HttpPostRequest,
			                           std::function<void(smash4_online::HttpPostResponse)> cb) override
			{
				if (cb)
				{
					smash4_online::HttpPostResponse resp{};
					resp.error = "async https not wired in backend";
					cb(resp);
				}
			}

			bool m_hasLastPlan = false;
			smash4_online::MatchHandoverPlan m_lastPlan{};
		};

		CoreNetHost g_netHost;
		smash4_online::MatchmakingClient g_mmClient(g_netHost, nullptr);
		MmUdpSocket g_mmSock;
		GameplayPortReservation g_portRes;
		WiiuNetCoreTransport g_transport;

		// User identity cache (user.json)
		smash4_online::UserIdentity g_userIdentity{};
		std::filesystem::file_time_type g_userJsonMtime{};
		bool g_userJsonLoaded = false;
		uint64_t g_lastUserCheckMs = 0u;
		uint64_t g_clientId = 1ull;

		// Active matchmaking / handover state
		BrawlOnlineCore::SearchMode g_searchMode = BrawlOnlineCore::SearchMode::Unranked;
		std::string g_searchConnectCode;
		std::string g_lastSearchError;
		bool g_directAutoCreatePending = false;
		std::string g_activeDirectCode;
		bool g_handoverConsumed = false;
		bool g_hasStoredAssignment = false;
		smash4_online::MatchAssignment g_storedAssignment{};
		smash4_online::MatchHandoverPlan g_storedHandoverPlan{};
		bool g_hasStoredHandoverPlan = false;

		// Room state
		BrawlOnlineCore::RoomSnapshot g_room{};
		bool g_roomMatchStartRequested = false;
		bool g_ipcAutoStartRoomHost = false;
		uint64_t g_roomCreatedAtMs = 0u;
		uint64_t g_lastRoomStartTryMs = 0u;
		uint64_t g_ipcPollCounter = 0u;
		uint64_t g_lastIpcPollMs = 0u;
		uint64_t g_lastStatusWriteMs = 0u;
		std::string g_lastIpcReqId;
		std::string g_lastIpcStatus;
		std::string g_lastIpcMsg;

		// Stage striking state
		struct LocalStageSetupState
		{
			bool active = false;
			bool setDone = false;
			int localPort = 0;
			uint8_t bestOf = 3u;
			uint32_t game = 1u;
			uint8_t winnerPrev = 0xFFu;
			uint8_t bans = 2u;
			bool dsr = true;
			bool anyonePicks = false;
			bool alternateStages = false;
			std::vector<uint8_t> starters{ 1u, 2u, 20u, 29u, 30u };
			std::vector<uint8_t> counterpicks{ 1u, 2u, 20u, 29u, 30u, 39u, 48u };
			std::vector<uint8_t> strikePattern{ 1u, 2u, 1u };
			size_t stepIdx = 0u;
			uint8_t stepRemaining = 0u;
			int currentActor = 0;
			std::vector<uint8_t> struck;
			std::array<std::vector<uint8_t>, 2> wonStages{};
			std::vector<BrawlOnlineCore::StageSetupAction> actions;
			uint16_t decidedStage = 0xFFFFu;
		};
		LocalStageSetupState g_stage{};

		// Chat & QuickChat state
		uint64_t g_chatSerial = 0u;
		uint64_t g_nextChatMsgId = 1u;
		std::vector<BrawlOnlineCore::ChatMessageView> g_chatLines;
		bool g_qcOnCss = false;
		std::vector<std::string> g_qcPhrases;

		// Ranked state
		bool g_rankedSetOver = false;
		std::string g_rankedEndNotice;

		// Replay (.sm4rep) state
		smash4_online::ReplayRecorder g_replayRecorder;
		bool g_replayRecording = false;
		std::string g_lastReplayPath;
		uint32_t g_replayFramesRecorded = 0u;
		std::string g_replayMatchId;
		uint32_t g_replayGameNum = 1u;

		void ConfigureMmClientLocked();

		void ParseUserJsonFileLocked(bool force)
		{
			if (g_onlineDir.empty())
				return;
			const uint64_t now = MonotonicNowMs();
			if (!force && g_userJsonLoaded && (now - g_lastUserCheckMs) < 1000u)
				return;
			g_lastUserCheckMs = now;

			const std::filesystem::path userPath = g_onlineDir / "user.json";
			std::error_code ec;
			if (!std::filesystem::is_regular_file(userPath, ec))
			{
				if (g_userJsonLoaded)
				{
					g_userIdentity = {};
					g_userJsonLoaded = false;
				}
				return;
			}
			const auto mtime = std::filesystem::last_write_time(userPath, ec);
			if (!force && g_userJsonLoaded && !ec && mtime == g_userJsonMtime)
				return;

			std::ifstream f(userPath, std::ios::in | std::ios::binary);
			if (!f.is_open())
				return;
			std::ostringstream ss;
			ss << f.rdbuf();
			const std::string text = ss.str();

			const std::string prevHost = g_mmHost;
			const uint16_t prevPort = g_mmPort;
			const std::string prevUid = g_userIdentity.uid_str;
			const std::string prevTag = g_userIdentity.effective_player_tag();

			smash4_online::UserIdentity parsed{};
			if (smash4_online::parse_user_identity_json(text, parsed))
			{
				g_userIdentity = std::move(parsed);
				g_userJsonMtime = mtime;
				g_userJsonLoaded = true;
			}

			// Optional endpoint overrides inside user.json (only applied when not locked by CLI/env)
			picojson::value root;
			if (picojson::parse(root, text).empty() && root.is<picojson::object>())
			{
				const auto& obj = root.get<picojson::object>();
				auto getStr = [&](const char* k) -> std::string {
					auto it = obj.find(k);
					return (it != obj.end() && it->second.is<std::string>()) ? TrimAscii(it->second.get<std::string>()) : std::string{};
				};
				const std::string mmStr = getStr("mmServer");
				if (!mmStr.empty())
				{
					std::string h;
					uint16_t p = kDefaultMmPort;
					if (ParseHostPort(mmStr, h, p, kDefaultMmPort))
					{
						if (!g_mmHostExplicit)
							g_mmHost = h;
						if (!g_mmPortExplicit)
							g_mmPort = p;
					}
				}
				if (const std::string h = getStr("mmHost"); !h.empty() && !g_mmHostExplicit)
					g_mmHost = h;
				if (!g_mmPortExplicit)
				{
					if (auto it = obj.find("mmPort"); it != obj.end() && it->second.is<double>())
					{
						const double p = it->second.get<double>();
						if (p >= 1.0 && p <= 65535.0)
							g_mmPort = static_cast<uint16_t>(p);
					}
				}
				if (const std::string acc = getStr("accountsUrl"); !acc.empty())
					g_accountsUrl = acc;
				if (const std::string reg = getStr("region"); !reg.empty())
					g_region = reg;
			}

			if (g_initialized)
			{
				const bool endpointChanged = (g_mmHost != prevHost || g_mmPort != prevPort);
				const bool identityChanged =
					(g_userIdentity.uid_str != prevUid || g_userIdentity.effective_player_tag() != prevTag);
				if (endpointChanged)
				{
					if (g_mmHost == "127.0.0.1" || g_mmHost == "::1" || g_mmHost == "localhost")
						g_region = "local";
					(void)g_mmSock.ConfigureEndpoint(g_mmHost, g_mmPort);
				}
				if (identityChanged)
					g_clientId = GenerateClientId(g_userIdentity.uid_str, g_userIdentity.effective_player_tag());
				if (endpointChanged || identityChanged)
					ConfigureMmClientLocked();
			}
		}

		void ConfigureMmClientLocked()
		{
			smash4_online::MatchmakingClientConfig cfg = g_mmClient.config();
			cfg.client_id = g_clientId ? g_clientId : 1ull;
			cfg.region = g_region.empty() ? kDefaultRegion : g_region;
			if (const char* tagEnv = LookupEnv4Glory("PLAYER_TAG"); tagEnv && tagEnv[0])
				cfg.player_tag = TrimAscii(tagEnv);
			else
				cfg.player_tag = g_userIdentity.effective_player_tag();
			cfg.max_ping_ms = g_maxPingMs;
			cfg.measured_rtt_ms = 12u;
			cfg.queue_timeout_ms = 0ull;
			cfg.relay_only = g_relayOnly;
			cfg.gameplay_only = true;
			cfg.netcode_version = smash4_online::kCurrentNetcodeVersion;
			cfg.identity = g_userIdentity;
			cfg.local_ipv4_be = g_relayOnly ? 0u : g_mmSock.LocalIpv4Be();
			cfg.local_port = g_relayOnly ? 0u : g_portRes.EnsureReserved();
			g_mmClient.configure(cfg);
		}

		void FlushAndPumpMmLocked()
		{
			if (!g_initialized)
				return;

			// 1. Drain inbound UDP SM4M datagrams into MatchmakingClient
			std::array<uint8_t, 2048> rxBuf{};
			for (int i = 0; i < 32; ++i)
			{
				size_t len = 0u;
				if (!g_mmSock.RecvDatagram(rxBuf.data(), rxBuf.size(), len))
					break;
				smash4_online::MmPacket decoded{};
				const bool decodedOk = smash4_online::decode_mm_packet(rxBuf.data(), len, decoded);

				if (decodedOk && decoded.type == smash4_online::MmMsgType::kRoomReply)
				{
					// Transient RoomStart before 2nd player joins returns kNotEnoughPlayers:
					// keep MatchmakingClient in kInRoom so host retries cleanly once peer joins.
					if (decoded.status == smash4_online::MatchmakingError::kNotEnoughPlayers &&
					    (g_ipcAutoStartRoomHost || g_roomMatchStartRequested) &&
					    g_mmClient.state() == smash4_online::MatchmakingState::kInRoom)
					{
						continue;
					}

					// Direct Connect 1v1 seamless pairing: if async join_room(code) replies kRoomNotFound,
					// reset MatchmakingClient, reconfigure, create private 2P Direct room, and arm auto-start!
					if (decoded.status == smash4_online::MatchmakingError::kRoomNotFound &&
					    g_directAutoCreatePending && !g_activeDirectCode.empty())
					{
						g_directAutoCreatePending = false;
						const std::string fallbackCode = g_activeDirectCode;
						g_mmClient.reset();
						ConfigureMmClientLocked();
						std::string cerr;
						if (g_mmClient.create_room(fallbackCode, 2u, true, &cerr))
						{
							g_ipcAutoStartRoomHost = true;
							g_roomMatchStartRequested = true;
							g_roomCreatedAtMs = MonotonicNowMs();
							g_lastRoomStartTryMs = 0u;
							EmitLog("SM4M Direct code '" + fallbackCode + "' not yet hosted -> created private 2P Direct room");
							continue;
						}
					}
					else if (decoded.status == smash4_online::MatchmakingError::kOk)
					{
						g_directAutoCreatePending = false;
						if (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty() &&
						    decoded.local_slot == 0u)
						{
							g_ipcAutoStartRoomHost = true;
							g_roomMatchStartRequested = true;
						}
					}
					else
					{
						g_directAutoCreatePending = false;
					}
				}

				if (g_mmClient.on_datagram(rxBuf.data(), len) && decodedOk)
				{
					if (decoded.type == smash4_online::MmMsgType::kQueueAck)
					{
						EmitLog("SM4M QueueAck(status=" + std::string(smash4_online::matchmaking_error_name(decoded.status)) +
							", ticket=" + std::to_string(decoded.queue_ticket) + ")");
					}
					else if (decoded.type == smash4_online::MmMsgType::kRoomReply)
					{
						EmitLog("SM4M RoomReply(status=" + std::string(smash4_online::matchmaking_error_name(decoded.status)) +
							", code=" + decoded.room_code + ", players=" + std::to_string(decoded.current_players) +
							"/" + std::to_string(decoded.max_players) + ")");
					}
					else if (decoded.type == smash4_online::MmMsgType::kMatchFound)
					{
						EmitLog("SM4M MatchFound(matchId=" + std::to_string(decoded.match.match_id) +
							", slot=" + std::to_string(decoded.match.local_slot) +
							"/" + std::to_string(decoded.match.num_players) + ")");
					}
					else if (decoded.type == smash4_online::MmMsgType::kError)
					{
						g_lastSearchError = g_mmClient.last_error_notice();
						EmitLog("SM4M Error: " + g_lastSearchError);
					}
				}
			}

			// 2. Tick MatchmakingClient heartbeats
			g_mmClient.tick();

			// 3. Flush outbound SM4M datagrams over UDP
			auto out = g_mmClient.poll_outbound_datagrams();
			for (const auto& dgram : out)
			{
				(void)g_mmSock.SendDatagram(dgram.data(), dgram.size());
			}

			// 4. Sync room snapshot from MatchmakingClient state (skip mutating g_room during Direct 1v1 search)
			const auto mmSt = g_mmClient.state();
			if (mmSt == smash4_online::MatchmakingState::kInRoom)
			{
				const bool isDirectRoom = (g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
				const uint8_t maxP = std::clamp<uint8_t>(g_mmClient.room_max_players(), 2u, 4u);
				const uint8_t curP = std::clamp<uint8_t>(g_mmClient.room_current_players(), 1u, maxP);
				const bool isRoomHost = (g_mmClient.room_local_slot() == 0u);
				if (!isDirectRoom)
				{
					g_room.inRoom = true;
					g_room.joining = false;
					g_room.error = false;
					if (!g_mmClient.room_code().empty())
						g_room.code = g_mmClient.room_code();
					g_room.localSlot = static_cast<int>(g_mmClient.room_local_slot());
					g_room.isHost = isRoomHost;
					g_room.hostSlot = 0;
					if (g_room.slots.size() < 4u)
						g_room.slots.resize(4u);
					for (int i = 0; i < 4; ++i)
					{
						g_room.slots[i].open = (i < static_cast<int>(maxP));
						g_room.slots[i].host = (i == 0);
						if (i == g_room.localSlot)
						{
							g_room.slots[i].occupied = true;
							g_room.slots[i].name = g_userIdentity.effective_player_tag();
							g_room.slots[i].code = g_userIdentity.connect_code;
						}
						else if (i < static_cast<int>(curP))
						{
							g_room.slots[i].occupied = true;
							if (g_room.slots[i].name.empty())
								g_room.slots[i].name = "Player " + std::to_string(i + 1);
						}
						else
						{
							g_room.slots[i].occupied = false;
							g_room.slots[i].ready = false;
						}
					}
					g_room.statusText = "Room " + g_room.code + " (" + std::to_string(curP) + "/" + std::to_string(maxP) + ")";
				}

				if ((g_roomMatchStartRequested || g_ipcAutoStartRoomHost || isDirectRoom) && isRoomHost && curP >= 2u)
				{
					const uint64_t now = MonotonicNowMs();
					if (g_lastRoomStartTryMs == 0u || (now - g_lastRoomStartTryMs) >= 500u)
					{
						g_lastRoomStartTryMs = now;
						uint16_t rflags = smash4_online::kRoomRulesetExplicitFlags;
						if (!isDirectRoom)
						{
							if (g_room.rules.itemFrequency > 0u)
								rflags |= smash4_online::kRoomRulesetItemsOn;
							if (g_room.teams)
								rflags |= smash4_online::kRoomRulesetTeams;
							if (g_room.rules.hazards)
								rflags |= smash4_online::kRoomRulesetHazardsOn;
						}
						std::string startErr;
						if (g_mmClient.start_room_match(0u, rflags, 0u, nullptr, &startErr))
						{
							auto startOut = g_mmClient.poll_outbound_datagrams();
							for (const auto& d : startOut)
								(void)g_mmSock.SendDatagram(d.data(), d.size());
						}
					}
				}
			}
			else if (mmSt == smash4_online::MatchmakingState::kMatchFound && g_mmClient.has_match_assignment())
			{
				g_roomMatchStartRequested = false;
				g_ipcAutoStartRoomHost = false;
				g_directAutoCreatePending = false;
				if (!g_hasStoredAssignment)
				{
					g_storedAssignment = g_mmClient.match_assignment();
					g_hasStoredAssignment = true;
					g_handoverConsumed = false;
					smash4_online::MatchHandoverBuildOptions opts{};
					opts.force_relay_only = g_relayOnly;
					opts.gameplay_only = true;
					g_hasStoredHandoverPlan = smash4_online::build_match_handover_plan(
						g_storedAssignment, opts, g_storedHandoverPlan, nullptr);
				}
			}
			else if (mmSt == smash4_online::MatchmakingState::kFailed)
			{
				g_lastSearchError = g_mmClient.last_error_notice();
				if (g_room.joining)
				{
					g_room.joining = false;
					g_room.inRoom = false;
					g_room.error = true;
					g_room.statusText = g_lastSearchError;
				}
			}
		}

		BrawlOnlineCore::MatchHandover BuildBrawlHandoverFromAssignmentLocked(const smash4_online::MatchAssignment& ma)
		{
			BrawlOnlineCore::MatchHandover ho{};
			ho.matchId = !ma.canonical_match_id.empty() ? ma.canonical_match_id : std::to_string(ma.match_id);
			ho.mode = QueueModeToSearchMode(ma.queue_mode);
			ho.localSlot = static_cast<int>(ma.local_slot);
			ho.isHost = (ma.local_slot == 0u);
			ho.localPort = g_portRes.Port();
			ho.connectMs = MonotonicNowMs();
			ho.relayRoomId = (ma.match_id != 0u) ? ma.match_id : 1u;
			ho.relayExpiryS = ma.relay_expiry_s;
			ho.connectToken = ma.connect_token;
			ho.relayOnly = g_relayOnly || ma.relay_only;
			if (g_hasStoredHandoverPlan)
			{
				for (const auto& pp : g_storedHandoverPlan.peers)
				{
					if (!pp.is_local && !pp.relay_host.empty() && pp.relay_port != 0u)
					{
						ho.relayHost = pp.relay_host;
						ho.relayPort = pp.relay_port;
						ho.relayToken = pp.relay_token;
						break;
					}
				}
			}
			ho.starters = { 1u, 2u, 20u, 29u, 30u };
			ho.stages = { 1u, 2u, 20u, 29u, 30u, 39u, 48u };

			BrawlOnlineCore::MatchedPlayer selfP{};
			selfP.slot = static_cast<int>(ma.local_slot);
			selfP.isLocal = true;
			selfP.uid = g_userIdentity.uid_str;
			selfP.displayName = g_userIdentity.effective_player_tag();
			selfP.connectCode = g_userIdentity.connect_code;
			ho.players.push_back(std::move(selfP));

			for (const auto& peer : ma.peers)
			{
				BrawlOnlineCore::MatchedPlayer mp{};
				mp.slot = static_cast<int>(peer.slot);
				mp.isLocal = false;
				mp.displayName = peer.player_tag.empty() ? ("Player " + std::to_string(peer.slot + 1)) : peer.player_tag;
				mp.connectCode = mp.displayName;
				if (!ho.relayOnly && peer.ext_ipv4_be != 0u && peer.ext_port != 0u)
				{
					mp.endpointIp = smash4_online::FormatIpv4Be(peer.ext_ipv4_be);
					mp.endpointPort = peer.ext_port;
				}
				if (!ho.relayOnly && peer.lan_ipv4_be != 0u && peer.lan_port != 0u)
				{
					mp.lanIp = smash4_online::FormatIpv4Be(peer.lan_ipv4_be);
					mp.lanPort = peer.lan_port;
					if (mp.endpointIp.empty() || mp.endpointPort == 0u)
					{
						mp.endpointIp = mp.lanIp;
						mp.endpointPort = mp.lanPort;
					}
				}
				if (!ho.relayOnly && peer.ipv6.valid && peer.ipv6.port != 0u)
				{
					mp.endpointIp6 = smash4_online::format_ipv6_bytes(peer.ipv6.addr.data());
					mp.endpointPort6 = peer.ipv6.port;
				}
				ho.players.push_back(std::move(mp));
			}

			std::sort(ho.players.begin(), ho.players.end(), [](const auto& a, const auto& b) {
				return a.slot < b.slot;
			});
			return ho;
		}

		void WriteGameStatusLocked(bool force)
		{
			if (g_onlineDir.empty())
				return;
			const uint64_t now = MonotonicNowMs();
			if (!force && (now - g_lastStatusWriteMs) < 250u)
				return;
			g_lastStatusWriteMs = now;

			const auto mmSt = g_mmClient.state();
			const bool inMatch = g_transport.IsConnected() || (g_roomScreen == 5u) || (g_currentScene == "MeleeScene");
			const bool searching = (mmSt == smash4_online::MatchmakingState::kQueuing) ||
			                       (g_roomScreen == 4u) ||
			                       g_directAutoCreatePending ||
			                       (mmSt == smash4_online::MatchmakingState::kInRoom &&
			                        g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
			const bool inRoom = (mmSt == smash4_online::MatchmakingState::kInRoom || g_room.inRoom || g_roomScreen == 3u) &&
			                    !(g_searchMode == BrawlOnlineCore::SearchMode::Direct && !g_activeDirectCode.empty());
			const bool onCss = (g_roomScreen == 2u || g_roomScreen == 3u ||
			                    g_currentScene == "CharacterSelectNormalScene" ||
			                    g_currentScene == "MeleeLocalSequenceScene");

			const char* stateStr = (inMatch || searching) ? "busy" : "idle";
			const char* screenStr = "menus";
			if (inMatch)
				screenStr = "match";
			else if (searching)
				screenStr = "searching";
			else if (inRoom)
				screenStr = "room";
			else if (onCss)
				screenStr = "online-css";

			std::string roomCode = g_mmClient.room_code();
			if (roomCode.empty() && g_room.inRoom)
				roomCode = g_room.code;

			const int pid =
#if defined(_WIN32)
				::_getpid();
#else
				static_cast<int>(::getpid());
#endif
			picojson::object root;
			root["version"] = picojson::value(1.0);
			root["state"] = picojson::value(std::string(stateStr));
			root["screen"] = picojson::value(std::string(screenStr));
			root["room"] = roomCode.empty() ? picojson::value() : picojson::value(roomCode);
			root["updatedAt"] = picojson::value(FormatUtcIso8601Now());
			root["pid"] = picojson::value(static_cast<double>(pid));
			{
				picojson::object delayObj;
				delayObj["current"] = picojson::value(static_cast<double>(g_transport.InputDelay()));
				root["inputDelay"] = picojson::value(delayObj);
			}
			root["scene"] = picojson::value(g_currentScene);
			root["game"] = picojson::value(std::string("Smash4"));
			root["online"] = picojson::value(g_mmSock.IsOpen());
			root["mmHost"] = picojson::value(g_mmHost);
			root["mmPort"] = picojson::value(static_cast<double>(g_mmPort));
			root["mmPacketsSent"] = picojson::value(static_cast<double>(g_mmSock.TxCount()));
			root["mmPacketsReceived"] = picojson::value(static_cast<double>(g_mmSock.RxCount()));
			if (g_userIdentity.present)
			{
				picojson::object acc;
				acc["uid"] = picojson::value(g_userIdentity.uid_str);
				acc["displayName"] = picojson::value(g_userIdentity.display_name);
				acc["connectCode"] = picojson::value(g_userIdentity.connect_code);
				root["account"] = picojson::value(acc);
			}
			if (!g_lastIpcStatus.empty())
			{
				picojson::object lr;
				if (!g_lastIpcReqId.empty())
					lr["id"] = picojson::value(g_lastIpcReqId);
				lr["result"] = picojson::value(g_lastIpcStatus);
				lr["status"] = picojson::value(g_lastIpcStatus);
				if (!g_lastIpcMsg.empty())
					lr["message"] = picojson::value(g_lastIpcMsg);
				root["lastRequest"] = picojson::value(lr);
			}

			std::error_code ec;
			std::filesystem::create_directories(g_onlineDir, ec);
			const std::filesystem::path finalPath = g_onlineDir / "game-status.json";
			const std::filesystem::path tmpPath = g_onlineDir / ("game-status.json.tmp." + std::to_string(pid));
			{
				std::ofstream out(tmpPath, std::ios::out | std::ios::binary | std::ios::trunc);
				if (!out.is_open())
					return;
				const std::string serialized = picojson::value(root).serialize();
				out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
				out.flush();
				if (!out.good())
				{
					out.close();
					std::filesystem::remove(tmpPath, ec);
					return;
				}
			}
			std::filesystem::rename(tmpPath, finalPath, ec);
			if (ec)
			{
				std::filesystem::remove(finalPath, ec);
				ec.clear();
				std::filesystem::rename(tmpPath, finalPath, ec);
				if (ec)
					std::filesystem::remove(tmpPath, ec);
			}
		}

		void InitRoomSlotsLocked(uint8_t maxPlayers, bool isHost, const std::string& code)
		{
			g_room.inRoom = true;
			g_room.joining = !isHost;
			g_room.isHost = isHost;
			g_room.error = false;
			g_room.localSlot = isHost ? 0 : -1;
			g_room.hostSlot = 0;
			g_room.code = code;
			g_room.gameNumber = 1u;
			g_room.roomStatus = 0u;
			g_room.slots.assign(4u, BrawlOnlineCore::RoomSlotInfo{});
			for (int i = 0; i < 4; ++i)
			{
				g_room.slots[i].open = (i < static_cast<int>(maxPlayers));
				g_room.slots[i].host = (i == 0);
			}
			if (isHost)
			{
				g_room.slots[0].occupied = true;
				g_room.slots[0].name = g_userIdentity.effective_player_tag();
				g_room.slots[0].code = g_userIdentity.connect_code;
			}
		}

		void PollJoinRoomIpcLocked(bool force)
		{
			if (g_onlineDir.empty())
				return;
			const uint64_t now = MonotonicNowMs();
			if (!force && (now - g_lastIpcPollMs) < 150u)
				return;
			g_lastIpcPollMs = now;

			std::error_code ec;
			std::filesystem::path ipcPath = g_onlineDir / "join-room.json";
			bool isLegacy = false;
			if (!std::filesystem::is_regular_file(ipcPath, ec))
			{
				ipcPath = g_onlineDir / "room-request.json";
				isLegacy = true;
				if (!std::filesystem::is_regular_file(ipcPath, ec))
					return;
			}

			++g_ipcPollCounter;
			const std::filesystem::path consumedPath =
				g_onlineDir / ((isLegacy ? "room-request.json.consumed." : "join-room.json.consumed.") + std::to_string(g_ipcPollCounter));
			std::filesystem::rename(ipcPath, consumedPath, ec);
			if (ec)
				return;

			std::string payload;
			{
				std::ifstream f(consumedPath, std::ios::in | std::ios::binary);
				if (f.is_open())
				{
					std::ostringstream ss;
					ss << f.rdbuf();
					payload = ss.str();
				}
			}
			std::filesystem::remove(consumedPath, ec);

			if (payload.empty() || payload.size() > 32768u)
				return;

			picojson::value root;
			if (!picojson::parse(root, payload).empty() || !root.is<picojson::object>())
			{
				g_lastIpcReqId.clear();
				g_lastIpcStatus = "failed";
				g_lastIpcMsg = "malformed json";
				WriteGameStatusLocked(true);
				return;
			}

			const auto& obj = root.get<picojson::object>();
			auto getStr = [&](const char* k) -> std::string {
				auto it = obj.find(k);
				return (it != obj.end() && it->second.is<std::string>()) ? TrimAscii(it->second.get<std::string>()) : std::string{};
			};
			auto getBool = [&](const char* k, bool def) -> bool {
				auto it = obj.find(k);
				return (it != obj.end() && it->second.is<bool>()) ? it->second.get<bool>() : def;
			};
			auto getU8 = [&](const char* k, uint8_t def) -> uint8_t {
				auto it = obj.find(k);
				if (it != obj.end() && it->second.is<double>())
				{
					const double v = it->second.get<double>();
					if (v >= 0.0 && v <= 255.0)
						return static_cast<uint8_t>(v);
				}
				return def;
			};

			const std::string reqId = getStr("id");
			g_lastIpcReqId = reqId;

			std::string targetManifestHex = getStr("targetManifestSha256");
			if (targetManifestHex.empty())
				targetManifestHex = getStr("manifestSha256");
			if (!targetManifestHex.empty())
			{
				std::array<uint8_t, 32> wanted{};
				if (!ParseHexSha256(targetManifestHex, wanted) || wanted != g_activeManifestSha256)
				{
					g_lastIpcStatus = "refused";
					g_lastIpcMsg = "mod manifest mismatch";
					WriteGameStatusLocked(true);
					return;
				}
			}

			if (g_transport.IsConnected())
			{
				g_lastIpcStatus = "refused";
				g_lastIpcMsg = "match already in progress";
				WriteGameStatusLocked(true);
				return;
			}

			const std::string kind = ToLowerAscii(getStr("kind"));
			const std::string action = ToLowerAscii(getStr("action"));
			const std::string code = getStr("code");
			const std::string connectCode = getStr("connectCode");
			const std::string queueName = getStr("queue");
			const bool pairedFlag = getBool("paired", false);
			const uint8_t maxPlayers = std::clamp<uint8_t>(
				getU8("maxPlayers", getU8("max_players", 4u)), 2u, static_cast<uint8_t>(wiiunet::kMaxPlayers));
			const bool isPrivate = !getBool("public", true) || getBool("private", false);
			if (auto it = obj.find("relayOnly"); it != obj.end() && it->second.is<bool>())
				g_relayOnly = it->second.get<bool>();

			const JoinRoomIpcPlan plan = ClassifyJoinRoomIpcPayload(
				kind, action, code, connectCode, queueName, pairedFlag);

			(void)g_mmSock.EnsureOpen();
			ConfigureMmClientLocked();
			std::string err;
			bool ok = false;

			if (plan.dispatch == JoinRoomIpcDispatchKind::CreateRoom)
			{
				std::string roomCode = plan.code;
				if (roomCode.empty())
					roomCode = smash4_online::generate_room_code(MonotonicNowMs() ^ g_clientId);
				if (g_mmClient.state() != smash4_online::MatchmakingState::kIdle)
					g_mmClient.reset();
				ConfigureMmClientLocked();
				g_directAutoCreatePending = false;
				g_activeDirectCode.clear();
				ok = g_mmClient.create_room(roomCode, maxPlayers, isPrivate, &err);
				if (ok)
				{
					g_room.isPublic = !isPrivate;
					g_room.visibility = isPrivate ? BrawlOnlineCore::RoomVisibility::Private : BrawlOnlineCore::RoomVisibility::Public;
					InitRoomSlotsLocked(maxPlayers, true, g_mmClient.room_code().empty() ? roomCode : g_mmClient.room_code());
					g_ipcAutoStartRoomHost = true;
					g_roomMatchStartRequested = true;
					g_roomCreatedAtMs = MonotonicNowMs();
					g_lastRoomStartTryMs = 0u;
					++g_room.launcherCreateSeq;
					FlushAndPumpMmLocked();
					EmitLog("[ForGlory:IPC] create_room(code=" + g_room.code + ", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::JoinRoom)
			{
				std::string norm;
				if (!smash4_online::normalize_room_code(plan.code, norm))
					norm = plan.code;
				if (g_mmClient.state() != smash4_online::MatchmakingState::kIdle)
					g_mmClient.reset();
				ConfigureMmClientLocked();
				g_directAutoCreatePending = false;
				g_activeDirectCode.clear();
				g_ipcAutoStartRoomHost = false;
				g_roomMatchStartRequested = false;
				ok = g_mmClient.join_room(norm, &err);
				if (ok)
				{
					InitRoomSlotsLocked(maxPlayers, false, norm);
					++g_room.launcherJoinSeq;
					FlushAndPumpMmLocked();
					EmitLog("[ForGlory:IPC] join_room(code=" + norm + ", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::Direct)
			{
				const std::string normCode = smash4_online::persistence::normalize_connect_code(plan.code);
				g_room.launcherDirectQueue = 0u;
				g_room.launcherDirectCode = normCode;
				++g_room.launcherDirectSeq;
				ok = true;
				EmitLog("[ForGlory:IPC] direct(code=" + normCode + ")");
			}
			else if (plan.dispatch == JoinRoomIpcDispatchKind::Queue)
			{
				smash4_online::MatchQueueMode qmode = smash4_online::MatchQueueMode::kForGlory1v1;
				uint8_t defMax = 2u;
				if (ParseQueueModeFromName(plan.queueToken, qmode, defMax))
				{
					const auto pol = smash4_online::resolve_wave1_queue_gate_policy(g_activeManifestSha256, nullptr);
					std::string gateNotice;
					if (!smash4_online::evaluate_wave1_queue_gate(qmode, pol, gateNotice))
					{
						g_lastIpcStatus = "refused";
						g_lastIpcMsg = gateNotice;
						WriteGameStatusLocked(true);
						EmitLog("[ForGlory:IPC] Refused queue '" + plan.queueToken + "': " + gateNotice);
						return;
					}
					g_room.launcherDirectCode.clear();
					if (qmode == smash4_online::MatchQueueMode::kRanked1v1)
						g_room.launcherDirectQueue = 2u;
					else if (qmode == smash4_online::MatchQueueMode::kForGloryTeam ||
					         qmode == smash4_online::MatchQueueMode::kForFunTeam)
						g_room.launcherDirectQueue = 3u;
					else
						g_room.launcherDirectQueue = 1u;
					++g_room.launcherDirectSeq;
					ok = true;
					EmitLog("[ForGlory:IPC] queue(mode=" + std::string(smash4_online::queue_mode_name(qmode)) +
						", mm=" + g_mmHost + ":" + std::to_string(g_mmPort) + ")");
				}
				else
				{
					err = "unknown queue mode";
				}
			}
			else
			{
				err = (kind == "queue") ? "unknown queue mode" : "unsupported join-room kind";
			}

			g_lastIpcStatus = ok ? "accepted" : "failed";
			g_lastIpcMsg = ok ? std::string{} : err;
			WriteGameStatusLocked(true);
		}

		// ---- Stage setup helpers ----
		void RebuildStageStepLocked()
		{
			if (!g_stage.active)
				return;
			const auto& pool = (g_stage.game == 1u) ? g_stage.starters : g_stage.counterpicks;
			if (pool.empty())
			{
				g_stage.decidedStage = 1u;
				return;
			}
			if (g_stage.game == 1u)
			{
				if (g_stage.stepIdx < g_stage.strikePattern.size())
				{
					g_stage.stepRemaining = g_stage.strikePattern[g_stage.stepIdx];
					g_stage.currentActor = (g_stage.stepIdx % 2u == 0u) ? 0 : 1;
				}
				else
				{
					g_stage.stepRemaining = 0u;
				}
			}
			else
			{
				if (g_stage.stepIdx == 0u && g_stage.bans > 0u)
				{
					g_stage.stepRemaining = g_stage.bans;
					g_stage.currentActor = (g_stage.winnerPrev <= 1u) ? static_cast<int>(g_stage.winnerPrev) : 0;
				}
				else
				{
					g_stage.stepRemaining = 1u;
					g_stage.currentActor = (g_stage.winnerPrev <= 1u) ? (1 - static_cast<int>(g_stage.winnerPrev)) : 1;
				}
			}
		}

		BrawlOnlineCore::StageSetupView BuildStageViewLocked()
		{
			BrawlOnlineCore::StageSetupView v{};
			v.active = g_stage.active;
			if (!v.active)
				return v;
			v.game = g_stage.game;
			v.anyonePicks = g_stage.anyonePicks;
			v.alternateStages = g_stage.alternateStages;
			v.struck = g_stage.struck;
			v.decidedStage = g_stage.decidedStage;
			v.page = (g_stage.game == 1u) ? g_stage.starters : g_stage.counterpicks;
			if (g_stage.dsr && g_stage.game > 1u && g_stage.currentActor >= 0 && g_stage.currentActor < 2)
			{
				if (g_stage.stepIdx > 0u || g_stage.bans == 0u)
					v.dsrLocked = g_stage.wonStages[g_stage.currentActor];
			}
			for (uint8_t s : v.page)
			{
				const bool isStruck = std::find(v.struck.begin(), v.struck.end(), s) != v.struck.end();
				const bool isDsr = std::find(v.dsrLocked.begin(), v.dsrLocked.end(), s) != v.dsrLocked.end();
				if (!isStruck && !isDsr)
					v.selectable.push_back(s);
			}
			if (v.decidedStage != 0xFFFFu)
			{
				v.type = BrawlOnlineCore::StageStepType::None;
				return v;
			}
			v.actorSlot = g_stage.currentActor;
			v.myTurn = g_stage.anyonePicks || (g_stage.currentActor == g_stage.localPort);
			v.count = g_stage.stepRemaining;
			if (g_stage.game == 1u)
			{
				v.type = BrawlOnlineCore::StageStepType::Strike;
				v.isStriking = true;
			}
			else if (g_stage.stepIdx == 0u && g_stage.bans > 0u)
			{
				v.type = BrawlOnlineCore::StageStepType::Ban;
				v.isStriking = true;
			}
			else
			{
				v.type = BrawlOnlineCore::StageStepType::Pick;
				v.isStriking = false;
			}
			return v;
		}
	} // namespace

	bool IsActive() noexcept { return g_active.load(std::memory_order_acquire); }
	void SetActive(bool active) noexcept { g_active.store(active, std::memory_order_release); }

	void SetActiveManifestSha256(const std::array<uint8_t, 32>& sha256) noexcept
	{
		std::lock_guard lk(g_mtx);
		g_activeManifestSha256 = sha256;
	}

	std::array<uint8_t, 32> GetActiveManifestSha256() noexcept
	{
		std::lock_guard lk(g_mtx);
		return g_activeManifestSha256;
	}

	void ConfigureDelayPolicy(const DelayPolicyConfig& policy) noexcept
	{
		g_transport.ConfigureDelayPolicy(policy);
	}

	DelayPolicyConfig GetDelayPolicy() noexcept
	{
		return g_transport.ActiveDelayPolicy();
	}

	Rollback::ITransportAdapter* GetTransportAdapter() noexcept
	{
		return &g_transport;
	}

	bool ConfigureWiiuNetHandover(const BrawlOnlineCore::MatchHandover& handover,
	                              uint8_t gcSlotMask,
	                              std::string* errOut)
	{
		std::lock_guard lk(g_mtx);
		if (g_hasStoredHandoverPlan && g_hasStoredAssignment && !handover.matchId.empty())
		{
			const bool idMatches =
				(!g_storedAssignment.canonical_match_id.empty() && handover.matchId == g_storedAssignment.canonical_match_id) ||
				(handover.matchId == std::to_string(g_storedAssignment.match_id));
			if (idMatches)
			{
				return g_transport.ConfigureFromPlan(
					g_storedHandoverPlan,
					g_storedAssignment.relay_expiry_s,
					g_storedAssignment.connect_token,
					gcSlotMask,
					&g_portRes,
					errOut);
			}
		}
		return g_transport.ConfigureFromHandover(handover, g_activeManifestSha256, gcSlotMask, &g_portRes, errOut);
	}

	void DisconnectWiiuNetHandover() noexcept
	{
		g_transport.DisconnectHandover();
	}

	void PollLauncherIpcNow()
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return;
		PollJoinRoomIpcLocked(true);
		FlushAndPumpMmLocked();
	}

	void WriteGameStatusNow()
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return;
		WriteGameStatusLocked(true);
	}

	void SetCurrentSceneName(const std::string& sceneName)
	{
		std::lock_guard lk(g_mtx);
		if (g_currentScene != sceneName)
		{
			g_currentScene = sceneName;
			if (g_initialized)
				WriteGameStatusLocked(true);
		}
	}

	uint64_t GetMmPacketsSent() noexcept { return g_mmSock.TxCount(); }
	uint64_t GetMmPacketsReceived() noexcept { return g_mmSock.RxCount(); }

	std::string GetLastIpcStatus()
	{
		std::lock_guard lk(g_mtx);
		return g_lastIpcStatus;
	}

	void GetActiveMmEndpoint(std::string& hostOut, uint16_t& portOut)
	{
		std::lock_guard lk(g_mtx);
		hostOut = g_mmHost;
		portOut = g_mmPort;
	}

	void Init(const std::string& onlineDir, const std::string& mmHost, uint16_t mmPort,
	          const std::string& accountsUrl, BrawlOnlineCore::HostCallbacks callbacks)
	{
		{
			std::lock_guard cbLk(g_cbMtx);
			g_callbacks = std::move(callbacks);
		}
		std::lock_guard lk(g_mtx);
		g_onlineDir = onlineDir.empty() ? std::filesystem::path{} : std::filesystem::path(onlineDir);
		g_mmHost = kDefaultMmHost;
		g_mmPort = kDefaultMmPort;
		g_mmHostExplicit = false;
		g_mmPortExplicit = false;
		g_accountsUrl = accountsUrl.empty() ? std::string(kDefaultAccountsUrl) : accountsUrl;
		g_region = kDefaultRegion;
		g_relayOnly = ParseEnvBool4Glory("RELAY_ONLY", false);
		g_userJsonLoaded = false;
		g_userIdentity = {};
		g_hasStoredAssignment = false;
		g_hasStoredHandoverPlan = false;
		g_handoverConsumed = false;
		g_lastSearchError.clear();
		g_directAutoCreatePending = false;
		g_activeDirectCode.clear();
		g_room = BrawlOnlineCore::RoomSnapshot{};
		g_room.slots.resize(4u);
		g_roomMatchStartRequested = false;
		g_ipcAutoStartRoomHost = false;
		g_roomCreatedAtMs = 0u;
		g_roomScreen = 1u;

		// Precedence: CLI / caller non-default arg & FORGLORY_MM_* env vars strictly override user.json.
		if (!mmHost.empty() && mmHost != kDefaultMmHost)
		{
			g_mmHost = mmHost;
			g_mmHostExplicit = true;
		}
		if (mmPort != 0u && mmPort != kDefaultMmPort)
		{
			g_mmPort = mmPort;
			g_mmPortExplicit = true;
		}
		if (const char* mmEnv = LookupEnv4Glory("MM_SERVER"))
		{
			std::string h;
			uint16_t p = kDefaultMmPort;
			if (ParseHostPort(mmEnv, h, p, kDefaultMmPort))
			{
				if (!g_mmHostExplicit)
				{
					g_mmHost = h;
					g_mmHostExplicit = true;
				}
				if (!g_mmPortExplicit)
				{
					g_mmPort = p;
					g_mmPortExplicit = true;
				}
			}
		}
		if (const char* hostEnv = LookupEnv4Glory("MM_HOST"); hostEnv && hostEnv[0])
		{
			if (!g_mmHostExplicit)
			{
				g_mmHost = TrimAscii(hostEnv);
				g_mmHostExplicit = true;
			}
		}
		if (const char* portEnv = LookupEnv4Glory("MM_PORT"); portEnv && portEnv[0])
		{
			const unsigned long p = std::strtoul(portEnv, nullptr, 10);
			if (p >= 1ul && p <= 65535ul && !g_mmPortExplicit)
			{
				g_mmPort = static_cast<uint16_t>(p);
				g_mmPortExplicit = true;
			}
		}

		ParseUserJsonFileLocked(true);

		if (const char* regEnv = LookupEnv4Glory("REGION"); regEnv && regEnv[0])
			g_region = TrimAscii(regEnv);
		if (g_mmHost == "127.0.0.1" || g_mmHost == "::1" || g_mmHost == "localhost")
			g_region = "local";

		g_clientId = GenerateClientId(g_userIdentity.uid_str, g_userIdentity.effective_player_tag());

		// Delay policy from env (auto/fixed 0..6f)
		const char* delayModeEnv = LookupEnv4Glory("DELAY_MODE");
		const char* autoProfileEnv = LookupEnv4Glory("AUTO_DELAY_PROFILE");
		if (!autoProfileEnv || !autoProfileEnv[0])
			autoProfileEnv = LookupEnv4Glory("DELAY_PROFILE");
		const char* fgDelayEnv = LookupEnv4Glory("INPUT_DELAY");
		const char* cemuDelayEnv = std::getenv("CEMU_NET_DELAY");
		const DelayPolicyConfig delayPol = ResolveDelayPolicy(
			delayModeEnv ? std::string_view(delayModeEnv) : std::string_view{},
			autoProfileEnv ? std::string_view(autoProfileEnv) : std::string_view{},
			fgDelayEnv ? std::string_view(fgDelayEnv) : std::string_view{},
			cemuDelayEnv ? std::string_view(cemuDelayEnv) : std::string_view{},
			std::nullopt);
		g_transport.ConfigureDelayPolicy(delayPol);

		g_mmClient.reset();
		(void)g_mmSock.ConfigureEndpoint(g_mmHost, g_mmPort);
		(void)g_mmSock.EnsureOpen();
		ConfigureMmClientLocked();
		g_initialized = true;
		WriteGameStatusLocked(true);
	}

	void Shutdown()
	{
		std::lock_guard lk(g_mtx);
		g_mmClient.reset();
		g_mmSock.Close();
		g_portRes.Release();
		g_transport.DisconnectHandover();
		g_replayRecorder.reset();
		g_replayRecording = false;
		g_stage = {};
		g_room = {};
		g_directAutoCreatePending = false;
		g_activeDirectCode.clear();
		g_roomMatchStartRequested = false;
		g_ipcAutoStartRoomHost = false;
		g_hasStoredAssignment = false;
		g_hasStoredHandoverPlan = false;
		g_handoverConsumed = false;
		g_mmHostExplicit = false;
		g_mmPortExplicit = false;
		g_roomScreen = 1u;
		g_initialized = false;
	}

	BrawlOnlineCore::AccountInfo GetAccountInfo()
	{
		std::lock_guard lk(g_mtx);
		ParseUserJsonFileLocked(false);
		BrawlOnlineCore::AccountInfo info{};
		info.loggedIn = g_userIdentity.present;
		info.uid = g_userIdentity.uid_str;
		info.displayName = g_userIdentity.display_name;
		info.connectCode = g_userIdentity.connect_code;
		return info;
	}

	bool StartSearch(BrawlOnlineCore::SearchMode mode, const std::string& connectCode)
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return false;
		ParseUserJsonFileLocked(false);

		uint8_t maxPlayers = 2u;
		const auto qmode = SearchModeToQueueMode(mode, maxPlayers);
		const auto pol = smash4_online::resolve_wave1_queue_gate_policy(g_activeManifestSha256, nullptr);
		std::string gateNotice;
		if (!smash4_online::evaluate_wave1_queue_gate(qmode, pol, gateNotice))
		{
			g_lastSearchError = gateNotice;
			return false;
		}

		g_searchMode = mode;
		g_searchConnectCode = smash4_online::persistence::normalize_connect_code(connectCode);
		g_lastSearchError.clear();
		g_directAutoCreatePending = false;
		g_activeDirectCode.clear();
		g_ipcAutoStartRoomHost = false;
		g_roomMatchStartRequested = false;
		g_hasStoredAssignment = false;
		g_hasStoredHandoverPlan = false;
		g_handoverConsumed = false;

		if (g_mmClient.state() != smash4_online::MatchmakingState::kIdle)
			g_mmClient.reset();
		(void)g_mmSock.EnsureOpen();
		ConfigureMmClientLocked();

		std::string err;
		bool ok = false;
		if (mode == BrawlOnlineCore::SearchMode::Direct && !g_searchConnectCode.empty())
		{
			g_directAutoCreatePending = true;
			g_activeDirectCode = g_searchConnectCode;
			ok = g_mmClient.join_room(g_searchConnectCode, &err);
		}
		else
		{
			ok = g_mmClient.join_queue(qmode, maxPlayers, &err);
		}

		if (!ok)
		{
			g_directAutoCreatePending = false;
			g_activeDirectCode.clear();
			g_lastSearchError = err.empty() ? g_mmClient.last_error_notice() : err;
			return false;
		}
		FlushAndPumpMmLocked();
		WriteGameStatusLocked(true);
		return true;
	}

	void CancelSearch()
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return;
		if (g_mmClient.state() == smash4_online::MatchmakingState::kInRoom)
			(void)g_mmClient.leave_room();
		else
			(void)g_mmClient.cancel_queue();
		FlushAndPumpMmLocked();
		g_directAutoCreatePending = false;
		g_activeDirectCode.clear();
		g_ipcAutoStartRoomHost = false;
		g_roomMatchStartRequested = false;
		g_room.inRoom = false;
		g_room.joining = false;
		g_room.code.clear();
		g_room.statusText.clear();
		g_lastSearchError.clear();
		g_hasStoredAssignment = false;
		g_hasStoredHandoverPlan = false;
		g_handoverConsumed = false;
		WriteGameStatusLocked(true);
	}

	BrawlOnlineCore::SearchStatus GetSearchStatus()
	{
		// Read-only cached snapshot under g_mtx: NEVER pump UDP or trigger DNS getaddrinfo()
		// here because GetSearchStatus() is called from the Vulkan overlay render thread!
		std::lock_guard lk(g_mtx);
		BrawlOnlineCore::SearchStatus out{};
		out.mode = g_searchMode;
		if (!g_initialized)
			return out;
		out.localPort = g_portRes.Port();
		out.ticketCount = static_cast<int>(g_mmClient.queue_ticket());
		switch (g_mmClient.state())
		{
		case smash4_online::MatchmakingState::kIdle:
			out.state = BrawlOnlineCore::SearchState::Idle;
			break;
		case smash4_online::MatchmakingState::kQueuing:
			out.state = BrawlOnlineCore::SearchState::Matchmaking;
			break;
		case smash4_online::MatchmakingState::kInRoom:
			out.state = (g_searchMode == BrawlOnlineCore::SearchMode::Direct)
				? BrawlOnlineCore::SearchState::Matchmaking
				: BrawlOnlineCore::SearchState::Idle;
			break;
		case smash4_online::MatchmakingState::kMatchFound:
			out.state = BrawlOnlineCore::SearchState::ConnectionSuccess;
			if (g_hasStoredAssignment)
				out.match = BuildBrawlHandoverFromAssignmentLocked(g_storedAssignment);
			break;
		case smash4_online::MatchmakingState::kFailed:
			out.state = BrawlOnlineCore::SearchState::ErrorEncountered;
			out.errorMessage = g_lastSearchError.empty() ? g_mmClient.last_error_notice() : g_lastSearchError;
			break;
		}
		return out;
	}

	bool TakeCompletedMatch(BrawlOnlineCore::MatchHandover& out)
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return false;
		FlushAndPumpMmLocked();
		if (!g_hasStoredAssignment || g_handoverConsumed)
			return false;
		out = BuildBrawlHandoverFromAssignmentLocked(g_storedAssignment);
		// Release the IPv4 reservation socket immediately (keeping m_port recorded) so Windows Winsock
		// never steals inbound IPv4 S4MS/S4SK/S4PG/S4SS/S4CP UDP datagrams from PeerUdpSocket's dual-stack bind.
		(void)g_portRes.ReleaseForBind();
		g_handoverConsumed = true;
		return true;
	}

	std::optional<std::string> NormalizeRoomCode(const std::string& raw)
	{
		std::string norm;
		if (smash4_online::normalize_room_code(raw, norm))
			return norm;
		return std::nullopt;
	}

	std::optional<std::string> NormalizeConnectCode(const std::string& raw)
	{
		std::string norm;
		if (smash4_online::parse_connect_code(raw, norm))
			return norm;
		return std::nullopt;
	}

	bool RoomCreate(bool isPublic, bool teams)
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return false;
		ParseUserJsonFileLocked(false);
		(void)g_mmSock.EnsureOpen();
		ConfigureMmClientLocked();
		const std::string preferred = smash4_online::generate_room_code(MonotonicNowMs() ^ g_clientId);
		std::string err;
		if (!g_mmClient.create_room(preferred, 4u, !isPublic, &err))
		{
			g_room.error = true;
			g_room.statusText = err.empty() ? g_mmClient.last_error_notice() : err;
			return false;
		}
		g_room.isPublic = isPublic;
		g_room.visibility = isPublic ? BrawlOnlineCore::RoomVisibility::Public : BrawlOnlineCore::RoomVisibility::Private;
		g_room.teams = teams;
		g_room.teamsMode = teams ? BrawlOnlineCore::RoomTeamsMode::Teams : BrawlOnlineCore::RoomTeamsMode::Ffa;
		InitRoomSlotsLocked(4u, true, g_mmClient.room_code().empty() ? preferred : g_mmClient.room_code());
		FlushAndPumpMmLocked();
		WriteGameStatusLocked(true);
		return true;
	}

	bool RoomCreateTwosParty()
	{
		return RoomCreate(false, true);
	}

	bool RoomJoin(const std::string& roomCode, std::string* errorOut)
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
		{
			if (errorOut) *errorOut = "4Glory backend not initialized";
			return false;
		}
		ParseUserJsonFileLocked(false);
		std::string norm;
		if (!smash4_online::normalize_room_code(roomCode, norm))
		{
			if (errorOut) *errorOut = "Invalid 4-letter room code";
			return false;
		}
		(void)g_mmSock.EnsureOpen();
		ConfigureMmClientLocked();
		std::string err;
		if (!g_mmClient.join_room(norm, &err))
		{
			if (errorOut) *errorOut = err.empty() ? g_mmClient.last_error_notice() : err;
			return false;
		}
		InitRoomSlotsLocked(4u, false, norm);
		FlushAndPumpMmLocked();
		WriteGameStatusLocked(true);
		return true;
	}

	bool RoomLeave()
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return false;
		(void)g_mmClient.leave_room();
		FlushAndPumpMmLocked();
		g_roomMatchStartRequested = false;
		g_ipcAutoStartRoomHost = false;
		g_directAutoCreatePending = false;
		g_activeDirectCode.clear();
		g_room.inRoom = false;
		g_room.joining = false;
		g_room.code.clear();
		g_room.statusText.clear();
		const uint8_t sJoin = g_room.launcherJoinSeq;
		const uint8_t sCreate = g_room.launcherCreateSeq;
		const uint8_t sDirect = g_room.launcherDirectSeq;
		g_room = BrawlOnlineCore::RoomSnapshot{};
		g_room.slots.resize(4u);
		g_room.launcherJoinSeq = sJoin;
		g_room.launcherCreateSeq = sCreate;
		g_room.launcherDirectSeq = sDirect;
		WriteGameStatusLocked(true);
		return true;
	}

	bool RoomSetSlot(int slot0to3, bool open)
	{
		std::lock_guard lk(g_mtx);
		if (!g_room.inRoom || !g_room.isHost || slot0to3 < 0 || slot0to3 >= 4)
			return false;
		if (g_room.slots.size() < 4u)
			g_room.slots.resize(4u);
		g_room.slots[slot0to3].open = open;
		if (!open && slot0to3 != g_room.localSlot)
			g_room.slots[slot0to3].occupied = false;
		return true;
	}

	bool RoomSetTeamsMode(BrawlOnlineCore::RoomTeamsMode mode)
	{
		std::lock_guard lk(g_mtx);
		if (!g_room.inRoom || !g_room.isHost)
			return false;
		g_room.teamsMode = mode;
		g_room.teams = (mode != BrawlOnlineCore::RoomTeamsMode::Ffa);
		g_room.teamColors = (mode == BrawlOnlineCore::RoomTeamsMode::Teams || mode == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
		g_room.randomTeams = (mode == BrawlOnlineCore::RoomTeamsMode::RandomTeams || mode == BrawlOnlineCore::RoomTeamsMode::RainbowRandom);
		return true;
	}

	bool RoomSetTeams(bool teams)
	{
		return ForGloryOnline::CoreBackend::RoomSetTeamsMode(
			teams ? BrawlOnlineCore::RoomTeamsMode::Teams : BrawlOnlineCore::RoomTeamsMode::Ffa);
	}

	bool RoomSetVisibility(BrawlOnlineCore::RoomVisibility vis)
	{
		std::lock_guard lk(g_mtx);
		if (!g_room.inRoom || !g_room.isHost)
			return false;
		g_room.visibility = vis;
		g_room.isPublic = (vis == BrawlOnlineCore::RoomVisibility::Public);
		g_room.friendsOnly = (vis == BrawlOnlineCore::RoomVisibility::Friends);
		g_room.inviteOnly = (vis == BrawlOnlineCore::RoomVisibility::Invite);
		return true;
	}

	bool RoomSetPublic(bool isPublic)
	{
		return ForGloryOnline::CoreBackend::RoomSetVisibility(
			isPublic ? BrawlOnlineCore::RoomVisibility::Public : BrawlOnlineCore::RoomVisibility::Private);
	}

	bool RoomSetTeamColor(uint8_t team0to2)
	{
		std::lock_guard lk(g_mtx);
		if (!g_room.inRoom || g_room.localSlot < 0 || g_room.localSlot >= 4)
			return false;
		if (g_room.slots.size() < 4u)
			g_room.slots.resize(4u);
		g_room.slots[g_room.localSlot].team = static_cast<uint8_t>(std::min<uint8_t>(team0to2, 2u));
		return true;
	}

	bool RoomSetSitOut(int slot0to3, bool sitOut)
	{
		std::lock_guard lk(g_mtx);
		if (!g_room.inRoom || slot0to3 < 0 || slot0to3 >= 4)
			return false;
		if (g_room.slots.size() < 4u)
			g_room.slots.resize(4u);
		g_room.slots[slot0to3].sittingOut = sitOut;
		return true;
	}

	void RoomSetLocalLock(bool ready, uint32_t game, uint8_t fighterId, uint8_t costumeId, uint8_t /*stocks*/)
	{
		std::lock_guard lk(g_mtx);
		if (!g_room.inRoom || g_room.localSlot < 0 || g_room.localSlot >= 4)
			return;
		if (g_room.slots.size() < 4u)
			g_room.slots.resize(4u);
		auto& sl = g_room.slots[g_room.localSlot];
		sl.ready = ready;
		sl.fighterId = fighterId;
		sl.costumeId = costumeId;
		g_room.gameNumber = std::max<uint32_t>(1u, game);
		if (ready && g_room.isHost)
			g_roomMatchStartRequested = true;
		else if (!ready)
			g_roomMatchStartRequested = false;
	}

	void RoomSetScreen(uint8_t screen)
	{
		std::lock_guard lk(g_mtx);
		if (g_roomScreen != screen)
		{
			g_roomScreen = screen;
			if (g_initialized)
				WriteGameStatusLocked(true);
		}
	}

	void RoomSetScene(const std::string& scene)
	{
		SetCurrentSceneName(scene);
	}

	bool RoomSetRules(const BrawlOnlineCore::RoomRulesSnapshot& rules)
	{
		std::lock_guard lk(g_mtx);
		g_room.rules = rules;
		g_room.rules.valid = true;
		return true;
	}

	bool RoomSetBestOf(uint8_t bestOf)
	{
		std::lock_guard lk(g_mtx);
		g_room.ruleset.bestOf = bestOf;
		return true;
	}

	bool RoomSetFormat(const std::string& stageChoice, const std::vector<uint8_t>& strikes,
	                   uint8_t bans, bool dsr, bool alternateStages)
	{
		std::lock_guard lk(g_mtx);
		g_room.ruleset.stageChoice = stageChoice;
		g_room.ruleset.strikes = strikes;
		g_room.ruleset.bans = bans;
		g_room.ruleset.dsr = dsr;
		g_room.ruleset.alternateStages = alternateStages;
		return true;
	}

	bool RoomSetStages(const std::vector<uint16_t>& starters, const std::vector<uint16_t>& counterpicks,
	                   const std::string& stageChoice)
	{
		std::lock_guard lk(g_mtx);
		g_room.ruleset.starters = starters;
		g_room.ruleset.counterpicks = counterpicks;
		if (!stageChoice.empty())
			g_room.ruleset.stageChoice = stageChoice;
		return true;
	}

	bool RoomSetRuleset(const std::string& code)
	{
		std::lock_guard lk(g_mtx);
		g_room.ruleset.code = code;
		return true;
	}

	bool RoomSetAction(bool /*resume*/) { return true; }
	void RoomRequestRulesetList() {}
	std::vector<BrawlOnlineCore::RoomRulesetEntry> RoomGetRulesetList() { return {}; }
	void RoomReportSetGame(uint32_t /*setGame*/, uint8_t /*winnerSide*/, uint16_t /*stageId*/) {}

	void GameAliveBeat()
	{
		std::lock_guard lk(g_mtx);
		if (!g_initialized)
			return;
		FlushAndPumpMmLocked();
		PollJoinRoomIpcLocked(false);
		WriteGameStatusLocked(false);
	}

	void NotifyMatchSessionEnded()
	{
		std::lock_guard lk(g_mtx);
		g_transport.DisconnectHandover();
		g_mmClient.reset();
		g_hasStoredAssignment = false;
		g_hasStoredHandoverPlan = false;
		g_handoverConsumed = false;
		g_roomMatchStartRequested = false;
		g_ipcAutoStartRoomHost = false;
		g_directAutoCreatePending = false;
		g_activeDirectCode.clear();
		g_room.inRoom = false;
		g_room.joining = false;
		g_room.code.clear();
		g_room.statusText.clear();
		if (g_initialized)
		{
			ConfigureMmClientLocked();
			WriteGameStatusLocked(true);
		}
	}

	BrawlOnlineCore::RoomSnapshot GetRoomSnapshot()
	{
		std::lock_guard lk(g_mtx);
		if (g_initialized)
		{
			PollJoinRoomIpcLocked(false);
			FlushAndPumpMmLocked();
			WriteGameStatusLocked(false);
		}
		return g_room;
	}

	// ---- Stage Setup ----
	void StageSetupBegin(int localPort, const std::vector<uint16_t>& starters,
	                     const std::vector<uint16_t>& counterpicks)
	{
		StageSetupBeginCustom(localPort, 3u, starters, counterpicks, { 1u, 2u, 1u }, 2u, true, false, false);
	}

	void StageSetupBeginCustom(int localPort, uint8_t bestOf,
	                           const std::vector<uint16_t>& starters,
	                           const std::vector<uint16_t>& counterpicks,
	                           const std::vector<uint8_t>& strikes,
	                           uint8_t bans, bool dsr, bool anyonePicks, bool alternateStages)
	{
		std::lock_guard lk(g_mtx);
		g_stage = {};
		g_stage.active = true;
		g_stage.localPort = std::clamp(localPort, 0, 3);
		g_stage.bestOf = bestOf;
		g_stage.bans = bans;
		g_stage.dsr = dsr;
		g_stage.anyonePicks = anyonePicks;
		g_stage.alternateStages = alternateStages;
		if (!starters.empty())
		{
			g_stage.starters.clear();
			for (uint16_t s : starters)
				g_stage.starters.push_back(static_cast<uint8_t>(s & 0xFFu));
		}
		if (!counterpicks.empty())
		{
			g_stage.counterpicks.clear();
			for (uint16_t s : counterpicks)
				g_stage.counterpicks.push_back(static_cast<uint8_t>(s & 0xFFu));
		}
		if (!strikes.empty())
			g_stage.strikePattern = strikes;
		RebuildStageStepLocked();
	}

	void StageSetupEnd()
	{
		std::lock_guard lk(g_mtx);
		g_stage = {};
	}

	bool StageSetupIsActive()
	{
		std::lock_guard lk(g_mtx);
		return g_stage.active;
	}

	bool StageSetupSetDone()
	{
		std::lock_guard lk(g_mtx);
		return g_stage.setDone;
	}

	bool StageSetupAct(uint8_t stageId)
	{
		std::lock_guard lk(g_mtx);
		if (!g_stage.active || g_stage.decidedStage != 0xFFFFu)
			return false;
		const auto view = BuildStageViewLocked();
		if (!view.myTurn)
			return false;
		if (std::find(view.selectable.begin(), view.selectable.end(), stageId) == view.selectable.end())
			return false;
		g_stage.actions.push_back({ static_cast<uint8_t>(g_stage.currentActor), stageId });
		if (view.type == BrawlOnlineCore::StageStepType::Pick)
		{
			g_stage.decidedStage = stageId;
			return true;
		}
		g_stage.struck.push_back(stageId);
		if (g_stage.stepRemaining > 0u)
			--g_stage.stepRemaining;
		if (g_stage.stepRemaining == 0u)
		{
			++g_stage.stepIdx;
			RebuildStageStepLocked();
		}
		const auto after = BuildStageViewLocked();
		if (after.selectable.size() == 1u && g_stage.game == 1u)
			g_stage.decidedStage = after.selectable[0];
		return true;
	}

	bool StageSetupSyncRemoteAction(int actorSlot, uint8_t stageId)
	{
		std::lock_guard lk(g_mtx);
		if (!g_stage.active || g_stage.decidedStage != 0xFFFFu)
			return false;
		if (!g_stage.anyonePicks && actorSlot != g_stage.currentActor)
			return false;
		const auto view = BuildStageViewLocked();
		if (std::find(view.selectable.begin(), view.selectable.end(), stageId) == view.selectable.end())
			return false;
		g_stage.actions.push_back({ static_cast<uint8_t>(actorSlot), stageId });
		if (view.type == BrawlOnlineCore::StageStepType::Pick)
		{
			g_stage.decidedStage = stageId;
			return true;
		}
		g_stage.struck.push_back(stageId);
		if (g_stage.stepRemaining > 0u)
			--g_stage.stepRemaining;
		if (g_stage.stepRemaining == 0u)
		{
			++g_stage.stepIdx;
			RebuildStageStepLocked();
		}
		const auto after = BuildStageViewLocked();
		if (after.selectable.size() == 1u && g_stage.game == 1u)
			g_stage.decidedStage = after.selectable[0];
		return true;
	}

	std::vector<uint8_t> StageSetupGetStruckStages()
	{
		std::lock_guard lk(g_mtx);
		return g_stage.struck;
	}

	std::vector<BrawlOnlineCore::StageSetupAction> StageSetupGetActions()
	{
		std::lock_guard lk(g_mtx);
		return g_stage.actions;
	}

	void StageSetupOnGameResult(uint8_t winnerPort, uint16_t stageId)
	{
		std::lock_guard lk(g_mtx);
		if (!g_stage.active)
			return;
		if (winnerPort < 2u)
			g_stage.wonStages[winnerPort].push_back(static_cast<uint8_t>(stageId & 0xFFu));
		g_stage.winnerPrev = winnerPort;
		++g_stage.game;
		g_stage.stepIdx = 0u;
		g_stage.struck.clear();
		g_stage.actions.clear();
		g_stage.decidedStage = 0xFFFFu;
		if (g_stage.bestOf > 0u)
		{
			const size_t need = static_cast<size_t>(g_stage.bestOf / 2u + 1u);
			if (g_stage.wonStages[0].size() >= need || g_stage.wonStages[1].size() >= need)
				g_stage.setDone = true;
		}
		RebuildStageStepLocked();
	}

	void StageSetupOnGameNotCounted()
	{
		std::lock_guard lk(g_mtx);
		g_stage.decidedStage = 0xFFFFu;
	}

	void StageSetupOnGameDesyncRestart(uint16_t stageId)
	{
		std::lock_guard lk(g_mtx);
		g_stage.decidedStage = stageId;
	}

	BrawlOnlineCore::StageSetupView StageSetupCurrent()
	{
		std::lock_guard lk(g_mtx);
		return BuildStageViewLocked();
	}

	// ---- Ranked ----
	void RankedOnSessionStart(const BrawlOnlineCore::MatchHandover&)
	{
		std::lock_guard lk(g_mtx);
		g_rankedSetOver = false;
		g_rankedEndNotice.clear();
	}
	void RankedOnStageSelect() {}
	void RankedOnGameResult(const BrawlOnlineCore::ReportedGameResult&) {}
	void RankedOnPeerGone(bool) {}
	void RankedOnPingDeclined() {}
	void RankedOnSearch() {}
	void RankedOnCleanup()
	{
		std::lock_guard lk(g_mtx);
		g_rankedSetOver = false;
		g_rankedEndNotice.clear();
	}
	bool RankedIsSetOver()
	{
		std::lock_guard lk(g_mtx);
		return g_rankedSetOver;
	}
	std::string RankedTakeEndNotice()
	{
		std::lock_guard lk(g_mtx);
		std::string s = std::move(g_rankedEndNotice);
		g_rankedEndNotice.clear();
		return s;
	}
	BrawlOnlineCore::RankedRankInfo GetRankedRankInfo() { return {}; }

	// ---- Chat & QuickChat ----
	bool ChatSend(const std::string& text)
	{
		std::lock_guard lk(g_mtx);
		if (text.empty())
			return false;
		BrawlOnlineCore::ChatMessageView m{};
		m.id = g_nextChatMsgId++;
		m.kind = 1u;
		m.sender = g_userIdentity.effective_player_tag();
		m.text = text;
		g_chatLines.push_back(std::move(m));
		if (g_chatLines.size() > 32u)
			g_chatLines.erase(g_chatLines.begin());
		++g_chatSerial;
		return true;
	}

	BrawlOnlineCore::ChatViewSnapshot ChatGetView(uint64_t knownSerial, bool& changedOut)
	{
		std::lock_guard lk(g_mtx);
		changedOut = (g_chatSerial != knownSerial);
		BrawlOnlineCore::ChatViewSnapshot snap{};
		snap.active = g_room.inRoom;
		snap.isRoom = g_room.inRoom;
		snap.serial = g_chatSerial;
		snap.title = g_room.inRoom ? ("Room " + g_room.code) : "4Glory Chat";
		snap.recentLines = g_chatLines;
		return snap;
	}

	void ChatAddNotice(const std::string& text)
	{
		std::lock_guard lk(g_mtx);
		if (text.empty())
			return;
		BrawlOnlineCore::ChatMessageView m{};
		m.id = g_nextChatMsgId++;
		m.kind = 2u;
		m.text = text;
		g_chatLines.push_back(std::move(m));
		if (g_chatLines.size() > 32u)
			g_chatLines.erase(g_chatLines.begin());
		++g_chatSerial;
	}

	void ChatLeaveMatchGroup()
	{
		std::lock_guard lk(g_mtx);
		g_chatLines.clear();
		++g_chatSerial;
	}

	void QuickChatSetOnCss(bool onCss)
	{
		std::lock_guard lk(g_mtx);
		g_qcOnCss = onCss;
	}

	void QuickChatSetDefaultPhrasesIfEmpty()
	{
		std::lock_guard lk(g_mtx);
		if (!g_qcPhrases.empty())
			return;
		g_qcPhrases = {
			"ggs", "one more", "brb", "good luck",
			"well played", "my b", "wait a sec", "last game",
			"nice!", "lol", "whoa", "oof",
			"ready!", "switch chars", "run it back", "thanks!"
		};
	}

	void QuickChatFilterPad(int, uint16_t*) {}

	BrawlOnlineCore::QuickChatView QuickChatTick(std::string& sentTextOut)
	{
		std::lock_guard lk(g_mtx);
		sentTextOut.clear();
		BrawlOnlineCore::QuickChatView v{};
		v.messages = g_qcPhrases;
		return v;
	}

	bool QuickChatSendDirect(uint8_t group, uint8_t dir, std::string& sentTextOut)
	{
		QuickChatSetDefaultPhrasesIfEmpty();
		std::string phrase;
		{
			std::lock_guard lk(g_mtx);
			const size_t idx = static_cast<size_t>(group) * 4u + static_cast<size_t>(dir);
			if (idx >= g_qcPhrases.size())
				return false;
			phrase = g_qcPhrases[idx];
		}
		sentTextOut = phrase;
		return ChatSend(phrase);
	}

	// ---- Persistent RecentCodes (direct-codes.json) ----
	void RecentCodesAdd(const std::string& uid, const std::string& code)
	{
		std::lock_guard lk(g_mtx);
		if (g_onlineDir.empty())
			return;
		const std::string norm = smash4_online::persistence::normalize_connect_code(code);
		if (norm.empty())
			return;
		const std::string effUid = uid.empty() ? g_userIdentity.uid_str : uid;
		auto list = smash4_online::persistence::load_direct_codes(g_onlineDir, effUid);
		list.erase(std::remove(list.begin(), list.end(), norm), list.end());
		list.insert(list.begin(), norm);
		if (list.size() > 32u)
			list.resize(32u);
		(void)smash4_online::persistence::save_direct_codes(g_onlineDir, effUid, list);
	}

	std::vector<std::string> RecentCodesList(const std::string& uid)
	{
		std::lock_guard lk(g_mtx);
		if (g_onlineDir.empty())
			return {};
		const std::string effUid = uid.empty() ? g_userIdentity.uid_str : uid;
		return smash4_online::persistence::load_direct_codes(g_onlineDir, effUid);
	}

	BrawlOnlineCore::RecentCodeSuggestion RecentCodesSuggest(const std::string& uid, const std::string& prefix,
	                                                         uint32_t index, uint8_t scroll)
	{
		BrawlOnlineCore::RecentCodeSuggestion out{};
		const auto all = RecentCodesList(uid);
		if (all.empty())
			return out;
		const std::string normPrefix = smash4_online::persistence::normalize_connect_code(prefix);
		std::vector<std::string> matches;
		for (const auto& c : all)
		{
			if (normPrefix.empty() || c.rfind(normPrefix, 0) == 0)
				matches.push_back(c);
		}
		if (matches.empty())
			return out;
		uint32_t idx = index % static_cast<uint32_t>(matches.size());
		if (scroll == 1u)
			idx = (idx + 1u) % static_cast<uint32_t>(matches.size());
		else if (scroll == 2u)
			idx = (idx == 0u) ? static_cast<uint32_t>(matches.size() - 1u) : (idx - 1u);
		else if (scroll == 3u)
			idx = 0u;
		out.found = true;
		out.index = idx;
		out.code = matches[idx];
		return out;
	}

	// ---- Spectate ----
	void SpectateBeginGame(const std::string&, uint32_t, bool) {}
	void SpectateEndGame() {}
	void SpectateAbortWatch() {}
	BrawlOnlineCore::SpectateStatus GetSpectateStatus() { return {}; }

	// ---- .sm4rep v2 Replay Recording & Playback ----
	bool ReplayBeginGame(const BrawlOnlineCore::ReplaySessionMeta& meta)
	{
		std::lock_guard lk(g_mtx);
		smash4_online::ReplayMatchMeta rm{};
		rm.format_version = smash4_online::kSm4RepVersionV2;
		rm.sim_version = smash4_online::kSm4RepSimVersion;
		rm.engine_version = smash4_online::kSm4RepEngineVersion;
		rm.mod_abi_version = smash4_online::kSm4RepModAbiVersion;
		rm.game_version = smash4_online::kSmash4GameVersionV304;
		rm.start_unix_ms = UnixNowMs();
		rm.manifest_sha256 = g_activeManifestSha256;
		rm.match_id_str = meta.matchId.substr(0u, 36u);
		rm.match_index = meta.gameNumber;
		rm.num_players = 2u;
		rm.local_slot = 0u;
		rm.netplay_mode = smash4_online::ReplayNetplayMode::kUnranked;

		// Parse MatchSetup JSON from Smash4Replay::SerializeMatchSetupJson into canonical S4MS metadata
		// so ReplayLoadForPlayback reconstructs setupJson accurately for Smash4Replay::StartReplayPlayback.
		if (!meta.setupJson.empty())
		{
			picojson::value sv;
			if (picojson::parse(sv, meta.setupJson).empty() && sv.is<picojson::object>())
			{
				const auto& o = sv.get<picojson::object>();
				auto num = [&](const char* k, double d) -> double {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<double>()) ? it->second.get<double>() : d;
				};
				auto bl = [&](const char* k, bool d) -> bool {
					auto it = o.find(k);
					return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : d;
				};
				smash4_online::MatchSetupPacket ms{};
				ms.mode = smash4_online::kMatchModeDirect;
				ms.stage_id = static_cast<uint16_t>(num("stageId", 1.0));
				ms.stage_form = static_cast<uint8_t>(num("stageForm", 0.0));
				ms.stock_count = static_cast<uint8_t>(std::clamp(num("stockCount", 2.0), 1.0, 99.0));
				ms.time_seconds = static_cast<uint16_t>(std::clamp(num("timeMinutes", 6.0), 0.0, 99.0) * 60.0);
				ms.ruleset_bits = smash4_online::kRuleSkipResults;
				if (bl("teamBattle", false))
				{
					ms.ruleset_bits |= smash4_online::kRuleTeamsOn;
					rm.flags |= smash4_online::kReplayFlagTeams;
				}
				if (bl("teamAttack", true))
					ms.ruleset_bits |= smash4_online::kRuleTeamAttack;
				ms.match_index = meta.gameNumber;
				ms.set_game_number = static_cast<uint8_t>(std::clamp<uint32_t>(meta.gameNumber, 1u, smash4_online::kMatchSetupMaxSetGameNumber));
				ms.mod_manifest_sha256 = g_activeManifestSha256;
				uint64_t parsedSeed = 0ull;
				if (auto it = o.find("matchSeed"); it != o.end() && it->second.is<std::string>())
					parsedSeed = std::strtoull(it->second.get<std::string>().c_str(), nullptr, 10);
				ms.session_seed = (parsedSeed != 0ull) ? parsedSeed : (rm.start_unix_ms != 0ull ? rm.start_unix_ms : 1ull);
				ms.match_seed = smash4_online::derive_match_seed_v1(ms.session_seed, ms.match_index);
				rm.stage_id = ms.stage_id;
				rm.session_seed = ms.session_seed;
				rm.match_seed = (parsedSeed != 0ull) ? parsedSeed : ms.match_seed;

				uint8_t activeMask = 0u;
				if (auto it = o.find("players"); it != o.end() && it->second.is<picojson::array>())
				{
					for (const auto& pv : it->second.get<picojson::array>())
					{
						if (!pv.is<picojson::object>())
							continue;
						const auto& po = pv.get<picojson::object>();
						auto pnum = [&](const char* k, double d) -> double {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<double>()) ? pit->second.get<double>() : d;
						};
						auto pbl = [&](const char* k, bool d) -> bool {
							auto pit = po.find(k);
							return (pit != po.end() && pit->second.is<bool>()) ? pit->second.get<bool>() : d;
						};
						const int slot = static_cast<int>(pnum("slot", -1.0));
						if (slot < 0 || slot >= 4 || !pbl("active", false))
							continue;
						activeMask |= static_cast<uint8_t>(1u << slot);
						smash4_online::MatchPlayerSetup mp{};
						mp.slot = static_cast<uint8_t>(slot);
						mp.pad_type = smash4_online::PadType::kGcc;
						mp.fighter_id = static_cast<uint16_t>(pnum("fighterId", 4.0));
						mp.costume_id = static_cast<uint8_t>(pnum("costumeId", 0.0));
						mp.team_id = bl("teamBattle", false)
							? static_cast<uint8_t>(pnum("teamId", 0.0))
							: smash4_online::kMatchTeamNone;
						if (pbl("hasKeyConfig", false))
						{
							if (auto pit = po.find("keyConfig"); pit != po.end() && pit->second.is<std::string>())
							{
								mp.has_s4cp = true;
								HexToBytesLoose(pit->second.get<std::string>(), mp.key_config.data(), mp.key_config.size());
							}
						}
						ms.players.push_back(mp);

						smash4_online::ReplayPlayerMeta rpm{};
						rpm.port = static_cast<uint8_t>(slot + 1);
						rpm.fighter_id = mp.fighter_id;
						rpm.costume_id = mp.costume_id;
						rpm.team_id = mp.team_id;
						if (pbl("isCpu", false))
							rpm.player_flags |= smash4_online::kReplayPlayerFlagCpu;
						if (auto pit = po.find("nametag"); pit != po.end() && pit->second.is<std::string>())
							rpm.display_name = pit->second.get<std::string>();
						rm.players.push_back(std::move(rpm));
					}
				}
				if (ms.players.size() >= 2u)
				{
					std::sort(ms.players.begin(), ms.players.end(), [](const auto& a, const auto& b) {
						return a.slot < b.slot;
					});
					ms.active_player_mask = activeMask;
					rm.num_players = static_cast<uint8_t>(std::clamp<size_t>(ms.players.size(), 2u, 4u));
					rm.has_match_setup = true;
					rm.match_setup = std::move(ms);
				}
			}
		}

		g_replayRecorder.begin(rm);
		g_replayRecording = true;
		g_replayFramesRecorded = 0u;
		g_replayMatchId = meta.matchId.empty() ? "smash4" : meta.matchId;
		g_replayGameNum = meta.gameNumber;
		return true;
	}

	void ReplayRecordFrame(const BrawlOnlineCore::ReplayFrameRecord& rec)
	{
		std::lock_guard lk(g_mtx);
		if (!g_replayRecording || !g_replayRecorder.active())
			return;
		std::array<wiiunet::smash4::Smash4Pad, 4> pads{};
		for (size_t s = 0; s < 4u; ++s)
		{
			if ((rec.portsMask & (1u << s)) == 0u)
				continue;
			// Parse Smash4Replay::PackPadSlot layout:
			//   raw[0] == 'S', raw[1] == isGc (1 = GC [2..9], 0 = VPAD [2..29]).
			const auto& raw = rec.padSlots[s];
			if (raw[0] == 'S')
			{
				if (raw[1] != 0u)
				{
					uint16_t gcButtons = 0u;
					std::memcpy(&gcButtons, raw.data() + 2, sizeof(gcButtons));
					pads[s].buttons = static_cast<uint16_t>(gcButtons & 0x0FFFu);
					pads[s].sx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[4]) - 128, -127, 127));
					pads[s].sy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[5]) - 128, -127, 127));
					pads[s].cx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[6]) - 128, -127, 127));
					pads[s].cy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(raw[7]) - 128, -127, 127));
					pads[s].tl = raw[8];
					pads[s].tr = raw[9];
				}
				else
				{
					uint32_t vpButtons = 0u;
					float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f, tl = 0.0f, tr = 0.0f;
					std::memcpy(&vpButtons, raw.data() + 2, sizeof(vpButtons));
					std::memcpy(&lx, raw.data() + 6, sizeof(float));
					std::memcpy(&ly, raw.data() + 10, sizeof(float));
					std::memcpy(&rx, raw.data() + 14, sizeof(float));
					std::memcpy(&ry, raw.data() + 18, sizeof(float));
					std::memcpy(&tl, raw.data() + 22, sizeof(float));
					std::memcpy(&tr, raw.data() + 26, sizeof(float));
					pads[s].buttons = MapVpadButtonsToSmash4Hpad(vpButtons);
					pads[s].sx = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(lx, -1.0f, 1.0f) * wiiunet::smash4::kStickMax)),
						-wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
					pads[s].sy = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(ly, -1.0f, 1.0f) * wiiunet::smash4::kStickMax)),
						-wiiunet::smash4::kStickMax, wiiunet::smash4::kStickMax));
					pads[s].cx = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(rx, -1.0f, 1.0f) * wiiunet::smash4::kSubstickMax)),
						-wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
					pads[s].cy = static_cast<int8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(ry, -1.0f, 1.0f) * wiiunet::smash4::kSubstickMax)),
						-wiiunet::smash4::kSubstickMax, wiiunet::smash4::kSubstickMax));
					pads[s].tl = static_cast<uint8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(tl, 0.0f, 1.0f) * wiiunet::smash4::kTriggerMax)),
						0, wiiunet::smash4::kTriggerMax));
					pads[s].tr = static_cast<uint8_t>(std::clamp<int>(
						static_cast<int>(std::lrint(std::clamp(tr, 0.0f, 1.0f) * wiiunet::smash4::kTriggerMax)),
						0, wiiunet::smash4::kTriggerMax));
				}
			}
		}
		if (g_replayRecorder.on_confirmed_replay_frame(static_cast<int32_t>(rec.frame), pads, 0ull, rec.checksum))
			++g_replayFramesRecorded;
	}

	void ReplayEndGame(const std::string& /*endgJson*/, uint32_t lastFrame)
	{
		std::lock_guard lk(g_mtx);
		if (!g_replayRecording)
			return;
		g_replayRecording = false;
		if (g_onlineDir.empty() || g_replayFramesRecorded == 0u)
		{
			g_replayRecorder.reset();
			return;
		}
		smash4_online::ReplayEndSummary summary{};
		summary.final_frame = lastFrame;
		summary.end_flags = smash4_online::kReplayEndFlagCompleted;

		std::vector<uint8_t> bytes;
		std::string err;
		if (!g_replayRecorder.serialize(summary, bytes, &err))
		{
			g_replayRecorder.reset();
			return;
		}
		g_replayRecorder.reset();

		const std::time_t tt = std::time(nullptr);
		std::tm tmBuf{};
#if defined(_WIN32)
		localtime_s(&tmBuf, &tt);
#else
		localtime_r(&tt, &tmBuf);
#endif
		char monthDir[16]{};
		std::snprintf(monthDir, sizeof(monthDir), "%04d-%02d", tmBuf.tm_year + 1900, tmBuf.tm_mon + 1);
		std::string safeMatch;
		for (char c : g_replayMatchId)
		{
			if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
				safeMatch.push_back(c);
			if (safeMatch.size() >= 24u)
				break;
		}
		if (safeMatch.empty())
			safeMatch = "smash4";

		const std::filesystem::path dir = g_onlineDir / "replays" / monthDir;
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		const std::string fileName = safeMatch + "_g" + std::to_string(g_replayGameNum) + "_" +
			std::to_string(static_cast<long long>(tt)) + ".sm4rep";
		const std::filesystem::path finalPath = dir / fileName;
		std::ofstream out(finalPath, std::ios::out | std::ios::binary | std::ios::trunc);
		if (out.is_open())
		{
			out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
			out.flush();
			if (out.good())
				g_lastReplayPath = finalPath.string();
		}
	}

	bool ReplayLoadForPlayback(const std::string& path, BrawlOnlineCore::LoadedReplay& out, std::string& errOut)
	{
		std::ifstream f(path, std::ios::in | std::ios::binary);
		if (!f.is_open())
		{
			errOut = "failed to open replay file";
			return false;
		}
		std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
		smash4_online::ParsedSm4Rep parsed{};
		if (!smash4_online::parse_sm4rep_bytes(bytes.data(), bytes.size(), parsed, &errOut))
			return false;
		out = {};
		out.path = path;
		const uint8_t numPlayers = std::clamp<uint8_t>(parsed.meta.num_players, 1u, 4u);
		out.portsMask = parsed.meta.has_match_setup && parsed.meta.match_setup.active_player_mask != 0u
			? static_cast<uint8_t>(parsed.meta.match_setup.active_player_mask & 0x0Fu)
			: static_cast<uint8_t>((1u << numPlayers) - 1u);

		// Populate setupJson matching Smash4Replay::DeserializeMatchSetupJson so playback launches cleanly!
		{
			picojson::object o;
			const uint16_t stageId = parsed.meta.has_match_setup
				? parsed.meta.match_setup.stage_id
				: ((parsed.meta.stage_id != smash4_online::kReplayUnknownStage) ? parsed.meta.stage_id : 1u);
			const uint8_t stageForm = parsed.meta.has_match_setup ? parsed.meta.match_setup.stage_form : 0u;
			const uint8_t stockCount = parsed.meta.has_match_setup ? parsed.meta.match_setup.stock_count : 2u;
			const uint8_t timeMinutes = parsed.meta.has_match_setup
				? static_cast<uint8_t>(parsed.meta.match_setup.time_seconds / 60u)
				: 6u;
			const bool teamBattle = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleTeamsOn) != 0u)
				: ((parsed.meta.flags & smash4_online::kReplayFlagTeams) != 0u);
			const bool teamAttack = parsed.meta.has_match_setup
				? ((parsed.meta.match_setup.ruleset_bits & smash4_online::kRuleTeamAttack) != 0u)
				: true;
			const uint64_t matchSeed = (parsed.meta.match_seed != 0ull)
				? parsed.meta.match_seed
				: (parsed.meta.has_match_setup ? parsed.meta.match_setup.match_seed : 0ull);

			o["stageId"] = picojson::value(static_cast<double>(stageId));
			o["stageForm"] = picojson::value(static_cast<double>(stageForm));
			o["stockCount"] = picojson::value(static_cast<double>(stockCount));
			o["timeMinutes"] = picojson::value(static_cast<double>(timeMinutes));
			o["teamBattle"] = picojson::value(teamBattle);
			o["teamAttack"] = picojson::value(teamAttack);
			o["gcSlotMask"] = picojson::value(static_cast<double>(out.portsMask));
			o["matchSeed"] = picojson::value(std::to_string(matchSeed));

			picojson::array parr;
			for (uint8_t s = 0; s < 4u; ++s)
			{
				const bool active = ((out.portsMask & (1u << s)) != 0u);
				uint16_t fighterId = active ? 4u : 0xFFu;
				uint8_t costumeId = 0u;
				uint8_t teamId = 0u;
				bool isCpu = false;
				std::string nametag;
				bool hasKc = false;
				std::array<uint8_t, smash4_online::kProfileControlsBytes> kc{};

				if (parsed.meta.has_match_setup)
				{
					for (const auto& mp : parsed.meta.match_setup.players)
					{
						if (mp.slot == s)
						{
							fighterId = mp.fighter_id;
							costumeId = mp.costume_id;
							teamId = (mp.team_id == smash4_online::kMatchTeamNone) ? 0u : mp.team_id;
							hasKc = mp.has_s4cp;
							kc = mp.key_config;
							break;
						}
					}
				}
				if (s < parsed.meta.players.size())
				{
					const auto& rpm = parsed.meta.players[s];
					if (fighterId == 4u && rpm.fighter_id != smash4_online::kReplayUnknownFighter)
						fighterId = rpm.fighter_id;
					if (costumeId == 0u && rpm.costume_id != smash4_online::kReplayUnknownCostume)
						costumeId = rpm.costume_id;
					if (rpm.team_id != smash4_online::kReplayNoTeam)
						teamId = rpm.team_id;
					isCpu = ((rpm.player_flags & smash4_online::kReplayPlayerFlagCpu) != 0u);
					nametag = rpm.display_name;
				}

				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(s));
				po["active"] = picojson::value(active);
				po["isCpu"] = picojson::value(isCpu);
				po["fighterId"] = picojson::value(static_cast<double>(fighterId));
				po["costumeId"] = picojson::value(static_cast<double>(costumeId));
				po["teamId"] = picojson::value(static_cast<double>(teamId));
				po["cpuLevel"] = picojson::value(0.0);
				po["padSlot"] = picojson::value(active ? static_cast<double>(9 + s) : -1.0);
				po["nametag"] = picojson::value(nametag);
				po["hasKeyConfig"] = picojson::value(hasKc);
				if (hasKc)
					po["keyConfig"] = picojson::value(BytesToHexLower(kc.data(), kc.size()));
				parr.emplace_back(std::move(po));
			}
			o["players"] = picojson::value(std::move(parr));
			out.setupJson = picojson::value(o).serialize();
		}

		out.frames.reserve(parsed.frames.size());
		for (const auto& fr : parsed.frames)
		{
			BrawlOnlineCore::ReplayFrameRecord dst{};
			dst.frame = static_cast<uint32_t>(std::max<int32_t>(0, fr.frame_index));
			dst.portsMask = out.portsMask;
			dst.checksum = fr.gameplay_crc32;
			for (size_t s = 0; s < 4u && s < parsed.meta.num_players; ++s)
			{
				const auto& pad = fr.slots[s].pad;
				dst.padSlots[s][0] = static_cast<uint8_t>('S');
				dst.padSlots[s][1] = 1u; // GC layout expected by Smash4Replay::UnpackPadSlot
				const uint16_t btns = pad.buttons;
				std::memcpy(dst.padSlots[s].data() + 2, &btns, sizeof(btns));
				dst.padSlots[s][4] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sx), 0, 255));
				dst.padSlots[s][5] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.sy), 0, 255));
				dst.padSlots[s][6] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cx), 0, 255));
				dst.padSlots[s][7] = static_cast<uint8_t>(std::clamp(128 + static_cast<int>(pad.cy), 0, 255));
				dst.padSlots[s][8] = pad.tl;
				dst.padSlots[s][9] = pad.tr;
			}
			out.frames.push_back(std::move(dst));
		}
		return true;
	}

	void ReplayGetStats(bool& recording, std::string& lastPath, uint32_t& framesRecorded, uint32_t& spectateChunks)
	{
		std::lock_guard lk(g_mtx);
		recording = g_replayRecording;
		lastPath = g_lastReplayPath;
		framesRecorded = g_replayFramesRecorded;
		spectateChunks = 0u;
	}
} // namespace ForGloryOnline::CoreBackend
