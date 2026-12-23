#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "wiiunet/wire_io.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace ForGloryOnline::CoreBackend
{
	namespace Detail
	{
		MmUdpSocket g_mmSock;
		GameplayPortReservation g_portRes;
		static std::atomic<bool> g_activeMmHostIsLoopback{ false };

		static bool IsLoopbackBindRequested() noexcept
		{
			return ParseEnvBool4Glory("LOOPBACK_BIND", false);
		}

		static bool IsLoopbackHost(std::string_view rawHost) noexcept
		{
			std::string s = ToLowerAscii(rawHost);
			if (s.size() >= 2u && s.front() == '[' && s.back() == ']')
				s = s.substr(1u, s.size() - 2u);
			if (s.empty())
				return false;
			if (s == "localhost" || s == "::1" || s == "0:0:0:0:0:0:0:1")
				return true;
			in_addr v4{};
			if (::inet_pton(AF_INET, s.c_str(), &v4) == 1)
				return (ntohl(v4.s_addr) >> 24) == 127u;
			in6_addr v6{};
			if (::inet_pton(AF_INET6, s.c_str(), &v6) == 1)
				return IN6_IS_ADDR_LOOPBACK(&v6) != 0;
			return false;
		}

		static bool IsLoopbackSockAddr(const sockaddr_storage& ss, int family) noexcept
		{
			if (family == AF_INET)
			{
				const auto* s4 = reinterpret_cast<const sockaddr_in*>(&ss);
				return (ntohl(s4->sin_addr.s_addr) >> 24) == 127u;
			}
			if (family == AF_INET6)
			{
				const auto* s6 = reinterpret_cast<const sockaddr_in6*>(&ss);
				return IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr) != 0;
			}
			return false;
		}

		static const char* LookupEnvExact(const char* name) noexcept
		{
			if (!name || !name[0])
				return nullptr;
			thread_local std::array<std::string, 8> tlsBufs{};
			thread_local size_t tlsIdx = 0u;
#if defined(_WIN32)
			char* raw = nullptr;
			size_t len = 0u;
			if (_dupenv_s(&raw, &len, name) != 0 || !raw)
				return nullptr;
			std::string val(raw);
			std::free(raw);
			if (val.empty())
				return nullptr;
			std::string& slot = tlsBufs[tlsIdx++ & 7u];
			slot = std::move(val);
			return slot.c_str();
#else
			const char* v = std::getenv(name);
			return (v && v[0]) ? v : nullptr;
#endif
		}

		const char* LookupEnv4Glory(const char* suffix) noexcept
		{
			if (!suffix || !suffix[0])
				return nullptr;
			std::string k1 = std::string("FORGLORY_") + suffix;
			if (const char* v = LookupEnvExact(k1.c_str()))
				return v;
			std::string k2 = std::string("FOURGLORY_") + suffix;
			if (const char* v = LookupEnvExact(k2.c_str()))
				return v;
			std::string k3 = std::string("SM4SHNET_") + suffix;
			if (const char* v = LookupEnvExact(k3.c_str()))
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
			return ForGloryOnline::detail::TrimAsciiCopy(raw);
		}

		std::string ToLowerAscii(std::string_view raw)
		{
			return ForGloryOnline::detail::TrimLowerAscii(raw);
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

		bool EncodePresenceHeartbeat(uint64_t clientId,
		                             PresenceState state,
		                             uint8_t flags,
		                             const std::array<uint8_t, 32>& manifestSha256,
		                             const std::array<uint8_t, smash4_online::kAccountUidBytes>& uid,
		                             std::string_view playKey,
		                             std::array<uint8_t, kMmPresenceHeartbeatWireBytes>& out) noexcept
		{
			if (clientId == 0ull || playKey.empty() || playKey.size() > smash4_online::kPlayKeyWireMax)
				return false;
			const uint8_t stVal = static_cast<uint8_t>(state);
			if (stVal > static_cast<uint8_t>(PresenceState::kWaitingRoom))
				return false;

			out.fill(0u);
			// 12B SM4M v1 header
			wiiunet::wire::write_u32_le(out.data() + 0u, smash4_online::kMmMagic);
			out[4] = smash4_online::kMmVersion;
			out[5] = kMmMsgPresenceHeartbeat;
			wiiunet::wire::write_u16_le(out.data() + 6u, static_cast<uint16_t>(kMmPresenceHeartbeatBodyBytes));

			// 104B body: client_id(8) + state(1) + flags(1) + reserved(2) + manifest(32) + auth(16 + 44)
			uint8_t* body = out.data() + smash4_online::kMmHeaderBytes;
			wiiunet::wire::write_u64_le(body + 0u, clientId);
			body[8] = stVal;
			body[9] = flags;
			wiiunet::wire::write_u16_le(body + 10u, 0u);
			std::memcpy(body + 12u, manifestSha256.data(), 32u);
			std::memcpy(body + 44u, uid.data(), smash4_online::kAccountUidBytes);
			std::memcpy(body + 60u, playKey.data(), playKey.size());

			const uint32_t c0 = wiiunet::crc32(out.data(), 8u, 0u);
			const uint32_t crc = wiiunet::crc32(body, kMmPresenceHeartbeatBodyBytes, c0);
			wiiunet::wire::write_u32_le(out.data() + 8u, crc);
			return true;
		}

		bool EncodePresenceLeave(uint64_t clientId,
		                         const std::array<uint8_t, smash4_online::kAccountUidBytes>& uid,
		                         std::string_view playKey,
		                         std::array<uint8_t, kMmPresenceLeaveWireBytes>& out) noexcept
		{
			if (clientId == 0ull || playKey.empty() || playKey.size() > smash4_online::kPlayKeyWireMax)
				return false;

			out.fill(0u);
			// 12B SM4M v1 header
			wiiunet::wire::write_u32_le(out.data() + 0u, smash4_online::kMmMagic);
			out[4] = smash4_online::kMmVersion;
			out[5] = kMmMsgPresenceLeave;
			wiiunet::wire::write_u16_le(out.data() + 6u, static_cast<uint16_t>(kMmPresenceLeaveBodyBytes));

			// 68B body: client_id(8) + auth(16 + 44)
			uint8_t* body = out.data() + smash4_online::kMmHeaderBytes;
			wiiunet::wire::write_u64_le(body + 0u, clientId);
			std::memcpy(body + 8u, uid.data(), smash4_online::kAccountUidBytes);
			std::memcpy(body + 24u, playKey.data(), playKey.size());

			const uint32_t c0 = wiiunet::crc32(out.data(), 8u, 0u);
			const uint32_t crc = wiiunet::crc32(body, kMmPresenceLeaveBodyBytes, c0);
			wiiunet::wire::write_u32_le(out.data() + 8u, crc);
			return true;
		}

		// ---- MmUdpSocket ----
		MmUdpSocket::~MmUdpSocket()
		{
			Close();
		}

		bool MmUdpSocket::ConfigureEndpoint(const std::string& host, uint16_t port)
		{
			if (host.empty() || port == 0u)
				return false;
			g_activeMmHostIsLoopback.store(IsLoopbackHost(host), std::memory_order_relaxed);
			if (m_host == host && m_port == port && m_sock != wiiunet::udp::kBadSock && m_peerResolved)
				return true;
			Close();
			m_lastPeerValid = false;
			m_lastPeerAddrLen = 0;
			m_host = host;
			m_port = port;
			return true;
		}

		bool MmUdpSocket::EnsureOpen()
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

			m_lastPeerAddr = m_peerAddr;
			m_lastPeerAddrLen = m_peerAddrLen;
			m_lastPeerFamily = m_family;
			m_lastPeerValid = true;

			m_sock = ::socket(m_family, SOCK_DGRAM, IPPROTO_UDP);
			if (m_sock == wiiunet::udp::kBadSock)
			{
				m_peerResolved = false;
				return false;
			}
			wiiunet::udp::set_nonblocking(m_sock);
			wiiunet::udp::disable_connreset(m_sock);
			wiiunet::udp::disable_sigpipe(m_sock);

			const bool peerIsLoopback = IsLoopbackHost(m_host) || IsLoopbackSockAddr(m_peerAddr, m_family);
			g_activeMmHostIsLoopback.store(peerIsLoopback, std::memory_order_relaxed);
			const bool useLoopbackBind = IsLoopbackBindRequested() || peerIsLoopback;

			if (m_family == AF_INET)
			{
				sockaddr_in bindAddr{};
				bindAddr.sin_family = AF_INET;
				bindAddr.sin_addr.s_addr = htonl(useLoopbackBind ? INADDR_LOOPBACK : INADDR_ANY);
				bindAddr.sin_port = 0;
				(void)::bind(m_sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr));
			}
			else if (m_family == AF_INET6)
			{
				sockaddr_in6 bindAddr6{};
				bindAddr6.sin6_family = AF_INET6;
				bindAddr6.sin6_addr = useLoopbackBind ? in6addr_loopback : in6addr_any;
				bindAddr6.sin6_port = 0;
				(void)::bind(m_sock, reinterpret_cast<const sockaddr*>(&bindAddr6), sizeof(bindAddr6));
			}

			m_localIpv4Be = DetectLocalIpv4ForTarget();
			return true;
		}

		void MmUdpSocket::Close() noexcept
		{
			if (m_sock != wiiunet::udp::kBadSock)
			{
				wiiunet::udp::close_sock(m_sock);
				m_sock = wiiunet::udp::kBadSock;
			}
			m_peerResolved = false;
		}

		bool MmUdpSocket::SendDatagram(const uint8_t* data, size_t len) noexcept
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

		bool MmUdpSocket::SendFireAndForgetToConfiguredPeer(const uint8_t* data, size_t len) noexcept
		{
			if (!data || len == 0u)
				return false;
			if (IsOpen())
				return SendDatagram(data, len);
			if (!m_lastPeerValid || m_lastPeerAddrLen <= 0)
				return false;

			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock tmpSock = ::socket(m_lastPeerFamily, SOCK_DGRAM, IPPROTO_UDP);
			if (tmpSock == wiiunet::udp::kBadSock)
				return false;
			wiiunet::udp::set_nonblocking(tmpSock);
			wiiunet::udp::disable_connreset(tmpSock);
			wiiunet::udp::disable_sigpipe(tmpSock);

			const bool peerIsLoopback = IsLoopbackHost(m_host) || IsLoopbackSockAddr(m_lastPeerAddr, m_lastPeerFamily);
			const bool useLoopbackBind = IsLoopbackBindRequested() || peerIsLoopback;
			if (m_lastPeerFamily == AF_INET)
			{
				sockaddr_in bindAddr{};
				bindAddr.sin_family = AF_INET;
				bindAddr.sin_addr.s_addr = htonl(useLoopbackBind ? INADDR_LOOPBACK : INADDR_ANY);
				bindAddr.sin_port = 0;
				(void)::bind(tmpSock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr));
			}
			else if (m_lastPeerFamily == AF_INET6)
			{
				sockaddr_in6 bindAddr6{};
				bindAddr6.sin6_family = AF_INET6;
				bindAddr6.sin6_addr = useLoopbackBind ? in6addr_loopback : in6addr_any;
				bindAddr6.sin6_port = 0;
				(void)::bind(tmpSock, reinterpret_cast<const sockaddr*>(&bindAddr6), sizeof(bindAddr6));
			}

			const int sent = ::sendto(
				tmpSock,
				reinterpret_cast<const char*>(data),
				static_cast<int>(len),
				wiiunet::udp::kSendNoSigPipeFlags,
				reinterpret_cast<const sockaddr*>(&m_lastPeerAddr),
				m_lastPeerAddrLen);
			wiiunet::udp::close_sock(tmpSock);
			if (sent > 0)
			{
				m_txCount.fetch_add(1u, std::memory_order_relaxed);
				return true;
			}
			return false;
		}

		bool MmUdpSocket::RecvDatagram(uint8_t* buf, size_t cap, size_t& outLen) noexcept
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

		uint32_t MmUdpSocket::DetectLocalIpv4ForTarget() const noexcept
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

		// ---- GameplayPortReservation ----
		GameplayPortReservation::~GameplayPortReservation()
		{
			Release();
		}

		uint16_t GameplayPortReservation::EnsureReserved() noexcept
		{
			if (m_sock != wiiunet::udp::kBadSock && m_port != 0u)
				return m_port;
			wiiunet::udp::ensure_wsa();
			wiiunet::udp::UdpSock s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s == wiiunet::udp::kBadSock)
				return 0u;
			bool useLoopbackBind = IsLoopbackBindRequested() || g_activeMmHostIsLoopback.load(std::memory_order_relaxed);
			if (!useLoopbackBind)
			{
				if (const char* mmHostEnv = LookupEnv4Glory("MM_HOST"))
					useLoopbackBind = IsLoopbackHost(mmHostEnv);
				else if (const char* mmServerEnv = LookupEnv4Glory("MM_SERVER"))
				{
					std::string parsedHost;
					uint16_t parsedPort = 0u;
					if (ParseHostPort(mmServerEnv, parsedHost, parsedPort, kDefaultMmPort))
						useLoopbackBind = IsLoopbackHost(parsedHost);
				}
			}
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(useLoopbackBind ? INADDR_LOOPBACK : INADDR_ANY);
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

		uint16_t GameplayPortReservation::ReleaseForBind() noexcept
		{
			const uint16_t p = m_port;
			if (m_sock != wiiunet::udp::kBadSock)
			{
				wiiunet::udp::close_sock(m_sock);
				m_sock = wiiunet::udp::kBadSock;
			}
			return p;
		}

		void GameplayPortReservation::Release() noexcept
		{
			if (m_sock != wiiunet::udp::kBadSock)
			{
				wiiunet::udp::close_sock(m_sock);
				m_sock = wiiunet::udp::kBadSock;
			}
			m_port = 0u;
		}
	} // namespace Detail

	uint64_t GetMmPacketsSent() noexcept { return Detail::g_mmSock.TxCount(); }
	uint64_t GetMmPacketsReceived() noexcept { return Detail::g_mmSock.RxCount(); }
} // namespace ForGloryOnline::CoreBackend
