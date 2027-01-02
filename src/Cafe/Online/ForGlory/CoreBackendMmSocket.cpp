#include "Cafe/Online/ForGlory/CoreBackendInternal.h"
#include "Cafe/Online/ForGlory/CoreBackendNatTraversal.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "wiiunet/wire_io.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <mutex>
#include <picojson.h>
#include <thread>
#include <unordered_map>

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

		const char* LookupEnvExact(const char* name) noexcept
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
			return Rollback::MapVpadButtonsToGcWithRouting(
				vpadBits, Rollback::MappedShoulderRouting{});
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
			static Hygiene::KeyedLogRateLimiter<32u> s_emitLogLimiter(5u, 2000ull);
			uint64_t suppressed = 0ull;
			const uint64_t key = Hygiene::KeyedLogRateLimiter<32u>::HashText(msg);
			if (!s_emitLogLimiter.Allow(key, MonotonicNowMs(), suppressed))
				return;

			BrawlOnlineCore::HostCallbacks cb;
			{
				std::lock_guard lk(g_cbMtx);
				cb = g_callbacks;
			}
			if (cb.onScreenMessage)
			{
				if (suppressed > 0ull)
					cb.onScreenMessage(msg + " (suppressed " + std::to_string(suppressed) + " repeats)", 3000u, 0xFFFFFFFFu);
				else
					cb.onScreenMessage(msg, 3000u, 0xFFFFFFFFu);
			}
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
		                             uint16_t packedClientVersion,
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

			// 104B body: client_id(8) + state(1) + flags(1) + packed_client_version(2) + manifest(32) + auth(16 + 44)
			uint8_t* body = out.data() + smash4_online::kMmHeaderBytes;
			wiiunet::wire::write_u64_le(body + 0u, clientId);
			body[8] = stVal;
			uint8_t effectiveFlags = flags;
			if (packedClientVersion != 0u)
				effectiveFlags = static_cast<uint8_t>(effectiveFlags | smash4_online::kMmPresenceFlagClientVersion);
			body[9] = effectiveFlags;
			wiiunet::wire::write_u16_le(body + 10u, packedClientVersion);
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

		static bool HasControlOrBidiChars(std::string_view s) noexcept
		{
			for (size_t i = 0u; i < s.size(); ++i)
			{
				const unsigned char c = static_cast<unsigned char>(s[i]);
				if (c < 0x20u || c == 0x7Fu)
					return true;
				// Reject UTF-8 bidi override/isolate codepoints (U+202A..U+202E, U+2066..U+2069)
				if (c == 0xE2u && i + 2u < s.size())
				{
					const unsigned char b1 = static_cast<unsigned char>(s[i + 1u]);
					const unsigned char b2 = static_cast<unsigned char>(s[i + 2u]);
					if ((b1 == 0x80u && b2 >= 0xAAu && b2 <= 0xAEu) ||
					    (b1 == 0x81u && b2 >= 0xA6u && b2 <= 0xA9u))
					{
						return true;
					}
				}
			}
			return false;
		}

		static bool ReadFixedWireString(const uint8_t* src, size_t maxLen, std::string& out) noexcept
		{
			out.clear();
			if (!src || maxLen == 0u)
				return false;
			size_t n = 0u;
			while (n < maxLen && src[n] != 0u)
				++n;
			const std::string_view sv(reinterpret_cast<const char*>(src), n);
			if (HasControlOrBidiChars(sv))
				return false;
			out.assign(sv.data(), sv.size());
			return true;
		}

		bool StampRoomRosterFlagOnOutboundSm4m(std::vector<uint8_t>& dgram) noexcept
		{
			if (dgram.size() < smash4_online::kMmHeaderBytes + 12u)
				return false;
			if (wiiunet::wire::rd_u32_le(dgram.data() + 0u) != smash4_online::kMmMagic ||
			    dgram[4] != smash4_online::kMmVersion)
			{
				return false;
			}
			const uint16_t bodyLen = wiiunet::wire::rd_u16_le(dgram.data() + 6u);
			if (smash4_online::kMmHeaderBytes + static_cast<size_t>(bodyLen) != dgram.size())
				return false;
			const uint8_t msgType = dgram[5];
			size_t flagsOff = 0u;
			if (msgType == static_cast<uint8_t>(smash4_online::MmMsgType::kRoomCreate))
				flagsOff = smash4_online::kMmHeaderBytes + 10u; // client_id(8) + queue_mode(1) + max_players(1)
			else if (msgType == static_cast<uint8_t>(smash4_online::MmMsgType::kRoomJoin))
				flagsOff = smash4_online::kMmHeaderBytes + 8u;  // client_id(8)
			else
				return false;
			if (flagsOff + 2u > dgram.size())
				return false;
			uint16_t flags = wiiunet::wire::rd_u16_le(dgram.data() + flagsOff);
			flags = static_cast<uint16_t>(flags | kMmFlagRoomRoster);
			wiiunet::wire::write_u16_le(dgram.data() + flagsOff, flags);
			const uint32_t c0 = wiiunet::crc32(dgram.data(), 8u, 0u);
			const uint32_t crc = wiiunet::crc32(dgram.data() + smash4_online::kMmHeaderBytes, bodyLen, c0);
			wiiunet::wire::write_u32_le(dgram.data() + 8u, crc);
			return true;
		}

		bool EncodeRoomMemberState(uint64_t clientId,
		                           std::string_view roomCode,
		                           uint8_t flags,
		                           uint8_t fighterId,
		                           uint8_t costumeId,
		                           uint8_t teamId,
		                           bool hasAccount,
		                           const std::array<uint8_t, smash4_online::kAccountUidBytes>& uid,
		                           std::string_view playKey,
		                           std::vector<uint8_t>& out,
		                           const smash4_online::RoomMemberStateExt* ext) noexcept
		{
			out.clear();
			if (clientId == 0ull || roomCode.empty() || roomCode.size() > smash4_online::kMmRoomCodeMax ||
			    HasControlOrBidiChars(roomCode))
			{
				return false;
			}
			if (hasAccount && (playKey.empty() || playKey.size() > smash4_online::kPlayKeyWireMax ||
			                   HasControlOrBidiChars(playKey)))
			{
				return false;
			}
			uint8_t extBytes[smash4_online::kMmRoomMemberStateExtBytes]{};
			const bool hasExt = (ext != nullptr);
			if (hasExt && !smash4_online::encode_room_member_state_ext(*ext, extBytes))
			{
				return false;
			}
			const size_t baseBodyLen = kMmRoomMemberStateFixedBodyBytes +
				(hasAccount ? (smash4_online::kAccountUidBytes + smash4_online::kPlayKeyWireMax) : 0u);
			const size_t bodyLen = baseBodyLen + (hasExt ? smash4_online::kMmRoomMemberStateExtBytes : 0u);
			const size_t totalLen = smash4_online::kMmHeaderBytes + bodyLen;
			out.assign(totalLen, 0u);

			// 12B SM4M v1 header
			wiiunet::wire::write_u32_le(out.data() + 0u, smash4_online::kMmMagic);
			out[4] = smash4_online::kMmVersion;
			out[5] = kMmMsgRoomMemberState;
			wiiunet::wire::write_u16_le(out.data() + 6u, static_cast<uint16_t>(bodyLen));

			// 20B fixed body + optional 60B AccountAuth trailer + optional 4B RoomMemberStateExt trailer
			uint8_t* body = out.data() + smash4_online::kMmHeaderBytes;
			wiiunet::wire::write_u64_le(body + 0u, clientId);
			std::memcpy(body + 8u, roomCode.data(), roomCode.size());
			const uint8_t effFlags = hasAccount
				? static_cast<uint8_t>(flags | kMmMemberStateHasAccount)
				: static_cast<uint8_t>(flags & static_cast<uint8_t>(~kMmMemberStateHasAccount));
			body[16] = effFlags;
			body[17] = fighterId;
			body[18] = costumeId;
			body[19] = teamId;
			if (hasAccount)
			{
				std::memcpy(body + 20u, uid.data(), smash4_online::kAccountUidBytes);
				std::memcpy(body + 20u + smash4_online::kAccountUidBytes, playKey.data(), playKey.size());
			}
			if (hasExt)
			{
				std::memcpy(body + baseBodyLen, extBytes, smash4_online::kMmRoomMemberStateExtBytes);
			}

			const uint32_t c0 = wiiunet::crc32(out.data(), 8u, 0u);
			const uint32_t crc = wiiunet::crc32(body, bodyLen, c0);
			wiiunet::wire::write_u32_le(out.data() + 8u, crc);
			return true;
		}

		bool DecodeRoomMemberState(const uint8_t* data, size_t len, RoomMemberStatePacket& out) noexcept
		{
			out = {};
			if (!data || len < kMmRoomMemberStateMinWireBytes || len > smash4_online::kMmMaxDatagramBytes)
				return false;
			if (wiiunet::wire::rd_u32_le(data + 0u) != smash4_online::kMmMagic ||
			    data[4] != smash4_online::kMmVersion ||
			    data[5] != kMmMsgRoomMemberState)
			{
				return false;
			}
			const uint16_t bodyLen = wiiunet::wire::rd_u16_le(data + 6u);
			if (smash4_online::kMmHeaderBytes + static_cast<size_t>(bodyLen) != len)
				return false;
			const uint8_t* body = data + smash4_online::kMmHeaderBytes;
			const uint32_t wireCrc = wiiunet::wire::rd_u32_le(data + 8u);
			const uint32_t calcCrc = wiiunet::crc32(body, bodyLen, wiiunet::crc32(data, 8u, 0u));
			if (wireCrc != calcCrc)
				return false;

			const uint64_t clientId = wiiunet::wire::rd_u64_le(body + 0u);
			std::string code;
			if (!ReadFixedWireString(body + 8u, smash4_online::kMmRoomCodeMax, code) || code.empty())
				return false;
			const uint8_t flags = body[16];
			const bool hasAccount = (flags & kMmMemberStateHasAccount) != 0u;
			const size_t baseLen = kMmRoomMemberStateFixedBodyBytes +
				(hasAccount ? (smash4_online::kAccountUidBytes + smash4_online::kPlayKeyWireMax) : 0u);
			if (bodyLen != baseLen && bodyLen != baseLen + smash4_online::kMmRoomMemberStateExtBytes)
				return false;

			out.clientId = clientId;
			out.roomCode = std::move(code);
			out.flags = flags;
			out.fighterId = body[17];
			out.costumeId = body[18];
			out.teamId = body[19];
			out.hasAccount = hasAccount;
			if (hasAccount)
			{
				std::memcpy(out.uid.data(), body + 20u, smash4_online::kAccountUidBytes);
				if (!ReadFixedWireString(body + 20u + smash4_online::kAccountUidBytes,
				                         smash4_online::kPlayKeyWireMax,
				                         out.playKey) ||
				    out.playKey.empty())
				{
					out = {};
					return false;
				}
			}
			if (bodyLen == baseLen + smash4_online::kMmRoomMemberStateExtBytes)
			{
				if (!smash4_online::decode_room_member_state_ext(
						body + baseLen, smash4_online::kMmRoomMemberStateExtBytes, out.ext))
				{
					out = {};
					return false;
				}
				out.hasExt = true;
			}
			return true;
		}

		bool EncodeRoomRoster(const RoomRosterPacket& pkt, std::vector<uint8_t>& out) noexcept
		{
			out.clear();
			if (pkt.roomCode.empty() || pkt.roomCode.size() > smash4_online::kMmRoomCodeMax ||
			    HasControlOrBidiChars(pkt.roomCode))
			{
				return false;
			}
			if (pkt.hostSlot >= static_cast<uint8_t>(wiiunet::kMaxPlayers) ||
			    pkt.members.size() > static_cast<size_t>(wiiunet::kMaxPlayers))
			{
				return false;
			}
			uint8_t usedSlots = 0u;
			for (const auto& m : pkt.members)
			{
				if (m.slot >= static_cast<uint8_t>(wiiunet::kMaxPlayers))
					return false;
				const uint8_t bit = static_cast<uint8_t>(1u << m.slot);
				if ((usedSlots & bit) != 0u)
					return false;
				usedSlots |= bit;
				if (HasControlOrBidiChars(m.connectCode) || HasControlOrBidiChars(m.displayName))
					return false;
			}

			const size_t baseBodyLen = kMmRoomRosterFixedBodyBytes + pkt.members.size() * kMmRoomRosterEntryBytes;
			const size_t bodyLen = baseBodyLen + (pkt.hasRotationExt ? smash4_online::kRoomRosterRotationExtBytes : 0u);
			const size_t totalLen = smash4_online::kMmHeaderBytes + bodyLen;
			if (totalLen > kMmRoomRosterExtMaxWireBytes)
				return false;
			uint8_t extRaw[smash4_online::kRoomRosterRotationExtBytes]{};
			if (pkt.hasRotationExt && !smash4_online::encode_room_roster_rotation_ext(pkt.rotationExt, extRaw))
				return false;
			out.assign(totalLen, 0u);

			wiiunet::wire::write_u32_le(out.data() + 0u, smash4_online::kMmMagic);
			out[4] = smash4_online::kMmVersion;
			out[5] = kMmMsgRoomRoster;
			wiiunet::wire::write_u16_le(out.data() + 6u, static_cast<uint16_t>(bodyLen));

			uint8_t* body = out.data() + smash4_online::kMmHeaderBytes;
			std::memcpy(body + 0u, pkt.roomCode.data(), pkt.roomCode.size());
			body[8] = pkt.hostSlot;
			body[9] = static_cast<uint8_t>(pkt.members.size());
			wiiunet::wire::write_u32_le(body + 10u, pkt.rosterSeq);

			size_t off = kMmRoomRosterFixedBodyBytes;
			for (const auto& m : pkt.members)
			{
				body[off + 0u] = m.slot;
				body[off + 1u] = m.flags;
				body[off + 2u] = m.teamId;
				body[off + 3u] = m.fighterId;
				body[off + 4u] = m.costumeId;
				const size_t ccLen = std::min(m.connectCode.size(), kMmConnectCodeWireMax);
				if (ccLen > 0u)
					std::memcpy(body + off + 5u, m.connectCode.data(), ccLen);
				const size_t dnLen = std::min(m.displayName.size(), smash4_online::kMmPlayerTagMax);
				if (dnLen > 0u)
					std::memcpy(body + off + 5u + kMmConnectCodeWireMax, m.displayName.data(), dnLen);
				off += kMmRoomRosterEntryBytes;
			}
			if (pkt.hasRotationExt)
			{
				std::memcpy(body + baseBodyLen, extRaw, smash4_online::kRoomRosterRotationExtBytes);
			}

			const uint32_t c0 = wiiunet::crc32(out.data(), 8u, 0u);
			const uint32_t crc = wiiunet::crc32(body, bodyLen, c0);
			wiiunet::wire::write_u32_le(out.data() + 8u, crc);
			return true;
		}

		bool DecodeRoomRoster(const uint8_t* data, size_t len, RoomRosterPacket& out) noexcept
		{
			out = {};
			if (!data || len < smash4_online::kMmHeaderBytes + kMmRoomRosterFixedBodyBytes ||
			    len > smash4_online::kMmMaxDatagramBytes)
			{
				return false;
			}
			if (wiiunet::wire::rd_u32_le(data + 0u) != smash4_online::kMmMagic ||
			    data[4] != smash4_online::kMmVersion ||
			    data[5] != kMmMsgRoomRoster)
			{
				return false;
			}
			const uint16_t bodyLen = wiiunet::wire::rd_u16_le(data + 6u);
			if (smash4_online::kMmHeaderBytes + static_cast<size_t>(bodyLen) != len)
				return false;
			const uint8_t* body = data + smash4_online::kMmHeaderBytes;
			const uint32_t wireCrc = wiiunet::wire::rd_u32_le(data + 8u);
			const uint32_t calcCrc = wiiunet::crc32(body, bodyLen, wiiunet::crc32(data, 8u, 0u));
			if (wireCrc != calcCrc)
				return false;

			std::string code;
			if (!ReadFixedWireString(body + 0u, smash4_online::kMmRoomCodeMax, code) || code.empty())
				return false;
			const uint8_t hostSlot = body[8];
			const uint8_t memberCount = body[9];
			if (hostSlot >= static_cast<uint8_t>(wiiunet::kMaxPlayers) ||
			    memberCount > static_cast<uint8_t>(wiiunet::kMaxPlayers))
			{
				return false;
			}
			const size_t expectedBody = kMmRoomRosterFixedBodyBytes + static_cast<size_t>(memberCount) * kMmRoomRosterEntryBytes;
			const bool hasRotExt = (bodyLen == expectedBody + smash4_online::kRoomRosterRotationExtBytes);
			if (bodyLen != expectedBody && !hasRotExt)
				return false;
			const uint32_t rosterSeq = wiiunet::wire::rd_u32_le(body + 10u);

			out.roomCode = std::move(code);
			out.hostSlot = hostSlot;
			out.rosterSeq = rosterSeq;
			out.members.reserve(memberCount);

			uint8_t usedSlots = 0u;
			size_t off = kMmRoomRosterFixedBodyBytes;
			for (uint8_t i = 0u; i < memberCount; ++i)
			{
				const uint8_t slot = body[off + 0u];
				if (slot >= static_cast<uint8_t>(wiiunet::kMaxPlayers))
				{
					out = {};
					return false;
				}
				const uint8_t bit = static_cast<uint8_t>(1u << slot);
				if ((usedSlots & bit) != 0u)
				{
					out = {};
					return false;
				}
				usedSlots |= bit;

				RoomRosterMemberWire m{};
				m.slot = slot;
				m.flags = body[off + 1u];
				m.teamId = body[off + 2u];
				m.fighterId = body[off + 3u];
				m.costumeId = body[off + 4u];
				if (!ReadFixedWireString(body + off + 5u, kMmConnectCodeWireMax, m.connectCode) ||
				    !ReadFixedWireString(body + off + 5u + kMmConnectCodeWireMax, smash4_online::kMmPlayerTagMax, m.displayName))
				{
					out = {};
					return false;
				}
				out.members.push_back(std::move(m));
				off += kMmRoomRosterEntryBytes;
			}
			if (hasRotExt)
			{
				if (!smash4_online::decode_room_roster_rotation_ext(
				        body + expectedBody, smash4_online::kRoomRosterRotationExtBytes, out.rotationExt))
				{
					out = {};
					return false;
				}
				out.hasRotationExt = true;
			}
			return true;
		}

		// ---- Persistent on-disk DNS fallback (<onlineDir>/server-address.json, BrawlOnline #1047) ----
		// ---- + Non-blocking async DNS cache + exponential backoff (1s -> 2s -> 5s -> 15s) ----
		// Guarantees MmUdpSocket::EnsureOpen() NEVER blocks on ::getaddrinfo() while callers
		// hold CoreBackend::Detail::g_mtx (prevents 2-5s emulation/overlay freezes on Wi-Fi drop).
		namespace
		{
			uint64_t ComputeMmDnsBackoffMs(uint32_t consecutiveFailures) noexcept
			{
				static constexpr uint64_t kBackoffMs[4] = { 1000ull, 2000ull, 5000ull, 15000ull };
				if (consecutiveFailures == 0u)
					return 0ull;
				const size_t idx = std::min<size_t>(static_cast<size_t>(consecutiveFailures - 1u), 3u);
				return kBackoffMs[idx];
			}

			uint64_t WallNowEpochSecs() noexcept
			{
				const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
					std::chrono::system_clock::now().time_since_epoch()).count();
				return (secs > 0) ? static_cast<uint64_t>(secs) : 0ull;
			}

			std::string FormatDnsFallbackAge(uint64_t ageSecs)
			{
				if (ageSecs < 60ull)
					return std::to_string(ageSecs) + "s";
				if (ageSecs < 3600ull)
					return std::to_string(ageSecs / 60ull) + "m";
				if (ageSecs < 172800ull)
					return std::to_string(ageSecs / 3600ull) + "h";
				return std::to_string(ageSecs / 86400ull) + "d";
			}

			bool IsRawIpLiteralOrLoopbackHost(std::string_view rawHost) noexcept
			{
				std::string clean = ToLowerAscii(rawHost);
				if (clean.size() >= 2u && clean.front() == '[' && clean.back() == ']')
					clean = clean.substr(1u, clean.size() - 2u);
				if (clean.empty() || clean.size() > 255u || wiiunet::udp::host_has_unsafe_chars(clean))
					return true;
				if (wiiunet::udp::is_localhost_name(clean))
					return true;
				in_addr a4{};
				if (::inet_pton(AF_INET, clean.c_str(), &a4) == 1)
					return true;
				in6_addr a6{};
				if (::inet_pton(AF_INET6, clean.c_str(), &a6) == 1)
					return true;
				return false;
			}

			bool IsCacheableServerIpv4Text(std::string_view text, sockaddr_storage* outAddr = nullptr) noexcept
			{
				if (text.empty() || text.size() > 45u)
					return false;
				std::string s(text);
				in_addr a{};
				if (::inet_pton(AF_INET, s.c_str(), &a) != 1)
					return false;
				const uint32_t host = ntohl(a.s_addr);
				const uint32_t firstOctet = (host >> 24) & 0xFFu;
				if (a.s_addr == 0u || firstOctet == 0u || firstOctet == 127u || firstOctet >= 224u)
					return false;
				if (outAddr)
				{
					std::memset(outAddr, 0, sizeof(*outAddr));
					auto* sin4 = reinterpret_cast<sockaddr_in*>(outAddr);
					sin4->sin_family = AF_INET;
					sin4->sin_addr = a;
					sin4->sin_port = 0;
				}
				return true;
			}

			bool IsCacheableServerIpv6Text(std::string_view text, sockaddr_storage* outAddr = nullptr) noexcept
			{
				if (text.empty() || text.size() > 64u)
					return false;
				std::string s(text);
				if (s.size() >= 2u && s.front() == '[' && s.back() == ']')
					s = s.substr(1u, s.size() - 2u);
				in6_addr a{};
				if (::inet_pton(AF_INET6, s.c_str(), &a) != 1)
					return false;
				const auto* b = reinterpret_cast<const uint8_t*>(&a);
				bool allZero = true;
				bool isLo = true;
				for (size_t i = 0u; i < 16u; ++i)
				{
					if (b[i] != 0u) allZero = false;
					if (i < 15u ? (b[i] != 0u) : (b[i] != 1u)) isLo = false;
				}
				if (allZero || isLo || b[0] == 0xFFu)
					return false;
				if (outAddr)
				{
					std::memset(outAddr, 0, sizeof(*outAddr));
					auto* sin6 = reinterpret_cast<sockaddr_in6*>(outAddr);
					sin6->sin6_family = AF_INET6;
					sin6->sin6_addr = a;
					sin6->sin6_port = 0;
				}
				return true;
			}

			std::string FormatSockAddrIpText(const sockaddr_storage& addr, int family)
			{
				char buf[INET6_ADDRSTRLEN]{};
				if (family == AF_INET)
				{
					const auto* sin4 = reinterpret_cast<const sockaddr_in*>(&addr);
					if (::inet_ntop(AF_INET, &sin4->sin_addr, buf, sizeof(buf)))
						return std::string(buf);
				}
				else if (family == AF_INET6)
				{
					const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&addr);
					if (::inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)))
						return std::string(buf);
				}
				return {};
			}

			bool WriteFileAtomicBytes(const std::filesystem::path& dst, const std::string& content) noexcept
			{
				if (dst.empty())
					return false;
				try
				{
					std::error_code ec;
					if (dst.has_parent_path())
						std::filesystem::create_directories(dst.parent_path(), ec);
					static std::atomic<uint64_t> s_tmpSeq{ 0ull };
					const uint64_t seq = s_tmpSeq.fetch_add(1ull, std::memory_order_relaxed);
#if defined(_WIN32)
					const unsigned long pid = static_cast<unsigned long>(_getpid());
					std::filesystem::path tmp = dst;
					tmp += L".tmp." + std::to_wstring(pid) + L"." + std::to_wstring(seq);
#else
					const unsigned long pid = static_cast<unsigned long>(::getpid());
					std::filesystem::path tmp = dst;
					tmp += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
#endif
					{
						std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
						if (!ofs.is_open())
							return false;
						ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
						ofs.flush();
						if (!ofs.good())
						{
							ofs.close();
							std::filesystem::remove(tmp, ec);
							return false;
						}
					}
#if defined(_WIN32)
					if (!::MoveFileExW(tmp.c_str(), dst.c_str(),
					                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
					{
						std::filesystem::remove(tmp, ec);
						return false;
					}
					return true;
#else
					if (::rename(tmp.c_str(), dst.c_str()) != 0)
					{
						std::filesystem::remove(tmp, ec);
						return false;
					}
					return true;
#endif
				}
				catch (...)
				{
					return false;
				}
			}

			struct PersistedHostAddresses
			{
				std::string address4;
				std::string address6;
				uint64_t updatedAt = 0ull;
			};

			struct ServerAddressDiskState
			{
				static constexpr size_t kMaxFileBytes = 16384u;
				static constexpr size_t kMaxPersistedHosts = 16u;
				static constexpr uint64_t kStaleWarnAgeSecs = 7ull * 86400ull;

				std::mutex mtx;
				std::filesystem::path filePath;
				bool loaded = false;
				std::string primaryHost;
				std::unordered_map<std::string, PersistedHostAddresses> hosts;

				void LoadLocked()
				{
					if (loaded)
						return;
					loaded = true;
					if (filePath.empty())
						return;
					std::error_code ec;
					if (!std::filesystem::is_regular_file(filePath, ec) || ec)
						return;
					const auto sz = std::filesystem::file_size(filePath, ec);
					if (ec || sz == 0u || sz > kMaxFileBytes)
						return;
					std::ifstream ifs(filePath, std::ios::binary);
					if (!ifs.is_open())
						return;
					std::string text(static_cast<size_t>(sz), '\0');
					ifs.read(text.data(), static_cast<std::streamsize>(text.size()));
					if (!ifs.good() && !ifs.eof())
						return;
					if (!Hygiene::ValidateJsonNestingDepth(text))
						return;
					picojson::value root;
					if (!picojson::parse(root, text).empty() || !root.is<picojson::object>())
						return;
					const auto& obj = root.get<picojson::object>();

					auto ingestHostEntry = [&](const std::string& rawHost, const picojson::object& o) {
						if (hosts.size() >= kMaxPersistedHosts)
							return;
						const std::string h = ToLowerAscii(rawHost);
						if (IsRawIpLiteralOrLoopbackHost(h))
							return;
						PersistedHostAddresses entry{};
						if (auto it4 = o.find("address"); it4 != o.end() && it4->second.is<std::string>())
						{
							const std::string& a4 = it4->second.get<std::string>();
							if (IsCacheableServerIpv4Text(a4))
								entry.address4 = a4;
						}
						if (auto it6 = o.find("address6"); it6 != o.end() && it6->second.is<std::string>())
						{
							const std::string& a6 = it6->second.get<std::string>();
							if (IsCacheableServerIpv6Text(a6))
								entry.address6 = a6;
						}
						if (auto itTs = o.find("updatedAt"); itTs != o.end() && itTs->second.is<double>())
						{
							const double d = itTs->second.get<double>();
							if (d > 0.0 && d < 4102444800.0)
								entry.updatedAt = static_cast<uint64_t>(d);
						}
						if (entry.address4.empty() && entry.address6.empty())
							return;
						auto& dst = hosts[h];
						if (!entry.address4.empty())
							dst.address4 = entry.address4;
						if (!entry.address6.empty())
							dst.address6 = entry.address6;
						if (entry.updatedAt > dst.updatedAt)
							dst.updatedAt = entry.updatedAt;
					};

					// Top-level BrawlOnline-compatible fields ("host", "address", optional "address6", "updatedAt").
					if (auto itH = obj.find("host"); itH != obj.end() && itH->second.is<std::string>())
					{
						const std::string topHost = ToLowerAscii(itH->second.get<std::string>());
						ingestHostEntry(topHost, obj);
						if (hosts.find(topHost) != hosts.end())
							primaryHost = topHost;
					}
					// Multi-host map ("hosts": { "mm.4glory.gg": {...}, "mm6.4glory.gg": {...} }).
					if (auto itM = obj.find("hosts"); itM != obj.end() && itM->second.is<picojson::object>())
					{
						for (const auto& [k, v] : itM->second.get<picojson::object>())
						{
							if (v.is<picojson::object>())
								ingestHostEntry(k, v.get<picojson::object>());
						}
					}
				}

				void SaveLocked() const
				{
					if (filePath.empty() || hosts.empty())
						return;
					picojson::object root;
					std::string topKey = primaryHost;
					if (topKey.empty() || hosts.find(topKey) == hosts.end())
						topKey = hosts.begin()->first;
					if (auto itTop = hosts.find(topKey); itTop != hosts.end())
					{
						root["host"] = picojson::value(itTop->first);
						if (!itTop->second.address4.empty())
							root["address"] = picojson::value(itTop->second.address4);
						if (!itTop->second.address6.empty())
							root["address6"] = picojson::value(itTop->second.address6);
						if (itTop->second.updatedAt != 0ull)
							root["updatedAt"] = picojson::value(static_cast<double>(itTop->second.updatedAt));
					}
					picojson::object hostsObj;
					for (const auto& [h, e] : hosts)
					{
						picojson::object ho;
						if (!e.address4.empty())
							ho["address"] = picojson::value(e.address4);
						if (!e.address6.empty())
							ho["address6"] = picojson::value(e.address6);
						if (e.updatedAt != 0ull)
							ho["updatedAt"] = picojson::value(static_cast<double>(e.updatedAt));
						hostsObj[h] = picojson::value(ho);
					}
					root["hosts"] = picojson::value(hostsObj);
					(void)WriteFileAtomicBytes(filePath, picojson::value(root).serialize());
				}
			};

			ServerAddressDiskState& GlobalServerAddressDisk()
			{
				static auto* const s = new ServerAddressDiskState();
				return *s;
			}

			struct MmAsyncDnsEntry
			{
				bool inFlight = false;
				bool hasResolved = false;
				bool usingFallback = false;
				int family = AF_INET;
				sockaddr_storage addr{};
				wiiunet::udp::SockLen addrLen = 0;
				uint64_t cacheExpiresMs = 0ull;
				uint32_t consecutiveFailures = 0u;
				uint64_t nextRetryMs = 0ull;
			};

			struct MmAsyncDnsState
			{
				static constexpr uint64_t kPositiveTtlMs = 60'000ull;
				static constexpr uint32_t kMaxInFlightWorkers = 4u;
				static constexpr size_t kMaxCachedHosts = 64u;

				std::mutex mtx;
				std::unordered_map<std::string, MmAsyncDnsEntry> entries;
				std::atomic<uint32_t> activeWorkers{ 0u };
				MmDnsResolverFn testResolver;

				bool TryAcquireWorkerSlot() noexcept
				{
					uint32_t cur = activeWorkers.load(std::memory_order_relaxed);
					while (cur < kMaxInFlightWorkers)
					{
						if (activeWorkers.compare_exchange_weak(
							cur, cur + 1u, std::memory_order_acq_rel, std::memory_order_relaxed))
							return true;
					}
					return false;
				}

				void ReleaseWorkerSlot() noexcept
				{
					uint32_t cur = activeWorkers.load(std::memory_order_relaxed);
					while (cur > 0u)
					{
						if (activeWorkers.compare_exchange_weak(
							cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_relaxed))
							return;
					}
				}
			};

			MmAsyncDnsState& GlobalMmAsyncDns()
			{
				// Intentionally immortal so detached DNS workers completing near process exit
				// never touch a destroyed state object.
				static auto* const s = new MmAsyncDnsState();
				return *s;
			}

			bool TryResolveHostAsyncNonBlocking(const std::string& host,
			                                    uint16_t port,
			                                    sockaddr_storage& outAddr,
			                                    wiiunet::udp::SockLen& outAddrLen,
			                                    int& outFamily) noexcept
			{
				if (host.empty() || host.size() > 255u || wiiunet::udp::host_has_unsafe_chars(host))
					return false;

				const std::string key = ToLowerAscii(host);
				const uint64_t nowMs = MonotonicNowMs();
				MmAsyncDnsState& dns = GlobalMmAsyncDns();

				bool shouldSpawn = false;
				bool tryDiskFallback = false;
				bool logFallbackTransition = false;
				MmDnsResolverFn resolverHook;
				{
					std::lock_guard lk(dns.mtx);
					resolverHook = dns.testResolver;
					auto it = dns.entries.find(key);
					if (it != dns.entries.end())
					{
						const MmAsyncDnsEntry& e = it->second;
						if (e.hasResolved && nowMs < e.cacheExpiresMs && e.addrLen > 0)
						{
							outAddr = e.addr;
							outAddrLen = e.addrLen;
							outFamily = e.family;
							if (outFamily == AF_INET)
								reinterpret_cast<sockaddr_in*>(&outAddr)->sin_port = htons(port);
							else if (outFamily == AF_INET6)
								reinterpret_cast<sockaddr_in6*>(&outAddr)->sin6_port = htons(port);
							return true;
						}
						if (e.consecutiveFailures > 0u)
						{
							tryDiskFallback = true;
							logFallbackTransition = !e.usingFallback;
						}
						if (!e.inFlight && nowMs >= e.nextRetryMs && dns.TryAcquireWorkerSlot())
						{
							it->second.inFlight = true;
							shouldSpawn = true;
						}
					}
					else
					{
						if (dns.entries.size() >= MmAsyncDnsState::kMaxCachedHosts)
						{
							for (auto ev = dns.entries.begin(); ev != dns.entries.end(); ++ev)
							{
								if (!ev->second.inFlight)
								{
									dns.entries.erase(ev);
									break;
								}
							}
						}
						if (dns.TryAcquireWorkerSlot())
						{
							dns.entries[key].inFlight = true;
							shouldSpawn = true;
						}
					}
				}

				if (shouldSpawn)
				{
					try
					{
						std::thread([hostCopy = host, keyCopy = key, resolverCopy = std::move(resolverHook)]() {
							struct SlotRelease
							{
								~SlotRelease() noexcept { GlobalMmAsyncDns().ReleaseWorkerSlot(); }
							} releaseGuard;

							wiiunet::udp::ensure_wsa();
							bool ok = false;
							sockaddr_storage resolved{};
							wiiunet::udp::SockLen resolvedLen = 0;
							int resolvedFamily = AF_INET;
							bool hasExtraV6 = false;
							sockaddr_storage extraV6{};
							if (resolverCopy)
							{
								ok = resolverCopy(hostCopy, resolved, resolvedLen, resolvedFamily);
								if (ok)
								{
									if (resolvedFamily == AF_INET)
										reinterpret_cast<sockaddr_in*>(&resolved)->sin_port = 0;
									else if (resolvedFamily == AF_INET6)
										reinterpret_cast<sockaddr_in6*>(&resolved)->sin6_port = 0;
								}
							}
							else
							{
								addrinfo hints{};
								hints.ai_family = AF_UNSPEC;
								hints.ai_socktype = SOCK_DGRAM;
								hints.ai_protocol = IPPROTO_UDP;
								addrinfo* res = nullptr;
								if (::getaddrinfo(hostCopy.c_str(), nullptr, &hints, &res) == 0 && res)
								{
									addrinfo* chosen4 = nullptr;
									addrinfo* chosen6 = nullptr;
									for (addrinfo* p = res; p; p = p->ai_next)
									{
										if (p->ai_family == AF_INET && !chosen4)
											chosen4 = p;
										else if (p->ai_family == AF_INET6 && !chosen6)
											chosen6 = p;
									}
									addrinfo* chosen = chosen4 ? chosen4 : (chosen6 ? chosen6 : res);
									if (chosen->ai_addr && chosen->ai_addrlen <= sizeof(resolved))
									{
										std::memcpy(&resolved, chosen->ai_addr, chosen->ai_addrlen);
										resolvedLen = static_cast<wiiunet::udp::SockLen>(chosen->ai_addrlen);
										resolvedFamily = chosen->ai_family;
										if (resolvedFamily == AF_INET)
											reinterpret_cast<sockaddr_in*>(&resolved)->sin_port = 0;
										else if (resolvedFamily == AF_INET6)
											reinterpret_cast<sockaddr_in6*>(&resolved)->sin6_port = 0;
										ok = true;
									}
									if (chosen4 && chosen6 && chosen6->ai_addr && chosen6->ai_addrlen <= sizeof(extraV6))
									{
										std::memcpy(&extraV6, chosen6->ai_addr, chosen6->ai_addrlen);
										reinterpret_cast<sockaddr_in6*>(&extraV6)->sin6_port = 0;
										hasExtraV6 = true;
									}
									::freeaddrinfo(res);
								}
							}

							if (ok)
							{
								RecordResolvedServerAddress(hostCopy, resolvedFamily, resolved);
								if (hasExtraV6)
									RecordResolvedServerAddress(hostCopy, AF_INET6, extraV6);
							}

							const uint64_t doneMs = MonotonicNowMs();
							bool emitRecovery = false;
							{
								MmAsyncDnsState& state = GlobalMmAsyncDns();
								std::lock_guard lk(state.mtx);
								MmAsyncDnsEntry& entry = state.entries[keyCopy];
								entry.inFlight = false;
								if (ok)
								{
									emitRecovery = entry.usingFallback;
									entry.usingFallback = false;
									entry.hasResolved = true;
									entry.addr = resolved;
									entry.addrLen = resolvedLen;
									entry.family = resolvedFamily;
									entry.cacheExpiresMs = doneMs + MmAsyncDnsState::kPositiveTtlMs;
									entry.consecutiveFailures = 0u;
									entry.nextRetryMs = 0ull;
								}
								else
								{
									entry.hasResolved = false;
									++entry.consecutiveFailures;
									entry.nextRetryMs = doneMs + ComputeMmDnsBackoffMs(entry.consecutiveFailures);
								}
							}
							if (emitRecovery)
							{
								const std::string addrText = FormatSockAddrIpText(resolved, resolvedFamily);
								EmitLog("[4GloryNet] DNS lookup for " + hostCopy + " recovered" +
									(!addrText.empty() ? (": " + addrText) : ""));
							}
						}).detach();
					}
					catch (...)
					{
						dns.ReleaseWorkerSlot();
						std::lock_guard lk(dns.mtx);
						auto it = dns.entries.find(key);
						if (it != dns.entries.end())
						{
							it->second.inFlight = false;
							++it->second.consecutiveFailures;
							it->second.nextRetryMs = MonotonicNowMs() + ComputeMmDnsBackoffMs(it->second.consecutiveFailures);
						}
					}
				}

				if (tryDiskFallback)
				{
					uint64_t ageSecs = 0ull;
					if (LookupCachedServerAddress(host, AF_UNSPEC, outAddr, outAddrLen, outFamily, &ageSecs))
					{
						if (outFamily == AF_INET)
							reinterpret_cast<sockaddr_in*>(&outAddr)->sin_port = htons(port);
						else if (outFamily == AF_INET6)
							reinterpret_cast<sockaddr_in6*>(&outAddr)->sin6_port = htons(port);
						bool shouldLog = false;
						{
							std::lock_guard lk(dns.mtx);
							auto it = dns.entries.find(key);
							if (it != dns.entries.end() && !it->second.usingFallback)
							{
								it->second.usingFallback = true;
								shouldLog = true;
							}
							else if (logFallbackTransition)
							{
								shouldLog = true;
							}
						}
						if (shouldLog)
						{
							const std::string addrText = FormatSockAddrIpText(outAddr, outFamily);
							std::string msg = "[4GloryNet] DNS lookup for " + host +
								" failed; using cached server address " + addrText +
								" (saved " + FormatDnsFallbackAge(ageSecs) + " ago)";
							if (ageSecs >= ServerAddressDiskState::kStaleWarnAgeSecs)
								msg += " - cached address is stale";
							EmitLog(msg);
						}
						return true;
					}
				}
				return false;
			}
		} // namespace

		void SetServerAddressCacheDir(const std::filesystem::path& onlineDir)
		{
			auto& disk = GlobalServerAddressDisk();
			std::lock_guard lk(disk.mtx);
			const std::filesystem::path nextPath = onlineDir.empty()
				? std::filesystem::path{}
				: (onlineDir / "server-address.json");
			if (disk.filePath != nextPath)
			{
				disk.filePath = nextPath;
				disk.loaded = false;
				disk.primaryHost.clear();
				disk.hosts.clear();
			}
		}

		void RecordResolvedServerAddress(std::string_view host, int family, const sockaddr_storage& addr)
		{
			const std::string key = ToLowerAscii(host);
			if (IsRawIpLiteralOrLoopbackHost(key))
				return;
			const std::string text = FormatSockAddrIpText(addr, family);
			if (family == AF_INET)
			{
				if (!IsCacheableServerIpv4Text(text))
					return;
			}
			else if (family == AF_INET6)
			{
				if (!IsCacheableServerIpv6Text(text))
					return;
			}
			else
			{
				return;
			}

			auto& disk = GlobalServerAddressDisk();
			std::lock_guard lk(disk.mtx);
			disk.LoadLocked();
			auto it = disk.hosts.find(key);
			if (it == disk.hosts.end() && disk.hosts.size() >= ServerAddressDiskState::kMaxPersistedHosts)
				return;
			PersistedHostAddresses& entry = disk.hosts[key];
			bool changed = false;
			if (family == AF_INET && entry.address4 != text)
			{
				entry.address4 = text;
				changed = true;
			}
			else if (family == AF_INET6 && entry.address6 != text)
			{
				entry.address6 = text;
				changed = true;
			}
			if (disk.primaryHost.empty() || key == kDefaultMmHost)
			{
				if (disk.primaryHost != key)
				{
					disk.primaryHost = key;
					changed = true;
				}
			}
			if (changed)
			{
				entry.updatedAt = WallNowEpochSecs();
				disk.SaveLocked();
			}
		}

		bool LookupCachedServerAddress(std::string_view host,
		                               int preferredFamily,
		                               sockaddr_storage& outAddr,
		                               wiiunet::udp::SockLen& outAddrLen,
		                               int& outFamily,
		                               uint64_t* outAgeSecs)
		{
			if (outAgeSecs)
				*outAgeSecs = 0ull;
			const std::string key = ToLowerAscii(host);
			if (IsRawIpLiteralOrLoopbackHost(key))
				return false;

			auto& disk = GlobalServerAddressDisk();
			std::lock_guard lk(disk.mtx);
			disk.LoadLocked();
			const auto it = disk.hosts.find(key);
			if (it == disk.hosts.end())
				return false;
			const PersistedHostAddresses& e = it->second;

			auto tryV4 = [&]() -> bool {
				if (e.address4.empty() || !IsCacheableServerIpv4Text(e.address4, &outAddr))
					return false;
				outAddrLen = static_cast<wiiunet::udp::SockLen>(sizeof(sockaddr_in));
				outFamily = AF_INET;
				return true;
			};
			auto tryV6 = [&]() -> bool {
				if (e.address6.empty() || !IsCacheableServerIpv6Text(e.address6, &outAddr))
					return false;
				outAddrLen = static_cast<wiiunet::udp::SockLen>(sizeof(sockaddr_in6));
				outFamily = AF_INET6;
				return true;
			};

			bool found = false;
			if (preferredFamily == AF_INET)
				found = tryV4();
			else if (preferredFamily == AF_INET6)
				found = tryV6();
			else
				found = tryV4() || tryV6();

			if (!found)
				return false;
			if (outAgeSecs && e.updatedAt != 0ull)
			{
				const uint64_t nowSecs = WallNowEpochSecs();
				*outAgeSecs = (nowSecs >= e.updatedAt) ? (nowSecs - e.updatedAt) : 0ull;
			}
			return true;
		}

		bool LookupCachedServerIpv6(std::string_view host,
		                            uint16_t port,
		                            wiiunet::Ipv6Endpoint& outEp,
		                            uint64_t* outAgeSecs)
		{
			outEp = {};
			if (port == 0u)
				return false;
			sockaddr_storage ss{};
			wiiunet::udp::SockLen ssLen = 0;
			int fam = 0;
			if (!LookupCachedServerAddress(host, AF_INET6, ss, ssLen, fam, outAgeSecs) || fam != AF_INET6)
				return false;
			const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&ss);
			std::memcpy(outEp.addr.data(), &sin6->sin6_addr, 16u);
			outEp.port = port;
			outEp.valid = true;
			return true;
		}

		void SetMmDnsResolverForTesting(MmDnsResolverFn fn)
		{
			auto& dns = GlobalMmAsyncDns();
			std::lock_guard lk(dns.mtx);
			dns.testResolver = std::move(fn);
			dns.entries.clear();
		}

		void SetServerAddressCachePathForTesting(const std::filesystem::path& path)
		{
			auto& disk = GlobalServerAddressDisk();
			std::lock_guard lk(disk.mtx);
			disk.filePath = path;
			disk.loaded = false;
			disk.primaryHost.clear();
			disk.hosts.clear();
		}

		void ResetMmDnsAndServerAddressCacheForTesting()
		{
			{
				auto& dns = GlobalMmAsyncDns();
				std::lock_guard lk(dns.mtx);
				dns.testResolver = nullptr;
				dns.entries.clear();
			}
			{
				auto& disk = GlobalServerAddressDisk();
				std::lock_guard lk(disk.mtx);
				disk.filePath.clear();
				disk.loaded = false;
				disk.primaryHost.clear();
				disk.hosts.clear();
			}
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
			return EnsureOpenWithLocalPort(m_preferredManualPort);
		}

		bool MmUdpSocket::EnsureOpenWithLocalPort(uint16_t preferredLocalPort)
		{
			if (ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				return false;
			if (m_sock != wiiunet::udp::kBadSock && m_peerResolved)
			{
				if (preferredLocalPort == 0u || LocalPort() == preferredLocalPort)
					return true;
				Close();
			}
			m_lastBindFellBack = false;
			m_lastManualBindError = 0;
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
			if (wiiunet::udp::is_localhost_name(unbracketed))
			{
				sin4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				std::memcpy(&m_peerAddr, &sin4, sizeof(sin4));
				m_peerAddrLen = static_cast<wiiunet::udp::SockLen>(sizeof(sin4));
				m_family = AF_INET;
				m_peerResolved = true;
			}
			else if (::inet_pton(AF_INET, unbracketed.c_str(), &sin4.sin_addr) == 1)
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
					// Never run blocking ::getaddrinfo() while callers hold CoreBackend::Detail::g_mtx.
					// Kick off an off-lock async lookup with 1s->2s->5s->15s exponential backoff on failure.
					m_peerResolved = TryResolveHostAsyncNonBlocking(
						unbracketed, m_port, m_peerAddr, m_peerAddrLen, m_family);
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
			const auto chosenAdapter = (!peerIsLoopback && !useLoopbackBind)
				? NatTraversal::GlobalNatTraversal().ActiveChosenAdapter()
				: std::nullopt;

			if (m_family == AF_INET)
			{
				if (chosenAdapter.has_value())
					(void)wiiunet::apply_chosen_adapter(m_sock, *chosenAdapter, /*ipv6=*/false);
				sockaddr_in bindAddr{};
				bindAddr.sin_family = AF_INET;
				bindAddr.sin_addr.s_addr = htonl(useLoopbackBind ? INADDR_LOOPBACK : INADDR_ANY);
				bindAddr.sin_port = htons(preferredLocalPort);
				if (::bind(m_sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) != 0 &&
				    preferredLocalPort != 0u)
				{
#if defined(_WIN32)
					const int bindErr = ::WSAGetLastError();
#else
					const int bindErr = errno;
#endif
					m_lastBindFellBack = true;
					m_lastManualBindError = bindErr;
					bindAddr.sin_port = 0;
					(void)::bind(m_sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr));
					EmitLog("[4GloryNet] Manual UDP port " + std::to_string(preferredLocalPort) +
						" is busy/unavailable (err=" + std::to_string(bindErr) +
						"); falling back to automatic ephemeral port " + std::to_string(LocalPort()));
				}
			}
			else if (m_family == AF_INET6)
			{
				if (chosenAdapter.has_value())
					(void)wiiunet::apply_chosen_adapter(m_sock, *chosenAdapter, /*ipv6=*/true);
				sockaddr_in6 bindAddr6{};
				bindAddr6.sin6_family = AF_INET6;
				bindAddr6.sin6_addr = useLoopbackBind ? in6addr_loopback : in6addr_any;
				bindAddr6.sin6_port = htons(preferredLocalPort);
				if (::bind(m_sock, reinterpret_cast<const sockaddr*>(&bindAddr6), sizeof(bindAddr6)) != 0 &&
				    preferredLocalPort != 0u)
				{
#if defined(_WIN32)
					const int bindErr = ::WSAGetLastError();
#else
					const int bindErr = errno;
#endif
					m_lastBindFellBack = true;
					m_lastManualBindError = bindErr;
					bindAddr6.sin6_port = 0;
					(void)::bind(m_sock, reinterpret_cast<const sockaddr*>(&bindAddr6), sizeof(bindAddr6));
					EmitLog("[4GloryNet] Manual UDP port " + std::to_string(preferredLocalPort) +
						" (IPv6) is busy/unavailable (err=" + std::to_string(bindErr) +
						"); falling back to automatic ephemeral port " + std::to_string(LocalPort()));
				}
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
			if (ForGloryOnline::Hygiene::IsTrainingModpackActiveFromProcess())
				return false;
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
			const auto chosenAdapter = (!peerIsLoopback && !useLoopbackBind)
				? NatTraversal::GlobalNatTraversal().ActiveChosenAdapter()
				: std::nullopt;
			if (m_lastPeerFamily == AF_INET)
			{
				if (chosenAdapter.has_value())
					(void)wiiunet::apply_chosen_adapter(tmpSock, *chosenAdapter, /*ipv6=*/false);
				sockaddr_in bindAddr{};
				bindAddr.sin_family = AF_INET;
				bindAddr.sin_addr.s_addr = htonl(useLoopbackBind ? INADDR_LOOPBACK : INADDR_ANY);
				bindAddr.sin_port = 0;
				(void)::bind(tmpSock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr));
			}
			else if (m_lastPeerFamily == AF_INET6)
			{
				if (chosenAdapter.has_value())
					(void)wiiunet::apply_chosen_adapter(tmpSock, *chosenAdapter, /*ipv6=*/true);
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

		bool MmUdpSocket::SendTtlRouterOpener(uint32_t dstIpv4Be, uint16_t dstPort, int ttl) noexcept
		{
			if (m_sock == wiiunet::udp::kBadSock || m_family != AF_INET)
				return false;
			if (dstIpv4Be == 0u || dstPort == 0u)
				return false;
			if (!wiiunet::is_valid_unicast_ipv4_addr(dstIpv4Be) ||
			    wiiunet::is_loopback_ipv4_addr(dstIpv4Be) ||
			    wiiunet::is_rfc1918_lan_ipv4_addr(dstIpv4Be))
			{
				return false;
			}
			sockaddr_in dst{};
			dst.sin_family = AF_INET;
			dst.sin_addr.s_addr = dstIpv4Be;
			dst.sin_port = htons(dstPort);
			return wiiunet::udp::send_ttl_router_opener(m_sock, dst, ttl);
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
			if (const auto chosen = NatTraversal::GlobalNatTraversal().ActiveChosenAdapter();
			    chosen.has_value() && !chosen->address.empty())
			{
				in_addr chosenAddr{};
				if (::inet_pton(AF_INET, chosen->address.c_str(), &chosenAddr) == 1 &&
				    chosenAddr.s_addr != 0u)
				{
					return chosenAddr.s_addr;
				}
			}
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

		uint16_t GameplayPortReservation::EnsureReserved(uint16_t preferredPort) noexcept
		{
			if (m_sock != wiiunet::udp::kBadSock && m_port != 0u)
			{
				if (preferredPort == 0u || m_port == preferredPort)
					return m_port;
				Release();
			}
			m_fellBackToEphemeral = false;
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
			const uint16_t validPreferred = NatTraversal::NormalizeManualPort(preferredPort);
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(useLoopbackBind ? INADDR_LOOPBACK : INADDR_ANY);
			addr.sin_port = htons(validPreferred);
			if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
			{
				if (validPreferred != 0u)
				{
#if defined(_WIN32)
					const int bindErr = ::WSAGetLastError();
#else
					const int bindErr = errno;
#endif
					m_fellBackToEphemeral = true;
					addr.sin_port = 0;
					if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0)
					{
						wiiunet::udp::close_sock(s);
						return 0u;
					}
					sockaddr_in boundFb{};
					wiiunet::udp::SockLen fbLen = static_cast<wiiunet::udp::SockLen>(sizeof(boundFb));
					uint16_t fbPort = 0u;
					if (::getsockname(s, reinterpret_cast<sockaddr*>(&boundFb), &fbLen) == 0)
						fbPort = ntohs(boundFb.sin_port);
					EmitLog("[4GloryNet] Manual UDP port " + std::to_string(validPreferred) +
						" is busy/unavailable for gameplay reservation (err=" + std::to_string(bindErr) +
						"); falling back to automatic ephemeral port " + std::to_string(fbPort));
				}
				else
				{
					wiiunet::udp::close_sock(s);
					return 0u;
				}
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
