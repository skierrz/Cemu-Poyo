// Thin Cemu-Poyo adapter mounting shared libs/smash4_online/ behind OnlinePlugin::IPlugin
// and routing 4Glory matchmaking + rollback transport through libwiiunet (SM4R relay + crossplay).
// Zero edits to Poyo JIT, RollbackCow, Cafe OS HLE, IOSU, or BrawlOnline/Smash4 plugins.

#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Rollback/RollbackNet.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"
#include "imgui/imgui_extension.h"
#include "input/InputManager.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WPADController.h"

#include "smash4_online/adapters/engine_adapter_contract.h"
#include "smash4_online/guest_layout.h"
#include "smash4_online/hook_registry.h"
#include "smash4_online/host.h"
#include "smash4_online/matchmaking_client.h"
#include "smash4_online/online_session.h"
#include "smash4_online/persistence.h"
#include "smash4_online/save_unlock_plugin.h"
#include "smash4_online/stage_strike_state.h"
#include "smash4_online/wave1_policy.h"
#include "wiiunet/smash4/hpad_policy.h"
#include "wiiunet/udp_socket.h"

#include <imgui.h>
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
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <winhttp.h>
#else
#include <unistd.h>
#endif

namespace ForGloryOnline
{
	namespace
	{
		constexpr uint32_t kGuestScratchPoolSizeBytes = 256u * 1024u; // Dynamically allocated via RPLLoader_AllocateCodeCaveMem (zero overlap with GraphicPack patches)
		constexpr uint32_t kCssLumenScratchSlotCount = 16u;
		constexpr uint32_t kCssLumenScratchSlotBytes = 256u;
		constexpr uint32_t kCssLumenScratchTotalBytes = kCssLumenScratchSlotCount * kCssLumenScratchSlotBytes; // 4 KiB dynamically allocated via RPLLoader_AllocateCodeCaveMem
		constexpr size_t kMaxHookSlots = 256u;
		constexpr const char* kDefaultMmHost = "mm.4glory.gg";
		constexpr uint16_t kDefaultMmPort = 43113u;
		constexpr uint64_t kIpcPollIntervalFrames = 15u;
		constexpr uint64_t kRoomStartRetryMs = 500u;
		constexpr uint64_t kRoomStartInitialDelayMs = 800u;

		// Verified USA v304 guest menu & scene transition addresses (all sig4-gated fail-closed).
		constexpr uint32_t kVaMenuButtonOpenView = 0x029ACE04u;
		constexpr uint32_t kVaMenuChangeView = 0x029ACEA4u;
		constexpr uint32_t kVaMenuBtnSeqUpdate = 0x029AD320u;
		constexpr uint32_t kVaMenuViewUpdate = 0x029ABDF0u;
		constexpr uint32_t kVaMenuViewOnDecideSlot = 0x029ABBE8u;
		constexpr uint32_t kVaMenuViewSetActive = 0x029ABF58u;
		constexpr uint32_t kVaMenuLayoutGetSelectedSlot = 0x0299F514u;
		constexpr uint32_t kVaMenuBtnSeqExitState = 0x029AD5C0u;
		constexpr uint32_t kVaMenuLayoutIdleState = 0x0299F7A0u;
		constexpr uint32_t kVaSceneRequestSetName = 0x033FD92Cu;
		constexpr uint32_t kVaSceneManagerPopScene = 0x033BA150u;
		constexpr uint32_t kVaStateMachineRequestState = 0x03400188u;
		constexpr uint32_t kVaMenuSequenceSceneName = 0x10004590u;
		constexpr uint32_t kVaMeleeLocalSeqSceneName = 0x100CCB20u;
		constexpr uint32_t kVtblMenuViewWifiScene = 0x1010F20Cu;
		constexpr uint32_t kVtblMenuViewWifiFriendSubScene = 0x1002397Cu;
		constexpr uint32_t kVtblMenuViewWifiOtherScene = 0x1010F05Cu;
		constexpr uint32_t kVaCssAllowSoloReadyFlag =
			smash4_online::guest_layout::kAddrLocalCssBlock + smash4_online::plugins::css_v304::kCssSessionAllowSoloReadyOff; // 0x1048C488
		constexpr uint32_t kVaLumenSetTextUtf16BySlot = 0x02895AB4u; // Takes panelDoc (*(node + 0x2C)), slotIdx (11..14), utf16Ptr
		constexpr uint32_t kVaLumenMcSetVisible = 0x03268704u;
		constexpr uint64_t kGameStatusHeartbeatFrames = 180u;

		constexpr std::array<uint32_t, 4> kSigMenuButtonOpenView = { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x90010014u };
		constexpr std::array<uint32_t, 4> kSigMenuChangeView = { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u };
		constexpr std::array<uint32_t, 4> kSigMenuBtnSeqUpdate = { 0x9421FFE8u, 0xBFA1000Cu, 0x7C0802A6u, 0x9001001Cu };
		constexpr std::array<uint32_t, 4> kSigMenuViewUpdate = { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u };
		constexpr std::array<uint32_t, 4> kSigMenuViewOnDecideSlot = { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u };
		constexpr std::array<uint32_t, 4> kSigMenuViewSetActive = { 0x9421FFE0u, 0xBFA10014u, 0x7C0802A6u, 0x7C7E1B78u };
		constexpr std::array<uint32_t, 4> kSigMenuLayoutGetSelectedSlot = { 0x80630064u, 0x4BFFF574u, 0x7C0802A6u, 0x9421FFF0u };
		constexpr std::array<uint32_t, 4> kSigSceneRequestSetName = { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u };
		constexpr std::array<uint32_t, 4> kSigSceneManagerPopScene = { 0x81830044u, 0x880C0051u, 0x2C000000u, 0x4C820020u };
		constexpr std::array<uint32_t, 4> kSigStateMachineRequestState = { 0x80030040u, 0x540C103Au, 0x7C8C192Eu, 0x4BFFFFE8u };
		constexpr std::array<uint32_t, 4> kSigLumenSetTextUtf16 = { 0x8063002Cu, 0x4B7FB264u, 0x7C0802A6u, 0x9421FBF0u };
		constexpr std::array<uint32_t, 4> kSigLumenSetTextUtf16BySlot = { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFF98u };
		constexpr std::array<uint32_t, 4> kSigLumenMcSetVisible = { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u };

		enum class InGameModalKind : uint8_t
		{
			None = 0,
			DirectCode = 1,
			RoomCode = 2,
		};

		std::string FormatUtcIso8601Now()
		{
			const auto now = std::chrono::system_clock::now();
			const std::time_t tt = std::chrono::system_clock::to_time_t(now);
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
			std::tm tmUtc{};
#ifdef _WIN32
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

		uint32_t MapDeadWifiBtnIdToActionId(uint32_t globalButtonId) noexcept
		{
			switch (globalButtonId)
			{
			case 15u: return smash4_online::kWifiTopActionEvents;
			case 16u: return smash4_online::kWifiTopActionTourney;
			case 17u: return smash4_online::kWifiTopActionSpectate;
			case 18u:
			case 19u: return smash4_online::kWifiTopActionOptions;
			case 20u: return smash4_online::kWifiTopActionShare;
			default:  return 0u;
			}
		}

		const char* ModePillLabelForQueue(smash4_online::MatchQueueMode mode) noexcept
		{
			switch (mode)
			{
			case smash4_online::MatchQueueMode::kRanked1v1:   return "RANKED";
			case smash4_online::MatchQueueMode::kDirect:      return "DIRECT";
			case smash4_online::MatchQueueMode::kWithFriends: return "ROOMS";
			default:                                          return "UNRANKED";
			}
		}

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

		bool ParseEnvBool4Glory(const char* suffix, bool defaultVal) noexcept
		{
			const char* raw = LookupEnv4Glory(suffix);
			bool out = defaultVal;
			if (smash4_online::parse_bool_flag(raw, out))
				return out;
			return defaultVal;
		}

		std::string ToLowerAscii(std::string_view s)
		{
			std::string out;
			out.reserve(s.size());
			for (unsigned char c : s)
				out.push_back(static_cast<char>(std::tolower(c)));
			return out;
		}

		std::string TrimAscii(std::string_view s)
		{
			size_t b = 0u;
			while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])))
				++b;
			size_t e = s.size();
			while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1u])))
				--e;
			return std::string(s.substr(b, e - b));
		}

		bool ParseHexSha256(std::string_view hexRaw, std::array<uint8_t, 32>& out) noexcept
		{
			while (!hexRaw.empty() && std::isspace(static_cast<unsigned char>(hexRaw.front())))
				hexRaw.remove_prefix(1u);
			while (!hexRaw.empty() && std::isspace(static_cast<unsigned char>(hexRaw.back())))
				hexRaw.remove_suffix(1u);
			if (hexRaw.size() != 64u)
				return false;
			auto hexNib = [](char c) noexcept -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
				if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
				return -1;
			};
			for (size_t i = 0; i < 32u; ++i)
			{
				const int hi = hexNib(hexRaw[i * 2u]);
				const int lo = hexNib(hexRaw[i * 2u + 1u]);
				if (hi < 0 || lo < 0)
					return false;
				out[i] = static_cast<uint8_t>((hi << 4) | lo);
			}
			return true;
		}

		std::string FormatHexSha256(const std::array<uint8_t, 32>& digest)
		{
			static constexpr char kHex[] = "0123456789abcdef";
			std::string out(64u, '0');
			for (size_t i = 0; i < 32u; ++i)
			{
				out[i * 2u] = kHex[(digest[i] >> 4) & 0x0Fu];
				out[i * 2u + 1u] = kHex[digest[i] & 0x0Fu];
			}
			return out;
		}

		bool ParseHostPort(std::string_view raw, std::string& hostOut, uint16_t& portOut, uint16_t defaultPort)
		{
			std::string s = TrimAscii(raw);
			if (s.empty())
				return false;
			if (s.rfind("udp://", 0) == 0)
				s.erase(0, 6);
			else if (s.rfind("http://", 0) == 0)
				s.erase(0, 7);
			else if (s.rfind("https://", 0) == 0)
				s.erase(0, 8);
			if (const size_t slash = s.find('/'); slash != std::string::npos)
				s.erase(slash);
			if (s.empty())
				return false;

			if (s.front() == '[')
			{
				const size_t close = s.find(']');
				if (close == std::string::npos)
					return false;
				hostOut = s.substr(1u, close - 1u);
				portOut = defaultPort;
				if (close + 1u < s.size() && s[close + 1u] == ':')
				{
					const unsigned long p = std::strtoul(s.c_str() + close + 2u, nullptr, 10);
					if (p > 0ul && p <= 65535ul)
						portOut = static_cast<uint16_t>(p);
				}
				return !hostOut.empty();
			}

			const size_t colon = s.rfind(':');
			if (colon != std::string::npos && s.find(':') == colon)
			{
				hostOut = s.substr(0u, colon);
				const unsigned long p = std::strtoul(s.c_str() + colon + 1u, nullptr, 10);
				portOut = (p > 0ul && p <= 65535ul) ? static_cast<uint16_t>(p) : defaultPort;
				return !hostOut.empty();
			}

			hostOut = s;
			portOut = defaultPort;
			return true;
		}

		uint64_t GenerateUniqueClientId(std::string_view uid, std::string_view tag) noexcept
		{
			uint64_t h = 14695981039346656037ull;
			auto mixByte = [&h](uint8_t b) noexcept {
				h ^= b;
				h *= 1099511628211ull;
			};
			auto mixU64 = [&mixByte](uint64_t v) noexcept {
				for (int i = 0; i < 8; ++i)
					mixByte(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
			};
			const uint64_t nowNs = static_cast<uint64_t>(
				std::chrono::steady_clock::now().time_since_epoch().count());
			const uint64_t wallNs = static_cast<uint64_t>(
				std::chrono::system_clock::now().time_since_epoch().count());
#ifdef _WIN32
			const uint64_t pid = static_cast<uint64_t>(::_getpid());
#else
			const uint64_t pid = static_cast<uint64_t>(::getpid());
#endif
			mixU64(nowNs);
			mixU64(wallNs);
			mixU64(pid);
			mixU64(reinterpret_cast<uintptr_t>(&uid));
			for (unsigned char c : uid)
				mixByte(c);
			for (unsigned char c : tag)
				mixByte(c);
			return (h != 0ull) ? h : (0x4647000000000001ull ^ pid);
		}

		uint64_t Fnv1aBytes(const uint8_t* data, size_t len) noexcept
		{
			uint64_t h = 14695981039346656037ull;
			for (size_t i = 0; i < len; ++i)
			{
				h ^= data[i];
				h *= 1099511628211ull;
			}
			return h;
		}

		bool ReadGuestCString(uint32_t va, std::string& out, size_t maxLen = 64u) noexcept
		{
			out.clear();
			if (va < 0x01000000u || !memory_isAddressRangeAccessible(va, 1u))
				return false;
			out.reserve(std::min<size_t>(maxLen, 64u));
			for (size_t i = 0; i < maxLen; ++i)
			{
				if (!memory_isAddressRangeAccessible(va + static_cast<uint32_t>(i), 1u))
					return false;
				const char c = static_cast<char>(*memory_getPointerFromVirtualOffset(va + static_cast<uint32_t>(i)));
				if (c == '\0')
					return true;
				out.push_back(c);
			}
			return true;
		}

		uint32_t ReadGuestBE32(uint32_t va) noexcept
		{
			if (va < 0x01000000u || !memory_isAddressRangeAccessible(va, 4u))
				return 0u;
			const uint8_t* p = memory_getPointerFromVirtualOffset(va);
			return (static_cast<uint32_t>(p[0]) << 24) |
			       (static_cast<uint32_t>(p[1]) << 16) |
			       (static_cast<uint32_t>(p[2]) << 8) |
			       static_cast<uint32_t>(p[3]);
		}

		uint8_t ReadGuestU8(uint32_t va) noexcept
		{
			if (va < 0x01000000u || !memory_isAddressRangeAccessible(va, 1u))
				return 0u;
			return *memory_getPointerFromVirtualOffset(va);
		}

		void WriteGuestU8(uint32_t va, uint8_t v) noexcept
		{
			if (va < 0x01000000u || !memory_isAddressRangeAccessible(va, 1u))
				return;
			uint8_t* p = memory_getPointerFromVirtualOffset(va);
			Rollback::EnsureWritable(p, 1u);
			*p = v;
		}

		void WriteGuestBE16(uint32_t va, uint16_t v) noexcept
		{
			if (va < 0x01000000u || !memory_isAddressRangeAccessible(va, 2u))
				return;
			uint8_t* p = memory_getPointerFromVirtualOffset(va);
			Rollback::EnsureWritable(p, 2u);
			p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
			p[1] = static_cast<uint8_t>(v & 0xFFu);
		}

		void WriteGuestBE32(uint32_t va, uint32_t v) noexcept
		{
			if (va < 0x01000000u || !memory_isAddressRangeAccessible(va, 4u))
				return;
			uint8_t* p = memory_getPointerFromVirtualOffset(va);
			Rollback::EnsureWritable(p, 4u);
			p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
			p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
			p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
			p[3] = static_cast<uint8_t>(v & 0xFFu);
		}

		uint8_t ClampRetailTriggerByte(uint8_t raw) noexcept
		{
			const int v = static_cast<int>(raw);
			if (v <= wiiunet::smash4::kTriggerDeadzone)
				return 0u;
			return static_cast<uint8_t>(std::min(v - wiiunet::smash4::kTriggerDeadzone, wiiunet::smash4::kTriggerMax));
		}

		wiiunet::smash4::Smash4Pad GcPadToSmash4Pad(const GameCube::PadStatus& gc) noexcept
		{
			wiiunet::smash4::Smash4Pad out{};
			if (!gc.IsConnected())
				return out;
			Rollback::PadInput p{};
			p.hasRawGC = true;
			p.rawGC = gc;
			const auto blob = Rollback::PackPadInputToWiiuNetBlob(p, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
			std::memcpy(&out, blob.data.data(), sizeof(out));
			return out;
		}

		bool ParseQueueModeFromName(std::string_view raw, smash4_online::MatchQueueMode& modeOut, uint8_t& maxPlayersOut) noexcept
		{
			const std::string s = ToLowerAscii(TrimAscii(raw));
			if (s.empty() || s == "unranked" || s == "unranked_1v1" || s == "for_glory_1v1" || s == "1v1")
			{
				modeOut = smash4_online::MatchQueueMode::kForGlory1v1;
				maxPlayersOut = 2u;
				return true;
			}
			if (s == "ranked" || s == "ranked_1v1")
			{
				modeOut = smash4_online::MatchQueueMode::kRanked1v1;
				maxPlayersOut = 2u;
				return true;
			}
			if (s == "twos" || s == "for_glory_team" || s == "unranked_2v2" || s == "2v2" || s == "teams")
			{
				modeOut = smash4_online::MatchQueueMode::kForGloryTeam;
				maxPlayersOut = 4u;
				return true;
			}
			if (s == "for_glory_smash" || s == "unranked_ffa" || s == "ffa")
			{
				modeOut = smash4_online::MatchQueueMode::kForGlorySmash;
				maxPlayersOut = 4u;
				return true;
			}
			if (s == "for_fun_smash" || s == "casual_ffa")
			{
				modeOut = smash4_online::MatchQueueMode::kForFunSmash;
				maxPlayersOut = 4u;
				return true;
			}
			if (s == "for_fun_team" || s == "casual_2v2")
			{
				modeOut = smash4_online::MatchQueueMode::kForFunTeam;
				maxPlayersOut = 4u;
				return true;
			}
			if (s == "direct")
			{
				modeOut = smash4_online::MatchQueueMode::kDirect;
				maxPlayersOut = 2u;
				return true;
			}
			return false;
		}

		struct UserJsonEndpoints
		{
			std::string mmHost;
			uint16_t mmPort = 0u;
			std::string relayHost;
			uint16_t relayPort = 0u;
			std::string region;
			std::string rankedOpponentVisibility;
		};

		void ParseUserJsonEndpoints(const std::filesystem::path& userJsonPath, UserJsonEndpoints& out)
		{
			out = UserJsonEndpoints{};
			std::error_code ec;
			if (userJsonPath.empty() || !std::filesystem::is_regular_file(userJsonPath, ec))
				return;
			std::ifstream f(userJsonPath, std::ios::in | std::ios::binary);
			if (!f.is_open())
				return;
			std::ostringstream ss;
			ss << f.rdbuf();
			picojson::value root;
			if (!picojson::parse(root, ss.str()).empty() || !root.is<picojson::object>())
				return;
			const auto& obj = root.get<picojson::object>();
			auto getStr = [&](const char* k) -> std::string {
				auto it = obj.find(k);
				return (it != obj.end() && it->second.is<std::string>()) ? TrimAscii(it->second.get<std::string>()) : std::string{};
			};
			auto getU16 = [&](const char* k) -> uint16_t {
				auto it = obj.find(k);
				if (it != obj.end() && it->second.is<double>())
				{
					const double v = it->second.get<double>();
					if (v > 0.0 && v <= 65535.0)
						return static_cast<uint16_t>(v);
				}
				return 0u;
			};

			out.mmHost = getStr("mmHost");
			if (out.mmHost.empty())
				out.mmHost = getStr("mm_host");
			out.mmPort = getU16("mmPort");
			if (out.mmPort == 0u)
				out.mmPort = getU16("mm_port");

			out.relayHost = getStr("relayHost");
			if (out.relayHost.empty())
				out.relayHost = getStr("relay_host");
			out.relayPort = getU16("relayPort");
			if (out.relayPort == 0u)
				out.relayPort = getU16("relay_port");
			out.region = getStr("region");
			out.rankedOpponentVisibility = getStr("rankedOpponentVisibility");
			if (out.rankedOpponentVisibility.empty())
				out.rankedOpponentVisibility = getStr("ranked_opponent_visibility");

			if (auto it = obj.find("relays"); it != obj.end() && it->second.is<picojson::array>())
			{
				for (const auto& entry : it->second.get<picojson::array>())
				{
					if (!entry.is<picojson::object>())
						continue;
					const auto& ro = entry.get<picojson::object>();
					auto rHost = ro.find("host");
					auto rPort = ro.find("port");
					auto rReg = ro.find("region");
					if (out.relayHost.empty() && rHost != ro.end() && rHost->second.is<std::string>() &&
					    rPort != ro.end() && rPort->second.is<double>())
					{
						const double pv = rPort->second.get<double>();
						if (pv > 0.0 && pv <= 65535.0)
						{
							out.relayHost = TrimAscii(rHost->second.get<std::string>());
							out.relayPort = static_cast<uint16_t>(pv);
						}
					}
					if (out.region.empty() && rReg != ro.end() && rReg->second.is<std::string>())
						out.region = TrimAscii(rReg->second.get<std::string>());
				}
			}
		}

		// ---- Non-Blocking UDP Socket for SM4M Matchmaking ----
		class NonBlockingMmSocket
		{
		public:
			NonBlockingMmSocket() = default;
			~NonBlockingMmSocket() { Close(); }

			NonBlockingMmSocket(const NonBlockingMmSocket&) = delete;
			NonBlockingMmSocket& operator=(const NonBlockingMmSocket&) = delete;

			bool ConfigureEndpoint(const std::string& host, uint16_t port)
			{
				const std::string cleanHost = TrimAscii(host);
				if (cleanHost.empty() || port == 0u)
					return false;
				if (m_host == cleanHost && m_port == port && m_sock != wiiunet::udp::kBadSock && m_peerResolved)
					return true;
				Close();
				m_host = cleanHost;
				m_port = port;
				return EnsureOpen();
			}

			bool EnsureOpen()
			{
				if (m_sock != wiiunet::udp::kBadSock && m_peerResolved)
					return true;
				if (m_host.empty() || m_port == 0u)
					return false;

				wiiunet::udp::ensure_wsa();
				std::memset(&m_peerAddr, 0, sizeof(m_peerAddr));
				m_peerAddrLen = 0;
				m_peerResolved = false;

				const std::string unbracketed = wiiunet::udp::strip_ipv6_brackets(m_host);
				if (wiiunet::udp::is_numeric_ipv4(unbracketed))
				{
					auto* sin = reinterpret_cast<sockaddr_in*>(&m_peerAddr);
					sin->sin_family = AF_INET;
					sin->sin_port = htons(m_port);
					if (inet_pton(AF_INET, unbracketed.c_str(), &sin->sin_addr) == 1)
					{
						m_family = AF_INET;
						m_peerAddrLen = static_cast<wiiunet::udp::SockLen>(sizeof(sockaddr_in));
						m_peerResolved = true;
					}
				}
				else if (wiiunet::udp::is_numeric_ipv6(m_host))
				{
					auto* sin6 = reinterpret_cast<sockaddr_in6*>(&m_peerAddr);
					sin6->sin6_family = AF_INET6;
					sin6->sin6_port = htons(m_port);
					if (inet_pton(AF_INET6, unbracketed.c_str(), &sin6->sin6_addr) == 1)
					{
						m_family = AF_INET6;
						m_peerAddrLen = static_cast<wiiunet::udp::SockLen>(sizeof(sockaddr_in6));
						m_peerResolved = true;
					}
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
					if (getaddrinfo(unbracketed.c_str(), portBuf, &hints, &res) == 0 && res)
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
						freeaddrinfo(res);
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
					++m_txCount;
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
					++m_rxCount;
					return true;
				}
				return false;
			}

			const std::string& Host() const noexcept { return m_host; }
			uint16_t Port() const noexcept { return m_port; }
			uint32_t LocalIpv4Be() const noexcept { return m_localIpv4Be; }
			uint64_t TxCount() const noexcept { return m_txCount; }
			uint64_t RxCount() const noexcept { return m_rxCount; }
			bool IsOpen() const noexcept { return m_sock != wiiunet::udp::kBadSock && m_peerResolved; }

		private:
			uint32_t DetectLocalIpv4ForTarget() const noexcept
			{
				if (m_family != AF_INET)
					return 0u;
				const auto* peer4 = reinterpret_cast<const sockaddr_in*>(&m_peerAddr);
				const uint32_t peerNet = peer4->sin_addr.s_addr;
				// Loopback target -> advertise 127.0.0.1 in network byte order (0x0100007F).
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
			uint64_t m_txCount = 0u;
			uint64_t m_rxCount = 0u;
		};

		// Reserves a unique local ephemeral UDP port so the port advertised to mm.exe
		// matches the exact listenPort bound by WiiuNetAdapter::OpenSocket() with zero race.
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

		// ---- Hardened Async WinHTTP POST (System32 only, redirects disabled, zero token logging) ----
		smash4_online::HttpPostResponse ExecuteHttpsPostBlocking(const smash4_online::HttpPostRequest& req)
		{
			smash4_online::HttpPostResponse resp{};
			if (!smash4_online::is_allowed_https_endpoint(req.url))
			{
				resp.error = "disallowed endpoint scheme/host";
				return resp;
			}
#ifdef _WIN32
			const bool isHttps = (req.url.rfind("https://", 0) == 0);
			const std::string_view rest = std::string_view(req.url).substr(isHttps ? 8u : 7u);
			const size_t slash = rest.find('/');
			const std::string_view authority = (slash == std::string_view::npos) ? rest : rest.substr(0u, slash);
			const std::string path = (slash == std::string_view::npos) ? std::string("/") : std::string(rest.substr(slash));
			std::string host;
			uint16_t port = isHttps ? 443u : 80u;
			if (!authority.empty() && authority.front() == '[')
			{
				const size_t close = authority.find(']');
				if (close == std::string_view::npos)
				{
					resp.error = "malformed IPv6 host";
					return resp;
				}
				host = std::string(authority.substr(1u, close - 1u));
				if (close + 1u < authority.size() && authority[close + 1u] == ':')
					port = static_cast<uint16_t>(std::strtoul(std::string(authority.substr(close + 2u)).c_str(), nullptr, 10));
			}
			else
			{
				const size_t colon = authority.rfind(':');
				if (colon != std::string_view::npos)
				{
					host = std::string(authority.substr(0u, colon));
					port = static_cast<uint16_t>(std::strtoul(std::string(authority.substr(colon + 1u)).c_str(), nullptr, 10));
				}
				else
				{
					host = std::string(authority);
				}
			}

			HMODULE hMod = ::LoadLibraryExA("winhttp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!hMod)
			{
				resp.error = "winhttp unavailable";
				return resp;
			}
			using FnOpen = HINTERNET(WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
			using FnConnect = HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
			using FnOpenReq = HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
			using FnSendReq = BOOL(WINAPI*)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
			using FnRecvResp = BOOL(WINAPI*)(HINTERNET, LPVOID);
			using FnQueryHeaders = BOOL(WINAPI*)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
			using FnQueryAvail = BOOL(WINAPI*)(HINTERNET, LPDWORD);
			using FnReadData = BOOL(WINAPI*)(HINTERNET, LPVOID, DWORD, LPDWORD);
			using FnSetTimeouts = BOOL(WINAPI*)(HINTERNET, int, int, int, int);
			using FnSetOption = BOOL(WINAPI*)(HINTERNET, DWORD, LPVOID, DWORD);
			using FnClose = BOOL(WINAPI*)(HINTERNET);

			auto pOpen = reinterpret_cast<FnOpen>(::GetProcAddress(hMod, "WinHttpOpen"));
			auto pConnect = reinterpret_cast<FnConnect>(::GetProcAddress(hMod, "WinHttpConnect"));
			auto pOpenReq = reinterpret_cast<FnOpenReq>(::GetProcAddress(hMod, "WinHttpOpenRequest"));
			auto pSendReq = reinterpret_cast<FnSendReq>(::GetProcAddress(hMod, "WinHttpSendRequest"));
			auto pRecvResp = reinterpret_cast<FnRecvResp>(::GetProcAddress(hMod, "WinHttpReceiveResponse"));
			auto pQueryHeaders = reinterpret_cast<FnQueryHeaders>(::GetProcAddress(hMod, "WinHttpQueryHeaders"));
			auto pQueryAvail = reinterpret_cast<FnQueryAvail>(::GetProcAddress(hMod, "WinHttpQueryDataAvailable"));
			auto pReadData = reinterpret_cast<FnReadData>(::GetProcAddress(hMod, "WinHttpReadData"));
			auto pSetTimeouts = reinterpret_cast<FnSetTimeouts>(::GetProcAddress(hMod, "WinHttpSetTimeouts"));
			auto pSetOption = reinterpret_cast<FnSetOption>(::GetProcAddress(hMod, "WinHttpSetOption"));
			auto pClose = reinterpret_cast<FnClose>(::GetProcAddress(hMod, "WinHttpCloseHandle"));

			if (!pOpen || !pConnect || !pOpenReq || !pSendReq || !pRecvResp || !pQueryHeaders || !pClose)
			{
				::FreeLibrary(hMod);
				resp.error = "winhttp entrypoints missing";
				return resp;
			}
			auto toWide = [](const std::string& s) {
				std::wstring w;
				w.reserve(s.size());
				for (unsigned char c : s)
					w.push_back(static_cast<wchar_t>(c));
				return w;
			};

			HINTERNET hSession = pOpen(L"4Glory-CemuPoyo/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
				WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
			if (hSession)
			{
				const int tMs = static_cast<int>(std::clamp<uint32_t>(req.timeout_ms, 200u, 15000u));
				if (pSetTimeouts)
					pSetTimeouts(hSession, tMs, tMs, tMs, tMs);
				HINTERNET hConn = pConnect(hSession, toWide(host).c_str(), port, 0);
				if (hConn)
				{
					const DWORD flags = isHttps ? WINHTTP_FLAG_SECURE : 0u;
					HINTERNET hReq = pOpenReq(hConn, L"POST", toWide(path).c_str(), nullptr,
						WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
					if (hReq)
					{
						if (pSetOption)
						{
							DWORD disableRedirects = WINHTTP_DISABLE_REDIRECTS;
							pSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedirects, sizeof(disableRedirects));
						}
						std::wstring hdrs = L"Content-Type: application/json\r\n";
						if (!req.bearer_token.empty())
							hdrs += L"Authorization: Bearer " + toWide(req.bearer_token) + L"\r\n";
						if (pSendReq(hReq, hdrs.c_str(), static_cast<DWORD>(hdrs.size()),
							const_cast<char*>(req.json_body.data()), static_cast<DWORD>(req.json_body.size()),
							static_cast<DWORD>(req.json_body.size()), 0) &&
							pRecvResp(hReq, nullptr))
						{
							DWORD code = 0;
							DWORD sz = sizeof(code);
							if (pQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
								WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX))
							{
								resp.transport_ok = true;
								resp.http_status = static_cast<int>(code);
							}
							if (pQueryAvail && pReadData)
							{
								DWORD avail = 0;
								while (resp.body.size() < 65536u && pQueryAvail(hReq, &avail) && avail > 0)
								{
									const DWORD chunk = std::min<DWORD>(avail, static_cast<DWORD>(65536u - resp.body.size()));
									const size_t oldSz = resp.body.size();
									resp.body.resize(oldSz + chunk);
									DWORD got = 0;
									if (!pReadData(hReq, resp.body.data() + oldSz, chunk, &got) || got == 0)
									{
										resp.body.resize(oldSz);
										break;
									}
									resp.body.resize(oldSz + got);
								}
							}
						}
						pClose(hReq);
					}
					pClose(hConn);
				}
				pClose(hSession);
			}
			::FreeLibrary(hMod);
#else
			resp.error = "async https unsupported on this platform";
#endif
			return resp;
		}

		// ---- Thin Rollback::ITransportAdapter backed by libwiiunet (SM4R relay + crossplay) ----
		class WiiuNetTransportBridge final : public Rollback::ITransportAdapter
		{
		public:
			void SetPendingHandoverAuthMetadata(uint32_t matchId,
			                                    uint32_t relayExpiryS,
			                                    uint64_t connectToken,
			                                    GameplayPortReservation* portReservation) noexcept
			{
				std::lock_guard lk(m_mtx);
				m_pendingAuthMatchId = matchId;
				m_pendingRelayExpiryS = relayExpiryS;
				m_pendingConnectToken = connectToken;
				m_portReservation = portReservation;
			}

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

			bool ConfigureHandover(const smash4_online::MatchHandoverPlan& plan, std::string* errOut)
			{
				std::lock_guard lk(m_mtx);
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
				m_cfg.gcMode = true;
				m_cfg.disconnectTimeoutUs = 15'000'000ull;
				m_cfg.localSessionSeed = plan.session_seed;
				m_cfg.explicitSessionSeed = (plan.session_seed != 0u);
				m_cfg.contentManifestHash = plan.manifest_sha256;
				if (m_pendingAuthMatchId == plan.match_id || m_pendingAuthMatchId == m_cfg.sessionId)
				{
					m_cfg.relayExpiryS = m_pendingRelayExpiryS;
					m_cfg.connectToken = m_pendingConnectToken;
				}
				if (m_portReservation && m_portReservation->Port() != 0u)
					m_cfg.listenPort = m_portReservation->Port();
				m_gcSlotMask = static_cast<uint8_t>((1u << m_cfg.numPlayers) - 1u);
				m_activeSlotMask = m_gcSlotMask;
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
						*errOut = "handover plan has no direct or relay peer endpoint";
					return false;
				}
				m_configured.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force,
					"[ForGlory:Net] Handover configured (matchId={}, slot={}/{}, listenPort={}, directPeers={}, relay={}:{}, expiry={}, seed=0x{:016x}, delay={}f [mode={}, profile={}, fixed={}f, rtt={:.1f}ms, mmDefault={}f])",
					m_cfg.sessionId, m_cfg.localSlot, m_cfg.numPlayers, m_cfg.listenPort,
					m_cfg.peers.size(), m_cfg.relayHost, m_cfg.relayPort, m_cfg.relayExpiryS,
					m_cfg.localSessionSeed, m_cfg.localDelay,
					DelayModeName(m_delayPolicy.mode), AutoDelayProfileName(m_delayPolicy.profile),
					m_delayPolicy.fixedFrames, m_lastMeasuredPeerRttMs, m_lastMmDefaultDelay);
				return true;
			}

			bool ConnectPreMatch(uint64_t timeoutMs)
			{
				Rollback::WiiuNetConfig cfgCopy{};
				{
					std::lock_guard lk(m_mtx);
					if (!m_configured.load(std::memory_order_acquire))
						return false;
					if (m_portReservation)
					{
						const uint16_t releasedPort = m_portReservation->ReleaseForBind();
						if (releasedPort != 0u)
							m_cfg.listenPort = releasedPort;
					}
					cfgCopy = m_cfg;
					cfgCopy.handshakeTimeoutMs = static_cast<uint32_t>(std::clamp<uint64_t>(timeoutMs, 1000u, 30000u));
				}
				std::string err;
				if (!m_adapter.Start(cfgCopy, err))
				{
					cemuLog_log(LogType::Force, "[ForGlory:Net] WiiuNet Start failed: {}", err);
					return false;
				}
				m_savedFrame0 = false;
				m_gcLocalPort = nsyshid::GameCubeAdapterDevice::DetectFirstConnectedPhysicalPort();
				cemuLog_log(LogType::Force, "[ForGlory:Net] WiiuNet pre-match handshake CONNECTED (slot={}, boundPort={}, seed=0x{:016x})",
					cfgCopy.localSlot, m_adapter.BoundPort(), m_adapter.Handshake().negotiated_session_seed);
				return true;
			}

			void DisconnectHandover()
			{
				{
					std::lock_guard lk(m_mtx);
					m_lastMeasuredPeerRttMs = 0.0f;
					m_autoDelayAppliedForMatch = false;
				}
				m_configured.store(false, std::memory_order_release);
				m_savedFrame0 = false;
				m_adapter.Shutdown();
			}

			bool ResetForNextMatch(uint32_t nextMatchIndex, uint64_t nextMatchSeed, bool isSaltyRunback)
			{
				m_savedFrame0 = false;
				{
					std::lock_guard lk(m_mtx);
					const float liveRtt = SampleLivePeerRttMsLocked();
					if (liveRtt > 0.0f && std::isfinite(liveRtt))
						m_lastMeasuredPeerRttMs = liveRtt;
					if (!m_userDelayOverridden)
					{
						m_cfg.localDelay = ComputeEffectiveLocalDelay(
							m_delayPolicy.mode, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
							m_lastMeasuredPeerRttMs, m_lastMmDefaultDelay);
					}
					(void)m_adapter.UpdateLocalDelayBeforeStart(m_cfg.localDelay);
					m_autoDelayAppliedForMatch = (m_lastMeasuredPeerRttMs > 0.0f);
				}
				return m_adapter.ResetForNextMatchPreserveTransport(nextMatchIndex, nextMatchSeed, isSaltyRunback);
			}

			bool SendSetupAction(uint8_t kind, uint8_t targetSlot, std::span<const uint8_t> payload, uint32_t matchIndex)
			{
				return m_adapter.SendGameSetupAction(kind, targetSlot, payload, matchIndex, Rollback::WiiuNetAdapter::NowUs());
			}

			size_t DrainSetupActions(std::vector<smash4_online::ReceivedSetupAction>& out)
			{
				std::vector<Rollback::ReceivedSetupAction> raw;
				const size_t n = m_adapter.DrainReceivedSetupActions(raw);
				for (const auto& a : raw)
				{
					smash4_online::ReceivedSetupAction dst{};
					dst.from_slot = a.fromSlot;
					dst.action_kind = a.actionKind;
					dst.target_slot = a.targetSlot;
					dst.match_index = a.matchIndex;
					dst.payload.assign(a.payload.data(), a.payload.data() + a.payloadLen);
					out.push_back(std::move(dst));
				}
				return n;
			}

			bool GetConfirmedButtons(int32_t frame, std::array<uint16_t, 8>& outButtons) const noexcept
			{
				return m_adapter.GetConfirmedFrameButtons(frame, outButtons);
			}

			bool GetConfirmedFramePads(int32_t frame,
			                           std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers>& outPads,
			                           std::array<uint8_t, wiiunet::kMaxPlayers>& outFlags,
			                           uint32_t& outInputCrc) const noexcept
			{
				return m_adapter.GetConfirmedFramePads(frame, outPads, outFlags, outInputCrc);
			}

			float PeerRttMs() const noexcept
			{
				std::lock_guard lk(m_mtx);
				const float live = SampleLivePeerRttMsLocked();
				if (live > 0.0f)
					return live;
				return m_adapter.IsConnected() ? m_lastMeasuredPeerRttMs : 0.0f;
			}

			uint32_t RecentRollbackDepth() const noexcept
			{
				return static_cast<uint32_t>(m_adapter.SessionStats().max_rollback_depth);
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
				m_stepDebugCount = 0u;
				m_loggedStepFail = false;
				if (m_adapter.IsConnected())
				{
					m_adapter.PreparePreservedTransportForFrame0();
					cemuLog_log(LogType::Force, "[ForGlory:Net] StartSession(preserved=1, slot={}, curFrame={}, confFrame={}, disc={})",
						m_cfg.localSlot, m_adapter.CurrentFrame(), m_adapter.ConfirmedFrame(),
						m_adapter.IsDisconnected() ? 1 : 0);
					return true;
				}
				if (!ConnectPreMatch(timeoutMs))
					return false;
				m_adapter.ArmFrame0ReadyBarrier();
				cemuLog_log(LogType::Force, "[ForGlory:Net] StartSession(preserved=0, slot={})", m_cfg.localSlot);
				return true;
			}

			void StopSession(bool preserveTransport) override
			{
				m_savedFrame0 = false;
				m_stepDebugCount = 0u;
				m_loggedStepFail = false;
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
					    m_delayPolicy.mode == DelayMode::Auto && !Rollback::IsSessionRunning())
					{
						const int nextDelay = ComputeEffectiveLocalDelay(
							DelayMode::Auto, m_delayPolicy.profile, m_delayPolicy.fixedFrames,
							liveRtt, m_lastMmDefaultDelay);
						m_autoDelayAppliedForMatch = true;
						if (nextDelay != m_cfg.localDelay && m_adapter.UpdateLocalDelayBeforeStart(nextDelay))
						{
							m_cfg.localDelay = nextDelay;
							cemuLog_log(LogType::Force,
								"[ForGlory:Net] Auto input delay updated from pre-match peer RTT {:.1f}ms ({}) -> {}f",
								liveRtt, AutoDelayProfileName(m_delayPolicy.profile), nextDelay);
						}
					}
				}
			}

			bool StepSession(
				const Rollback::PadInput& localInput,
				const std::function<void(int32_t frame, uint32_t* checksumOut)>& onSave,
				const std::function<bool(int32_t frame)>& onLoad,
				std::vector<Rollback::GekkoAdvanceOp>& outOps) override
			{
				const uint32_t callIdx = m_stepDebugCount++;
				if (callIdx < 3u)
				{
					cemuLog_log(LogType::Force, "[ForGlory:Net] StepSession#{} enter (slot={}, savedF0={}, curFrame={}, confFrame={}, disc={})",
						callIdx, m_cfg.localSlot, m_savedFrame0 ? 1 : 0,
						m_adapter.CurrentFrame(), m_adapter.ConfirmedFrame(),
						m_adapter.IsDisconnected() ? 1 : 0);
				}
				if (!m_savedFrame0 && onSave)
				{
					m_savedFrame0 = true;
					onSave(0, nullptr);
				}
				outOps.clear();
				m_scratchOps.clear();
				const bool ok = m_adapter.StepSession(localInput, Rollback::WiiuNetAdapter::NowUs(), onLoad, m_scratchOps, true);
				if (callIdx < 3u || callIdx == 50u || (!ok && !m_loggedStepFail))
				{
					if (!ok)
						m_loggedStepFail = true;
					cemuLog_log(LogType::Force, "[ForGlory:Net] StepSession#{} exit (ok={}, ops={}, f0={}, curFrame={}, confFrame={}, disc={}, err='{}')",
						callIdx, ok ? 1 : 0, m_scratchOps.size(),
						m_scratchOps.empty() ? -1 : m_scratchOps[0].frame,
						m_adapter.CurrentFrame(), m_adapter.ConfirmedFrame(),
						m_adapter.IsDisconnected() ? 1 : 0, m_adapter.LastError());
				}
				if (!ok)
					return false;
				outOps.reserve(m_scratchOps.size());
				for (const auto& wop : m_scratchOps)
				{
					Rollback::GekkoAdvanceOp op{};
					op.frame = wop.frame;
					op.rollingBack = wop.rollingBack;
					op.saveAfter = wop.saveAfter;
					op.saveFrame = wop.saveFrame;
					op.checksumOut = nullptr;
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
				// In CrossplayV2 gameplay-only mode, compare canonical gameplay digest rather than whole-RAM XOR
				// so non-gameplay Cemu menu/heap differences before BattleScene::OnSimStart never trigger false desyncs.
				const uint64_t effectiveHash =
					(m_cfg.mode == Rollback::WiiuNetWireMode::Smash4CrossplayHpad)
						? static_cast<uint64_t>(gameplayCrc)
						: ramHash;
				m_adapter.SubmitFrameChecksum(frame, effectiveHash, gameplayCrc, Rollback::WiiuNetAdapter::NowUs());
			}

			Rollback::NetHudMetrics BuildNetHudMetrics() const override
			{
				Rollback::NetHudMetrics m{};
				const auto st = m_adapter.AdapterStats();
				m.connected = m_adapter.IsConnected();
				m.peerDisconnected = m_adapter.IsDisconnected();
				m.localSlot = m_cfg.localSlot;
				m.remoteName = m_remoteName;
				m.remoteCode = m_remoteCode;
				m.avgPingMs = static_cast<int>(std::lround(PeerRttMs()));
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
			uint8_t m_activeSlotMask = 0x03u;
			uint8_t m_gcSlotMask = 0x03u;
			uint32_t m_gcLocalPort = 0u;
			std::string m_remoteName;
			std::string m_remoteCode;
			uint32_t m_pendingAuthMatchId = 0u;
			uint32_t m_pendingRelayExpiryS = 0u;
			uint64_t m_pendingConnectToken = 0u;
			GameplayPortReservation* m_portReservation = nullptr;
			bool m_savedFrame0 = false;
			uint32_t m_stepDebugCount = 0u;
			bool m_loggedStepFail = false;
		};

		// Shared guest hook glue state between CemuPoyoSmash4Host trampoline and ForGloryOnlinePluginImpl.
		struct GuestTransitionGlue
		{
			std::atomic<bool> bootToOnlinePending{ false };
			std::atomic<bool> bootToOnlineWantWifiView{ false };
			std::atomic<bool> onlineIntentActive{ false };
			std::atomic<bool> inRoomCssMode{ false };
			std::atomic<bool> pendingMenuViewExit{ false };
			std::atomic<bool> pendingMenuSeqToCss{ false };
			MenuCssTransitionGuard transitionGuard;
			std::atomic<bool> returnToWifiOnNextMenuOpen{ false };
			std::atomic<bool> pendingBaseCapture{ false };
			std::atomic<bool> cssLayoutBuilt{ false };
			std::atomic<uint64_t> cssEnteredBootFrame{ 0u };
			std::atomic<bool> pendingForceLaunchGuest{ false };
			std::atomic<bool> awaitingEnterState3{ false };
			std::atomic<bool> waitingPostLoadUnpaused{ false };
			std::atomic<uint32_t> unpausedTickCount{ 0u };
			std::atomic<bool> startQueueRequested{ false };
			std::atomic<bool> startDirectConnectRequested{ false };
			std::atomic<bool> hasDirectTargetCode{ false };
			std::atomic<bool> openDirectModalRequested{ false };
			std::atomic<bool> openRoomModalRequested{ false };
			std::atomic<bool> closeOverlayModalsRequested{ false };
			std::atomic<uint8_t> requestedQueueMode{ static_cast<uint8_t>(smash4_online::MatchQueueMode::kForGlory1v1) };
			std::atomic<uint8_t> livePickedFighterId{ 0xFFu };
			std::atomic<uint8_t> livePickedCostumeId{ 0u };
			std::atomic<bool> livePickDirty{ false };
			std::atomic<uint32_t> activeCssThis{ 0u };
			std::atomic<uint32_t> seqSceneThis{ 0u };
			std::atomic<uint32_t> sceneMgrThis{ 0u };
			std::atomic<uint32_t> cssLumenScratchBase{ 0u };
			std::atomic<uint32_t> cssUpdateFrame{ 0u };
			std::atomic<uint32_t> panelLumenDoc{ 0u };
			std::array<std::atomic<uint32_t>, 4> panelNametagObj{};
			bool hasSceneReqSetName = false;
			bool hasPopScene = false;
			bool hasStateMachineRequestState = false;
			bool hasMenuViewSetActive = false;
			bool hasMenuChangeView = false;
			bool hasMenuLayoutGetSelectedSlot = false;
			bool hasLumenSetTextUtf16 = false;
			bool hasLumenSetTextUtf16BySlot = false;
			bool hasLumenMcSetVisible = false;
			std::mutex cssTextMtx;
			std::string lastPushedSlot2Name;
			std::string lastPushedSlot2Status;
			std::array<std::string, 4> lastPushedRoomNames{};
			smash4_online::OnlineSession* session = nullptr;

			void ResetCssPanelState() noexcept
			{
				cssUpdateFrame.store(0u, std::memory_order_release);
				panelLumenDoc.store(0u, std::memory_order_release);
				for (auto& obj : panelNametagObj)
					obj.store(0u, std::memory_order_release);
			}

			void Reset() noexcept
			{
				bootToOnlinePending.store(false, std::memory_order_release);
				bootToOnlineWantWifiView.store(false, std::memory_order_release);
				onlineIntentActive.store(false, std::memory_order_release);
				inRoomCssMode.store(false, std::memory_order_release);
				pendingMenuViewExit.store(false, std::memory_order_release);
				pendingMenuSeqToCss.store(false, std::memory_order_release);
				transitionGuard.Reset();
				returnToWifiOnNextMenuOpen.store(false, std::memory_order_release);
				pendingBaseCapture.store(false, std::memory_order_release);
				cssLayoutBuilt.store(false, std::memory_order_release);
				cssEnteredBootFrame.store(0u, std::memory_order_release);
				pendingForceLaunchGuest.store(false, std::memory_order_release);
				awaitingEnterState3.store(false, std::memory_order_release);
				waitingPostLoadUnpaused.store(false, std::memory_order_release);
				unpausedTickCount.store(0u, std::memory_order_release);
				startQueueRequested.store(false, std::memory_order_release);
				startDirectConnectRequested.store(false, std::memory_order_release);
				hasDirectTargetCode.store(false, std::memory_order_release);
				openDirectModalRequested.store(false, std::memory_order_release);
				openRoomModalRequested.store(false, std::memory_order_release);
				closeOverlayModalsRequested.store(false, std::memory_order_release);
				requestedQueueMode.store(static_cast<uint8_t>(smash4_online::MatchQueueMode::kForGlory1v1), std::memory_order_release);
				livePickedFighterId.store(0xFFu, std::memory_order_release);
				livePickedCostumeId.store(0u, std::memory_order_release);
				livePickDirty.store(false, std::memory_order_release);
				activeCssThis.store(0u, std::memory_order_release);
				seqSceneThis.store(0u, std::memory_order_release);
				sceneMgrThis.store(0u, std::memory_order_release);
				cssLumenScratchBase.store(0u, std::memory_order_release);
				ResetCssPanelState();
				hasSceneReqSetName = false;
				hasPopScene = false;
				hasStateMachineRequestState = false;
				hasMenuViewSetActive = false;
				hasMenuChangeView = false;
				hasMenuLayoutGetSelectedSlot = false;
				hasLumenSetTextUtf16 = false;
				hasLumenSetTextUtf16BySlot = false;
				hasLumenMcSetVisible = false;
				std::lock_guard lk(cssTextMtx);
				lastPushedSlot2Name.clear();
				lastPushedSlot2Status.clear();
				lastPushedRoomNames.fill({});
			}
		};

		// ---- CemuPoyoSmash4Host : smash4_online::ISmash4Host ----
		class CemuPoyoSmash4Host final
			: public smash4_online::ISmash4Host
			, public smash4_online::IGuestMemHost
			, public smash4_online::IHookHost
			, public smash4_online::IVfsHost
			, public smash4_online::IOverlayHost
			, public smash4_online::INetHost
			, public smash4_online::IRollbackHost
		{
		public:
			CemuPoyoSmash4Host(WiiuNetTransportBridge& transport, GuestTransitionGlue& glue)
				: m_transport(transport)
				, m_glue(glue)
				, m_manifestSha256(smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256)
			{
				const char* hex = LookupEnv4Glory("MANIFEST_SHA256");
				if (!hex || !hex[0])
					hex = LookupEnv4Glory("MANIFEST");
				if (hex && hex[0])
					ParseHexSha256(hex, m_manifestSha256);
				m_nonVanillaMod = smash4_online::derive_non_vanilla_mod_active(m_manifestSha256);
			}

			// ---- ISmash4Host ----
			smash4_online::EngineKind engine_kind() const noexcept override { return smash4_online::EngineKind::kCemuPoyo; }
			const char* engine_name() const noexcept override { return "cemu-poyo"; }
			smash4_online::IGuestMemHost& mem() noexcept override { return *this; }
			smash4_online::IHookHost& hooks() noexcept override { return *this; }
			smash4_online::IVfsHost& vfs() noexcept override { return *this; }
			smash4_online::IOverlayHost& overlay() noexcept override { return *this; }
			smash4_online::INetHost& net() noexcept override { return *this; }
			smash4_online::IRollbackHost& rollback() noexcept override { return *this; }
			const char* get_env_4glory(const char* suffix) const noexcept override { return LookupEnv4Glory(suffix); }
			void log(smash4_online::LogLevel /*level*/, std::string_view tag, std::string_view msg) const noexcept override
			{
				cemuLog_log(LogType::Force, "[4Glory:{}] {}", tag, msg);
			}

			// ---- IGuestMemHost ----
			uint8_t* raw_base() noexcept override { return memory_base; }
			bool is_accessible(uint32_t va, size_t size) const noexcept override
			{
				if (va == 0u || size == 0u || size > 0x10000000u)
					return false;
				return memory_isAddressRangeAccessible(va, static_cast<uint32_t>(size));
			}
			bool read_bytes(uint32_t va, void* dst, size_t size) const noexcept override
			{
				if (!dst || !is_accessible(va, size))
					return false;
				std::memcpy(dst, memory_getPointerFromVirtualOffset(va), size);
				return true;
			}
			bool write_bytes(uint32_t va, const void* src, size_t size) noexcept override
			{
				if (!src || !is_accessible(va, size))
					return false;
				uint8_t* ptr = memory_getPointerFromVirtualOffset(va);
				Rollback::EnsureWritable(ptr, size);
				std::memcpy(ptr, src, size);
				return true;
			}
			void mark_dirty(uint32_t va, size_t size) noexcept override
			{
				if (m_scratchArena.Contains(va, size))
					return;
				const uint32_t cssBase = m_glue.cssLumenScratchBase.load(std::memory_order_acquire);
				if (cssBase != 0u && va >= cssBase &&
				    (static_cast<uint64_t>(va) + static_cast<uint64_t>(size)) <=
				        (static_cast<uint64_t>(cssBase) + static_cast<uint64_t>(kCssLumenScratchTotalBytes)))
				{
					return;
				}
				if (is_accessible(va, size))
					Rollback::EnsureWritable(memory_getPointerFromVirtualOffset(va), size);
			}
			uint32_t alloc_scratch(uint32_t size, uint32_t align) noexcept override
			{
				const uint32_t aligned = m_scratchArena.Alloc(size, align);
				if (aligned == 0u)
					return 0u;
				if (!memory_isAddressRangeAccessible(aligned, size))
					return 0u;
				uint8_t* ptr = memory_getPointerFromVirtualOffset(aligned);
				Rollback::EnsureWritable(ptr, size);
				std::memset(ptr, 0, size);
				return aligned;
			}
			bool allocate_code_cave_pools() noexcept
			{
				release_code_cave_pools();

				MEMPTR<void> hostPool = RPLLoader_AllocateCodeCaveMem(256u, kGuestScratchPoolSizeBytes);
				const uint32_t hostBase = hostPool.GetMPTR();
				if (hostBase == 0u || !memory_isAddressRangeAccessible(hostBase, kGuestScratchPoolSizeBytes))
				{
					if (hostBase != 0u)
						RPLLoader_ReleaseCodeCaveMem(hostPool);
					cemuLog_log(LogType::Force, "[ForGlory] Failed to allocate {} KiB host scratch pool via RPLLoader_AllocateCodeCaveMem",
						kGuestScratchPoolSizeBytes / 1024u);
					return false;
				}

				MEMPTR<void> cssPool = RPLLoader_AllocateCodeCaveMem(256u, kCssLumenScratchTotalBytes);
				const uint32_t cssBase = cssPool.GetMPTR();
				if (cssBase == 0u || !memory_isAddressRangeAccessible(cssBase, kCssLumenScratchTotalBytes))
				{
					if (cssBase != 0u)
						RPLLoader_ReleaseCodeCaveMem(cssPool);
					RPLLoader_ReleaseCodeCaveMem(hostPool);
					cemuLog_log(LogType::Force, "[ForGlory] Failed to allocate {} KiB CSS Lumen scratch pool via RPLLoader_AllocateCodeCaveMem",
						kCssLumenScratchTotalBytes / 1024u);
					return false;
				}

				uint8_t* hostPtr = memory_getPointerFromVirtualOffset(hostBase);
				Rollback::EnsureWritable(hostPtr, kGuestScratchPoolSizeBytes);
				std::memset(hostPtr, 0, kGuestScratchPoolSizeBytes);

				uint8_t* cssPtr = memory_getPointerFromVirtualOffset(cssBase);
				Rollback::EnsureWritable(cssPtr, kCssLumenScratchTotalBytes);
				std::memset(cssPtr, 0, kCssLumenScratchTotalBytes);

				m_hostPoolMptr = hostBase;
				m_cssLumenPoolMptr = cssBase;
				m_scratchArena.ConfigureRange(hostBase, kGuestScratchPoolSizeBytes);
				m_glue.cssLumenScratchBase.store(cssBase, std::memory_order_release);

				cemuLog_log(LogType::Force,
					"[ForGlory] Allocated dynamic code-cave scratch pools: host=[0x{:08x}, 0x{:08x}) ({} KiB), cssLumen=[0x{:08x}, 0x{:08x}) ({} KiB)",
					hostBase, hostBase + kGuestScratchPoolSizeBytes, kGuestScratchPoolSizeBytes / 1024u,
					cssBase, cssBase + kCssLumenScratchTotalBytes, kCssLumenScratchTotalBytes / 1024u);
				return true;
			}
			void release_code_cave_pools() noexcept
			{
				m_scratchArena.ClearRange();
				m_glue.cssLumenScratchBase.store(0u, std::memory_order_release);
				if (m_cssLumenPoolMptr != 0u)
				{
					RPLLoader_ReleaseCodeCaveMem(MEMPTR<void>{ m_cssLumenPoolMptr });
					m_cssLumenPoolMptr = 0u;
				}
				if (m_hostPoolMptr != 0u)
				{
					RPLLoader_ReleaseCodeCaveMem(MEMPTR<void>{ m_hostPoolMptr });
					m_hostPoolMptr = 0u;
				}
			}
			void reset_scratch() noexcept
			{
				m_scratchArena.ResetCursor();
			}

			// ---- IHookHost ----
			bool verify_sig4(uint32_t va, const std::array<uint32_t, 4>& expected_be) const noexcept override
			{
				return PoyoBridge::VerifyGuestSig4(va, expected_be);
			}
			uint64_t title_id() const noexcept override { return CafeSystem::GetForegroundTitleId(); }
			uint32_t rpx_hash() const noexcept override { return CafeSystem::GetRPXHashUpdated(); }
			uint32_t module_crc32() const noexcept override { return smash4_online::kSmash4UsaV304ModuleCrc; }
			bool requires_guest_nex_bypass() const noexcept override { return true; }

			bool register_hook(uint32_t va, smash4_online::GuestHookFn fn, void* user, uint32_t flags) noexcept override
			{
				if (va == 0u || fn == nullptr)
					return false;
				if ((flags & smash4_online::kHookFlagLeaf) != 0u &&
				    (flags & (smash4_online::kHookFlagCallsGuest | smash4_online::kHookFlagAroundOriginal)) != 0u)
					return false;
				bool isLeaf = ((flags & smash4_online::kHookFlagLeaf) != 0u);
				// SceneManager::replaceScene and App::MainLoopSeam may invoke PoyoBridge::CallGuest().
				if (va == smash4_online::v304_hooks::kVaSceneManagerReplaceScene ||
				    va == smash4_online::v304_hooks::kVaMainLoopSeam)
					isLeaf = false;
				std::lock_guard lk(m_hookMtx);
				HookEntry* target = nullptr;
				for (auto& e : m_hookTable)
				{
					if (e.va == va)
					{
						target = &e;
						break;
					}
					if (e.va == 0u && target == nullptr)
						target = &e;
				}
				if (!target)
					return false;
				target->va = va;
				target->fn = fn;
				target->user = user;
				target->glue = &m_glue;
				return PoyoBridge::RegisterGuestHook(va, &HookTrampoline, target, isLeaf);
			}

			void unregister_hook(uint32_t va) noexcept override
			{
				if (va == 0u)
					return;
				PoyoBridge::UnregisterGuestHook(va);
				std::lock_guard lk(m_hookMtx);
				for (auto& e : m_hookTable)
				{
					if (e.va == va)
					{
						e = HookEntry{};
						break;
					}
				}
			}

			smash4_online::GuestCallResult call_guest(smash4_online::GuestCallContext& ctx,
			                                          uint32_t target_pc,
			                                          const smash4_online::GuestCallArgs& args) noexcept override
			{
				smash4_online::GuestCallResult out{};
				if (!ctx.opaque_engine || target_pc == 0u)
					return out;
				// Never exit MenuButtonSequenceScene with retail code 0x03 (Special Smash announcer!).
				// Route cleanly through MenuButtonSequenceScene's native exit state -> mode=35 + GlobalModeId=0x01.
				if (target_pc == smash4_online::plugins::online_menu_v304::kVaMenuExitWithResult &&
				    args.gpr_count >= 2u &&
				    args.gpr[1] == smash4_online::plugins::online_menu_v304::kExitReturnCodeMeleeLocal)
				{
					if (m_glue.transitionGuard.TryBeginFromButtonDecide())
					{
						WriteGuestBE32(smash4_online::guest_layout::kAddrAppState + smash4_online::guest_layout::kAppGlobalModeIdOff, 0x01u);
						m_glue.onlineIntentActive.store(true, std::memory_order_release);
						cemuLog_log(LogType::Force, "[ForGlory] Redirected MenuExit(0x03) -> native Regular Smash CSS handoff (mode=35, GlobalModeId=0x01)");
					}
					return out;
				}
				auto& poyoCtx = *static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine);
				const auto r = PoyoBridge::CallGuestFull(poyoCtx, target_pc,
					args.gpr.data(), args.gpr_count, args.fpr.data(), args.fpr_count);
				out.r3 = r.r3;
				out.r4 = r.r4;
				out.f1 = r.f1;
				return out;
			}

			void call_original(smash4_online::GuestCallContext& ctx) noexcept override
			{
				if (!ctx.opaque_engine)
					return;
				auto& poyoCtx = *static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine);
				poyoCtx.gpr = ctx.gpr;
				poyoCtx.lr = ctx.lr;
				poyoCtx.pc = ctx.pc;
				PoyoBridge::CallOriginal(poyoCtx);
				ctx.gpr = poyoCtx.gpr;
				ctx.lr = poyoCtx.lr;
				ctx.pc = poyoCtx.pc;
			}

			// ---- IVfsHost ----
			bool read_whole(std::string_view vfs_path, std::vector<uint8_t>& out, size_t max_bytes) const override
			{
				out.clear();
				const std::string p(vfs_path);
				sint32 status = FSC_STATUS_UNDEFINED;
				FSCVirtualFile* f = fsc_open(p.c_str(), FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION, &status);
				if (!f || status != FSC_STATUS_OK)
				{
					if (f) fsc_close(f);
					return false;
				}
				const uint32_t fsz = fsc_getFileSize(f);
				if (fsz == 0u || static_cast<size_t>(fsz) > max_bytes)
				{
					fsc_close(f);
					return false;
				}
				out.resize(fsz);
				const uint32_t got = fsc_readFile(f, out.data(), fsz);
				fsc_close(f);
				if (got < fsz)
				{
					out.clear();
					return false;
				}
				return true;
			}

			bool read_slice(std::string_view vfs_path, uint64_t offset, uint32_t size, std::vector<uint8_t>& out) const override
			{
				out.clear();
				if (size == 0u || size > (16u << 20))
					return false;
				const std::string p(vfs_path);
				sint32 status = FSC_STATUS_UNDEFINED;
				FSCVirtualFile* f = fsc_open(p.c_str(), FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION, &status);
				if (!f || status != FSC_STATUS_OK)
				{
					if (f) fsc_close(f);
					return false;
				}
				f->fscSetSeek(offset);
				out.assign(size, 0u);
				const uint32_t got = fsc_readFile(f, out.data(), size);
				fsc_close(f);
				if (got < size)
				{
					out.clear();
					return false;
				}
				return true;
			}

			bool detile_gx2_surface(const smash4_online::Gx2DetileParams& params,
			                        const uint8_t* tiled_data, size_t tiled_bytes,
			                        uint8_t* out_linear, size_t out_linear_bytes) const noexcept override
			{
				if (!tiled_data || !out_linear || params.width_elems == 0u || params.height_elems == 0u || params.bpp == 0u || (params.bpp & 7u) != 0u)
					return false;
				const auto hwTileMode = static_cast<Latte::E_HWTILEMODE>(params.tile_mode);
				if (!LatteAddrLib::IsValidHWTileMode(hwTileMode))
					return false;
				const size_t elemBytes = params.bpp / 8u;
				const size_t neededOut = static_cast<size_t>(params.width_elems) * static_cast<size_t>(params.height_elems) * elemBytes;
				if (out_linear_bytes < neededOut || tiled_bytes < neededOut)
					return false;
				const uint32_t effPitch = std::max(params.pitch_elems, params.width_elems);
				const uint32_t effHeight = std::max(params.aligned_height_elems, params.height_elems);
				const uint32_t pipeSwizzle = (params.swizzle >> 8) & 1u;
				const uint32_t bankSwizzle = (params.swizzle >> 9) & 3u;

				if (hwTileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 ||
				    hwTileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THICK)
				{
					for (uint32_t y = 0u; y < params.height_elems; ++y)
					{
						for (uint32_t x = 0u; x < params.width_elems; ++x)
						{
							const uint32_t srcOff = LatteAddrLib::ComputeSurfaceAddrFromCoordMicroTiled(
								x, y, 0u, params.bpp, effPitch, effHeight, hwTileMode, false);
							const size_t dstOff = (static_cast<size_t>(y) * params.width_elems + x) * elemBytes;
							if (static_cast<size_t>(srcOff) + elemBytes <= tiled_bytes)
								std::memcpy(out_linear + dstOff, tiled_data + srcOff, elemBytes);
						}
					}
					return true;
				}

				LatteAddrLib::CachedSurfaceAddrInfo info{};
				LatteAddrLib::SetupCachedSurfaceAddrInfo(
					&info, 0u, 0u, params.bpp, effPitch, effHeight, 1u, 1u, hwTileMode, 0, pipeSwizzle, bankSwizzle);
				for (uint32_t y = 0u; y < params.height_elems; ++y)
				{
					for (uint32_t x = 0u; x < params.width_elems; ++x)
					{
						const uint32_t srcOff = LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached(x, y, &info);
						const size_t dstOff = (static_cast<size_t>(y) * params.width_elems + x) * elemBytes;
						if (static_cast<size_t>(srcOff) + elemBytes <= tiled_bytes)
							std::memcpy(out_linear + dstOff, tiled_data + srcOff, elemBytes);
					}
				}
				return true;
			}

			std::filesystem::path online_dir() const override
			{
				if (const char* envDir = LookupEnv4Glory("ONLINE_DIR"))
					return std::filesystem::path(envDir);
				if (const auto cliDir = LaunchSettings::GetBrawlOnlineDir(); cliDir.has_value())
					return *cliDir;
				return ActiveSettings::GetUserDataPath("4glory/online");
			}
			std::filesystem::path replay_dir() const override
			{
				if (const char* envDir = LookupEnv4Glory("REPLAY_DIR"))
					return std::filesystem::path(envDir);
				return online_dir() / "replays";
			}
			std::filesystem::path font_assets_dir() const override
			{
				return ActiveSettings::GetUserDataPath("4glory/fonts");
			}

			// ---- IOverlayHost ----
			smash4_online::OverlayTextureId create_rgba_texture(uint32_t width, uint32_t height,
			                                                    const uint8_t* straight_rgba8) override
			{
				if (!g_renderer || !straight_rgba8 || width == 0u || height == 0u)
					return nullptr;
				const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
				std::vector<uint8> rgba(straight_rgba8, straight_rgba8 + bytes);
				return reinterpret_cast<smash4_online::OverlayTextureId>(
					g_renderer->GenerateTextureRGBA(rgba, Vector2i{ static_cast<int>(width), static_cast<int>(height) }));
			}

			void destroy_texture(smash4_online::OverlayTextureId tex) override
			{
				if (!tex || !g_renderer)
					return;
				g_renderer->DeleteTexture(reinterpret_cast<ImTextureID>(tex));
			}

			// ---- INetHost ----
			uint64_t monotonic_now_ms() const noexcept override
			{
				using namespace std::chrono;
				return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
			}
			std::array<uint8_t, 32> active_manifest_sha256() const noexcept override { return m_manifestSha256; }
			bool is_non_vanilla_mod_active() const noexcept override { return m_nonVanillaMod; }

			bool configure_handover(const smash4_online::MatchHandoverPlan& plan, std::string* err_out) override
			{
				return m_transport.ConfigureHandover(plan, err_out);
			}
			bool connect_handover_pre_match(uint64_t timeout_ms) override { return m_transport.ConnectPreMatch(timeout_ms); }
			void disconnect_handover() override { m_transport.DisconnectHandover(); }
			bool has_active_handover() const noexcept override { return m_transport.IsConfigured(); }
			bool is_transport_connected() const noexcept override { return m_transport.IsConnected(); }
			bool is_peer_disconnected() const noexcept override { return m_transport.HasPeerDisconnected(); }
			void poll_transport_only() override { m_transport.PollNetwork(); }

			bool send_setup_action(uint8_t action_kind, uint8_t target_slot,
			                       std::span<const uint8_t> payload, uint32_t match_index) override
			{
				return m_transport.SendSetupAction(action_kind, target_slot, payload, match_index);
			}
			size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>& out) override
			{
				return m_transport.DrainSetupActions(out);
			}

			void post_json_https_async(smash4_online::HttpPostRequest req,
			                           std::function<void(smash4_online::HttpPostResponse)> on_done) override
			{
				std::thread([r = std::move(req), cb = std::move(on_done)]() {
					const auto resp = ExecuteHttpsPostBlocking(r);
					if (cb)
						cb(resp);
				}).detach();
			}

			// ---- IRollbackHost ----
			bool capture_base_snapshot(int32_t core_index) override { return Rollback::CaptureBaseSnapshot(core_index); }
			bool has_base_snapshot() const noexcept override { return Rollback::HasBaseSnapshot(); }
			void clear_base_snapshot() override { Rollback::ClearBaseSnapshot(); }
			bool restore_base_snapshot(int32_t& core_index) override { return Rollback::RestoreBaseSnapshot(core_index); }

			bool engage_match_rollback(int32_t core_index, const smash4_online::RollbackMatchConfig& cfg) override
			{
				return Rollback::EngageGameplayMatchRollback(core_index, cfg.start_net_session);
			}
			void disengage_match_rollback(bool preserve_transport, bool /*is_salty_runback*/) override
			{
				Rollback::DisengageGameplayMatchRollback(preserve_transport);
			}
			bool reset_for_next_match_in_set(uint32_t next_match_index, uint64_t next_match_seed, bool is_salty_runback) override
			{
				return m_transport.ResetForNextMatch(next_match_index, next_match_seed, is_salty_runback);
			}

			bool is_rollback_active() const noexcept override { return Rollback::IsSessionRunning(); }
			bool is_resimulating() const noexcept override { return Rollback::IsResimulating(); }
			int32_t current_sim_frame() const noexcept override { return static_cast<int32_t>(Rollback::GetSimFrame()); }
			int32_t confirmed_sim_frame() const noexcept override { return Rollback::GetConfirmedNetFrame(); }
			uint64_t boot_swap_count() const noexcept override { return Rollback::GetBootSwapCount(); }
			float peer_rtt_ms() const noexcept override { return m_transport.PeerRttMs(); }
			uint32_t recent_rollback_depth() const noexcept override { return m_transport.RecentRollbackDepth(); }
			int effective_input_delay() const noexcept override { return m_transport.InputDelay(); }
			void set_user_input_delay(int delay_frames) noexcept override
			{
				const int clamped = std::clamp(delay_frames, kMinInputDelayFrames, kMaxInputDelayFrames);
				m_transport.SetInputDelay(clamped);
				Rollback::SetUserInputDelay(clamped);
			}

			bool get_confirmed_buttons(int32_t frame, std::array<uint16_t, 8>& out_buttons) const noexcept override
			{
				return m_transport.GetConfirmedButtons(frame, out_buttons);
			}
			void record_confirmed_digest(int32_t /*frame*/, uint64_t /*timebase*/,
			                             const wiiunet::smash4::CrossplayDigestV2& /*digest*/) noexcept override {}

			void rebase_deterministic_timebase(uint64_t /*canonical_ticks*/) noexcept override
			{
				// Do NOT overwrite Cemu's monotonic boot g_virtualCycles with calendar epoch ticks
				// (which would jump OSAlarm / DEC / VSync timers forward by ~26 years and stall GX2WaitForVsync).
				// Deterministic calendar OSGetTime is supplied separately via OnlinePlugin::GetDeterministicCalendarTicks().
			}
			void set_online_start_strip(bool strip) noexcept override
			{
				m_stripOnlineStart.store(strip, std::memory_order_release);
			}
			bool strip_online_start() const noexcept { return m_stripOnlineStart.load(std::memory_order_acquire); }

			uint16_t poll_local_hpad_buttons() const noexcept override
			{
				GameCube::PadStatus pad{};
				const uint32_t port = active_local_gc_port();
				if (nsyshid::GameCubeAdapterDevice::SampleLocalHostPad(port, pad, true) && pad.IsConnected())
				{
					const uint16_t gcBtns = static_cast<uint16_t>(pad.buttons & GameCube::BTN_MASK);
					if (gcBtns != 0u)
						return gcBtns;
				}
				if (const auto c = InputManager::instance().get_vpad_controller(0))
				{
					VPADStatus_t st{};
					BtnRepeat dummy{};
					c->VPADRead(st, dummy);
					const uint32_t v = static_cast<uint32_t>(st.hold);
					uint16_t h = 0u;
					if (v & 0x8000u) h |= wiiunet::smash4::kBtnA;
					if (v & 0x4000u) h |= wiiunet::smash4::kBtnB;
					if (v & 0x2000u) h |= wiiunet::smash4::kBtnX;
					if (v & 0x1000u) h |= wiiunet::smash4::kBtnY;
					if (v & 0x0800u) h |= wiiunet::smash4::kBtnLeft;
					if (v & 0x0400u) h |= wiiunet::smash4::kBtnRight;
					if (v & 0x0200u) h |= wiiunet::smash4::kBtnUp;
					if (v & 0x0100u) h |= wiiunet::smash4::kBtnDown;
					if (v & 0x0008u) h |= wiiunet::smash4::kBtnStart;
					if (v & 0x00C0u) h |= wiiunet::smash4::kBtnZ;
					if (v & 0x0010u) h |= wiiunet::smash4::kBtnR;
					if (v & 0x0020u) h |= wiiunet::smash4::kBtnL;
					if (h != 0u)
						return h;
				}
				if (const auto w = InputManager::instance().get_wpad_controller(0))
				{
					KPADStatus_t ks{};
					BtnRepeat dummy{};
					w->KPADRead(ks, dummy);
					uint32_t pro = 0u;
					if (ks.devType == kWAPDevClassic || ks.devType == kWAPDevMPLSClassic)
						pro = static_cast<uint32_t>(ks.ex_status.cl.hold);
					else if (ks.devType == kWAPDevURCC)
						pro = static_cast<uint32_t>(ks.ex_status.uc.hold);
					uint16_t h = 0u;
					if (pro & 0x0010u) h |= wiiunet::smash4::kBtnA;
					if (pro & 0x0040u) h |= wiiunet::smash4::kBtnB;
					if (pro & 0x0008u) h |= wiiunet::smash4::kBtnX;
					if (pro & 0x0020u) h |= wiiunet::smash4::kBtnY;
					if (pro & 0x0002u) h |= wiiunet::smash4::kBtnLeft;
					if (pro & 0x8000u) h |= wiiunet::smash4::kBtnRight;
					if (pro & 0x0001u) h |= wiiunet::smash4::kBtnUp;
					if (pro & 0x4000u) h |= wiiunet::smash4::kBtnDown;
					if (pro & 0x0400u) h |= wiiunet::smash4::kBtnStart;
					if (pro & 0x0084u) h |= wiiunet::smash4::kBtnZ; // Pro ZR (0x0004) | ZL (0x0080)
					if (pro & 0x0200u) h |= wiiunet::smash4::kBtnR;
					if (pro & 0x2000u) h |= wiiunet::smash4::kBtnL;
					return h;
				}
				return 0u;
			}
			void set_popup_input_drain_active(bool draining) noexcept override
			{
				m_popupDraining.store(draining, std::memory_order_release);
			}
			smash4_online::LocalPadSource active_local_pad_source() const noexcept override
			{
				return nsyshid::GameCubeAdapterDevice::IsEmulationEnabled()
					? smash4_online::LocalPadSource::kGameCube
					: smash4_online::LocalPadSource::kVpad;
			}
			uint32_t active_local_gc_port() const noexcept override
			{
				return std::clamp<uint32_t>(nsyshid::GameCubeAdapterDevice::DetectFirstConnectedPhysicalPort(), 0u, 3u);
			}

		private:
			struct HookEntry
			{
				uint32_t va = 0u;
				smash4_online::GuestHookFn fn = nullptr;
				void* user = nullptr;
				GuestTransitionGlue* glue = nullptr;
			};

			static double ReadFprPs0Bridge(const smash4_online::GuestCallContext& ctx, uint32_t reg) noexcept
			{
				if (!ctx.opaque_engine)
					return 0.0;
				return PoyoBridge::ReadGuestFprPs0(*static_cast<const PoyoBridge::GuestHookContext*>(ctx.opaque_engine), reg);
			}

			static void WriteFprPs0Bridge(smash4_online::GuestCallContext& ctx, uint32_t reg, double val) noexcept
			{
				if (!ctx.opaque_engine)
					return;
				PoyoBridge::WriteGuestFprPs0(*static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine), reg, val);
			}

			static uint32_t WriteCssLumenScratchUtf16Be(const GuestTransitionGlue* glue, uint32_t slotIdx, std::string_view utf8) noexcept
			{
				if (!glue || slotIdx >= kCssLumenScratchSlotCount)
					return 0u;
				const uint32_t scratchBase = glue->cssLumenScratchBase.load(std::memory_order_acquire);
				if (scratchBase < MEMORY_CODECAVEAREA_ADDR)
					return 0u;
				const uint32_t dstVa = scratchBase + slotIdx * kCssLumenScratchSlotBytes;
				if (!memory_isAddressRangeAccessible(dstVa, kCssLumenScratchSlotBytes))
					return 0u;
				uint8_t* dst = memory_getPointerFromVirtualOffset(dstVa);
				Rollback::EnsureWritable(dst, kCssLumenScratchSlotBytes);
				const size_t maxChars = (kCssLumenScratchSlotBytes / 2u) - 1u;
				size_t outIdx = 0u;
				for (size_t i = 0u; i < utf8.size() && outIdx < maxChars; ++i)
				{
					const unsigned char ch = static_cast<unsigned char>(utf8[i]);
					const uint16_t cp = (ch >= 0x20u && ch < 0x7Fu) ? static_cast<uint16_t>(ch) : static_cast<uint16_t>(' ');
					dst[outIdx * 2u] = static_cast<uint8_t>((cp >> 8) & 0xFFu);
					dst[outIdx * 2u + 1u] = static_cast<uint8_t>(cp & 0xFFu);
					++outIdx;
				}
				dst[outIdx * 2u] = 0u;
				dst[outIdx * 2u + 1u] = 0u;
				return dstVa;
			}

			static void WriteOnlineCssGuestRulesAndSlots(bool inRoom, smash4_online::OnlineSession* session) noexcept
			{
				// Enable solo START -> READY TO FIGHT! on both 1v1 and Room CSS (LocalCssBlock + 0x6BC = 0x1048C488).
				WriteGuestU8(kVaCssAllowSoloReadyFlag, 1u);

				if (inRoom && session)
				{
					(void)session->room_css().sync_room_rules_to_guest();
				}
				else
				{
					// Enforce 2-Stock 1v1 rules in appState (+0x00 live & +0x4C backup) and LocalCssBlock + 0x458.
					constexpr uint32_t kApp = smash4_online::guest_layout::kAddrAppState;
					for (const uint32_t off : { smash4_online::guest_layout::kAppRuleLiveOff, smash4_online::guest_layout::kAppRuleBackupOff })
					{
						if (memory_isAddressRangeAccessible(kApp + off, 0x12u))
						{
							WriteGuestU8(kApp + off + smash4_online::guest_layout::kRuleDataStyleOff, 1u);       // Stock
							WriteGuestU8(kApp + off + smash4_online::guest_layout::kRuleDataTimeMinutesOff, 6u); // 6 min
							WriteGuestU8(kApp + off + smash4_online::guest_layout::kRuleDataStocksOff, 2u);      // 2 stocks
							WriteGuestU8(kApp + off + smash4_online::guest_layout::kRuleDataCustomSpecialsOff, 0u);
							WriteGuestU8(kApp + off + smash4_online::guest_layout::kRuleDataDamageRatioOff, 10u);
							WriteGuestU8(kApp + off + smash4_online::guest_layout::kRuleDataTimeMirrorOff, 6u);
							WriteGuestU8(kApp + off + smash4_online::guest_layout::kRuleDataPauseNormalOff, 0u);
						}
					}
					const uint32_t ruleVa = smash4_online::guest_layout::kAddrLocalCssBlock +
						static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssRuleBlockOff);
					if (memory_isAddressRangeAccessible(ruleVa, 12u))
					{
						WriteGuestU8(ruleVa + 0u, 0u);  // 1v1 (no teams)
						WriteGuestU8(ruleVa + 3u, 1u);  // Stock
						WriteGuestBE32(ruleVa + 8u, 2u); // 2 stocks
					}
				}

				// Keep remote slots P2..P4 non-joinable/empty locally on 1v1 CSS (P1 local cursor only).
				if (!inRoom)
				{
					for (uint32_t slot = 1u; slot < 4u; ++slot)
					{
						const uint32_t selVa = smash4_online::guest_layout::kAddrLocalCssBlock +
							slot * static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssSlotStride) +
							static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssFighterSelOff);
						if (memory_isAddressRangeAccessible(selVa, 10u))
						{
							WriteGuestU8(selVa + 2u, 0xFFu);
							WriteGuestU8(selVa + 3u, 0xFFu);
							WriteGuestU8(selVa + 6u, smash4_online::guest_layout::kCssKindEmpty);
							WriteGuestU8(selVa + 7u, 0xFFu);
						}
					}
				}
			}

			static void ConfigureCssPluginUiState(GuestTransitionGlue* glue, bool searchingNow, bool lockedNow) noexcept
			{
				if (!glue || !glue->session)
					return;
				const auto mode = static_cast<smash4_online::MatchQueueMode>(
					glue->requestedQueueMode.load(std::memory_order_acquire));
				smash4_online::plugins::CssUiState ui{};
				ui.queue_mode = mode;
				ui.idle_queue_label = ModePillLabelForQueue(mode);
				ui.idle_search_active = searchingNow;
				ui.connected = glue->session->has_active_handover_plan();
				ui.local_locked = lockedNow;
				ui.stock_count = 2u;
				if (ui.connected)
				{
					const auto plan = glue->session->active_handover_plan();
					for (const auto& peer : plan.peers)
					{
						if (!peer.is_local && !peer.display_name.empty())
						{
							ui.opponent_tag = peer.display_name;
							break;
						}
					}
				}
				glue->session->css().apply_ui_state(ui);
			}

			static void PushDynamicCssLumenTexts(PoyoBridge::GuestHookContext& poyoCtx, GuestTransitionGlue* glue, uint32_t cssThis, bool inRoom, uint32_t cssF) noexcept
			{
				if (!glue || !glue->session || cssThis < kMinValidGuestMem2Va || cssF < kMinCssLumenPushFrame)
					return;

				const uint32_t savedR3 = poyoCtx.gpr[3];
				const uint32_t savedR4 = poyoCtx.gpr[4];
				const uint32_t savedR5 = poyoCtx.gpr[5];

				if (!inRoom)
				{
					if (!glue->hasLumenSetTextUtf16 ||
					    !memory_isAddressRangeAccessible(cssThis + smash4_online::plugins::css_v304::kCssBaseLayoutOff, 4u))
						return;
					const uint32_t baseLayout = ReadGuestBE32(cssThis + smash4_online::plugins::css_v304::kCssBaseLayoutOff);
					if (!CanPushCssLumenTexts(cssF, baseLayout) || !memory_isAddressRangeAccessible(baseLayout + 0x2Cu, 4u))
						return;
					const uint32_t baseDoc = ReadGuestBE32(baseLayout + 0x2Cu);
					if (baseDoc < kMinValidGuestMem2Va || !memory_isAddressRangeAccessible(baseDoc, 0x40u))
						return;

					const auto ov = glue->session->css().current_overrides();
					bool pushName = false;
					bool pushStatus = false;
					{
						std::lock_guard lk(glue->cssTextMtx);
						pushName = (glue->lastPushedSlot2Name != ov.slot2_bottom_pill_text);
						pushStatus = (glue->lastPushedSlot2Status != ov.slot2_nothing_text);
					}
					if (pushName && !ov.slot2_bottom_pill_text.empty())
					{
						const uint32_t va = WriteCssLumenScratchUtf16Be(glue, 0u, ov.slot2_bottom_pill_text);
						if (va != 0u)
						{
							PoyoBridge::CallGuest(poyoCtx, smash4_online::plugins::css_v304::kVaLumenSetTextUtf16,
								baseLayout, smash4_online::plugins::css_v304::kSlot2NameTextSlot, va);
							std::lock_guard lk(glue->cssTextMtx);
							glue->lastPushedSlot2Name = ov.slot2_bottom_pill_text;
						}
					}
					if (pushStatus && !ov.slot2_nothing_text.empty())
					{
						const uint32_t va = WriteCssLumenScratchUtf16Be(glue, 1u, ov.slot2_nothing_text);
						if (va != 0u)
						{
							PoyoBridge::CallGuest(poyoCtx, smash4_online::plugins::css_v304::kVaLumenSetTextUtf16,
								baseLayout, smash4_online::plugins::css_v304::kSlot2WifiTextSlot, va);
							std::lock_guard lk(glue->cssTextMtx);
							glue->lastPushedSlot2Status = ov.slot2_nothing_text;
						}
					}
				}
				else
				{
					// Room CSS slots 11..14 belong to panelLumenDoc (captured from CSS::panelNametag_refresh at 0x028B7430),
					// updated via kVaLumenSetTextUtf16BySlot (0x02895AB4) after cssF >= 20u - NEVER baseLayout or 0x028954F4!
					const uint32_t panelDoc = glue->panelLumenDoc.load(std::memory_order_acquire);
					if (!glue->hasLumenSetTextUtf16BySlot ||
					    !CanPushCssLumenTexts(cssF, panelDoc) ||
					    !memory_isAddressRangeAccessible(panelDoc, 0x40u))
						return;

					const auto snap = glue->session->room_css().snapshot();
					const bool rdy = glue->session->room_css().is_local_ready();
					for (int i = 0; i < 4; ++i)
					{
						const std::string want = smash4_online::plugins::build_room_panel_display_name(snap, i, rdy);
						bool changed = false;
						{
							std::lock_guard lk(glue->cssTextMtx);
							changed = (glue->lastPushedRoomNames[static_cast<size_t>(i)] != want);
						}
						if (changed)
						{
							const uint32_t va = WriteCssLumenScratchUtf16Be(glue, 2u + static_cast<uint32_t>(i), want);
							if (va != 0u)
							{
								PoyoBridge::CallGuest(poyoCtx, kVaLumenSetTextUtf16BySlot,
									panelDoc, smash4_online::plugins::room_css_v304::kPanelNameTextSlotBase + static_cast<uint32_t>(i), va);
								if (glue->hasLumenMcSetVisible)
								{
									const uint32_t panelObj = glue->panelNametagObj[static_cast<size_t>(i)].load(std::memory_order_acquire);
									if (panelObj >= kMinValidGuestMem2Va && memory_isAddressRangeAccessible(panelObj + 0x34u, 8u))
									{
										const bool showName = snap.slots[static_cast<size_t>(i)].occupied;
										PoyoBridge::CallGuest(poyoCtx, kVaLumenMcSetVisible, panelObj + 0x34u, showName ? 1u : 0u);
									}
								}
								std::lock_guard lk(glue->cssTextMtx);
								glue->lastPushedRoomNames[static_cast<size_t>(i)] = want;
							}
						}
					}
				}

				poyoCtx.gpr[3] = savedR3;
				poyoCtx.gpr[4] = savedR4;
				poyoCtx.gpr[5] = savedR5;
			}

			static PoyoBridge::GuestHookAction HookTrampoline(PoyoBridge::GuestHookContext& poyoCtx, void* user) noexcept
			{
				auto* entry = static_cast<HookEntry*>(user);
				if (!entry || !entry->fn)
					return PoyoBridge::GuestHookAction::RunOriginal;

				GuestTransitionGlue* glue = entry->glue;
				const uint32_t va = entry->va;

				// 1. Boot-to-Online: skip SpotPass prompt (BootSequenceScene state 5 -> 6).
				if (glue && va == smash4_online::v304_hooks::kVaBootSeqEnterState &&
				    glue->bootToOnlinePending.load(std::memory_order_acquire))
				{
					const uint32_t bootSeq = poyoCtx.gpr[3];
					if (bootSeq >= 0x10000000u && memory_isAddressRangeAccessible(bootSeq + 0x8Cu, 4u) &&
					    ReadGuestBE32(bootSeq + 0x8Cu) == 5u)
					{
						WriteGuestBE32(bootSeq + 0x8Cu, 6u);
						cemuLog_log(LogType::Force, "[ForGlory] Boot-to-Online: skipped SpotPass prompt (BootSequenceScene state 5 -> 6)");
					}
				}

				// 2. Boot-to-Online: rewrite TitleSequenceScene -> MenuSequenceScene on SceneManager::replaceScene.
				if (glue && va == smash4_online::v304_hooks::kVaSceneManagerReplaceScene)
				{
					if (poyoCtx.gpr[3] >= 0x10000000u)
						glue->sceneMgrThis.store(poyoCtx.gpr[3], std::memory_order_release);
					if (glue->hasSceneReqSetName && poyoCtx.gpr[4] >= 0x02000000u)
					{
						std::string targetScene;
						if (ReadGuestCString(poyoCtx.gpr[4] + 8u, targetScene, 64u) &&
						    targetScene == "TitleSequenceScene" &&
						    glue->bootToOnlinePending.exchange(false, std::memory_order_acq_rel))
						{
							const uint32_t savedR3 = poyoCtx.gpr[3];
							const uint32_t savedR4 = poyoCtx.gpr[4];
							PoyoBridge::CallGuest(poyoCtx, kVaSceneRequestSetName, savedR4, kVaMenuSequenceSceneName);
							poyoCtx.gpr[3] = savedR3;
							poyoCtx.gpr[4] = savedR4;
							glue->bootToOnlineWantWifiView.store(true, std::memory_order_release);
							cemuLog_log(LogType::Force, "[ForGlory] Boot-to-Online: rewriting TitleSequenceScene -> MenuSequenceScene");
						}
					}
				}

				// 3. MenuSequenceScene::executeTransition -> redirect cleanly to MeleeLocalSequenceScene (mode 35).
				if (glue && va == smash4_online::v304_hooks::kVaMenuSeqExecuteTransition &&
				    glue->pendingMenuSeqToCss.exchange(false, std::memory_order_acq_rel))
				{
					const uint32_t menuSeq = poyoCtx.gpr[3];
					if (menuSeq >= 0x10000000u &&
					    memory_isAddressRangeAccessible(menuSeq + smash4_online::guest_layout::kMenuSeqStateIdOff, 4u))
					{
						WriteGuestBE32(menuSeq + smash4_online::guest_layout::kMenuSeqStateIdOff,
							smash4_online::guest_layout::kMenuSeqStateMeleeLocal);
						WriteGuestBE32(smash4_online::guest_layout::kAddrAppState + smash4_online::guest_layout::kAppGlobalModeIdOff, 0x01u);
						cemuLog_log(LogType::Force, "[ForGlory] MenuSequenceScene::executeTransition -> native Online CSS handoff (mode=35)");
					}
				}

				// 4. Bypass unsafe Poyo nested CallOriginal() hooks on fiber-yielding scene functions,
				//    and build native 2-panel 1v1 CSS (NEVER 4-slot FFA!) or 4-panel Room CSS directly.
				if (glue && va == smash4_online::plugins::room_css_v304::kVaCssNormalSetupLayout)
				{
					// Gate strictly on onlineIntentActive so Local Smash NEVER gets hijacked by stale online state.
					const bool isOnline = glue->onlineIntentActive.load(std::memory_order_acquire);
					const uint32_t cssThis = poyoCtx.gpr[3];
					if (!isOnline || cssThis < 0x10000000u)
					{
						WriteGuestU8(kVaCssAllowSoloReadyFlag, 0u);
						return PoyoBridge::GuestHookAction::RunOriginal;
					}

					const bool inRoom = glue->inRoomCssMode.load(std::memory_order_acquire) ||
					                    (glue->session && glue->session->room_css().is_active());
					WriteOnlineCssGuestRulesAndSlots(inRoom, glue->session);

					if (glue->session)
					{
						if (inRoom)
						{
							glue->session->css().on_scene_change("CharacterSelectNormalScene");
							glue->session->room_css().set_online_engaged(true);
							glue->session->room_css().set_room_session_mode(true);
						}
						else
						{
							// Activate CssPlugin MSBT overrides BEFORE type_3 layout queries MmelChara_36/46/57!
							const bool searchingNow =
								(glue->session->phase() == smash4_online::SessionPhase::kSearching) ||
								(glue->session->matchmaking().state() == smash4_online::MatchmakingState::kQueuing);
							glue->session->room_css().set_room_session_mode(false);
							glue->session->css().set_online_engaged(true);
							glue->session->css().on_scene_change("CharacterSelect1on1Scene");
							ConfigureCssPluginUiState(glue, searchingNow, searchingNow);
						}
					}

					glue->activeCssThis.store(cssThis, std::memory_order_release);
					glue->ResetCssPanelState();
					{
						std::lock_guard lk(glue->cssTextMtx);
						glue->lastPushedSlot2Name.clear();
						glue->lastPushedSlot2Status.clear();
						glue->lastPushedRoomNames.fill({});
					}

					WriteGuestBE32(cssThis + 964u, 0x00370017u);
					const uint32_t savedR3 = poyoCtx.gpr[3];
					const uint32_t savedR4 = poyoCtx.gpr[4];
					PoyoBridge::CallGuest(poyoCtx, 0x020499B8u, cssThis); // bg_2 Online header
					if (inRoom)
					{
						WriteGuestBE32(cssThis + 0x154u, 1u); // 1 local cursor
						WriteGuestBE32(cssThis + 0x158u, 4u); // 4 room panels
						PoyoBridge::CallGuest(poyoCtx, 0x02047658u, cssThis, 1u); // Teams toggle
						PoyoBridge::CallGuest(poyoCtx, 0x020479C4u, cssThis);     // Room Rules
						PoyoBridge::CallGuest(poyoCtx, 0x02048A78u, cssThis);     // Visibility/Code badge
						PoyoBridge::CallGuest(poyoCtx, 0x0204959Cu, cssThis, 0u); // type_1 4-panel Room layout
						cemuLog_log(LogType::Force, "[ForGlory] Built native 4-panel Room CSS layout (bg_2 + type_1, allow_solo_ready=1)");
					}
					else
					{
						WriteGuestBE32(cssThis + 0x154u, 1u); // 1 local cursor (P1 only)
						WriteGuestBE32(cssThis + 0x158u, 2u); // 2 panels (strictly 1v1, NEVER 4-slot FFA!)
						WriteGuestU8(cssThis + 0x360u, 1u);
						PoyoBridge::CallGuest(poyoCtx, 0x0204772Cu, cssThis, 1u); // display-only mode badge
						PoyoBridge::CallGuest(poyoCtx, 0x02047C54u, cssThis);     // display-only Stock badge
						PoyoBridge::CallGuest(poyoCtx, 0x02048A78u, cssThis);     // status badge
						PoyoBridge::CallGuest(poyoCtx, 0x0204964Cu, cssThis, 0u); // type_3 2-panel 1v1 layout
						const auto ov = glue->session ? glue->session->css().current_overrides()
							: smash4_online::plugins::CssOverrideSnapshot{};
						cemuLog_log(LogType::Force,
							"[ForGlory] Built native 1v1 Online CSS layout (bg_2 + type_3 2-panel, mode='{}', allow_solo_ready=1, p2='{}' / '{}')",
							ov.mode_pill_text, ov.slot2_bottom_pill_text, ov.slot2_nothing_text);
					}
					poyoCtx.gpr[3] = savedR3;
					poyoCtx.gpr[4] = savedR4;
					if (!Rollback::HasBaseSnapshot())
					{
						glue->cssLayoutBuilt.store(true, std::memory_order_release);
						glue->cssEnteredBootFrame.store(Rollback::GetBootSwapCount(), std::memory_order_release);
						glue->pendingBaseCapture.store(true, std::memory_order_release);
					}
					return PoyoBridge::GuestHookAction::Return;
				}

				// 4a-2. CSS::panelNametag_refresh (0x028B7430): capture panelLumenDoc (*(node + 0x2C)) & panel widget pointers,
				//       always running original so native nametag MovieClip handles initialize cleanly.
				if (glue && va == smash4_online::plugins::room_css_v304::kVaCssPanelNametagRefresh)
				{
					const uint32_t widgetThis = poyoCtx.gpr[3];
					if (widgetThis >= kMinValidGuestMem2Va && memory_isAddressRangeAccessible(widgetThis + 0x18u, 0x24u))
					{
						const uint8_t panelSlot = ReadGuestU8(widgetThis + 0x18u);
						const uint32_t node = ReadGuestBE32(widgetThis + 0x30u);
						const uint32_t doc = (node >= kMinValidGuestMem2Va && memory_isAddressRangeAccessible(node + 0x2Cu, 4u))
							? ReadGuestBE32(node + 0x2Cu) : 0u;
						if (panelSlot < 4u)
						{
							glue->panelNametagObj[panelSlot].store(widgetThis, std::memory_order_release);
							std::lock_guard lk(glue->cssTextMtx);
							glue->lastPushedRoomNames[panelSlot].clear();
						}
						if (doc >= kMinValidGuestMem2Va)
							glue->panelLumenDoc.store(doc, std::memory_order_release);
					}
					return PoyoBridge::GuestHookAction::RunOriginal;
				}

				// 4b. Live Online CSS per-frame maintenance (non-CallOriginal safe pre-hook on kVaCssBaseUpdate):
				//     re-assert allow_solo_ready=1 (CSS init zeroes +0x6BC), block local P2 join, track P1 pick,
				//     and push live dynamic P2/Room Lumen text updates after cssF >= 20u.
				if (glue && va == smash4_online::plugins::room_css_v304::kVaCssBaseUpdate)
				{
					if (glue->onlineIntentActive.load(std::memory_order_acquire))
					{
						const uint32_t cssThis = poyoCtx.gpr[3];
						const bool inRoom = glue->inRoomCssMode.load(std::memory_order_acquire);
						const uint32_t cssF = glue->cssUpdateFrame.fetch_add(1u, std::memory_order_acq_rel) + 1u;
						WriteGuestU8(kVaCssAllowSoloReadyFlag, 1u);
						if (!inRoom)
						{
							for (uint32_t slot = 1u; slot < 4u; ++slot)
							{
								const uint32_t selVa = smash4_online::guest_layout::kAddrLocalCssBlock +
									slot * static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssSlotStride) +
									static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssFighterSelOff);
								if (memory_isAddressRangeAccessible(selVa, 10u))
								{
									if (ReadGuestU8(selVa + 6u) != smash4_online::guest_layout::kCssKindEmpty)
										WriteGuestU8(selVa + 6u, smash4_online::guest_layout::kCssKindEmpty);
									if (ReadGuestU8(selVa + 3u) != 0xFFu)
										WriteGuestU8(selVa + 3u, 0xFFu);
								}
							}
						}
						const uint32_t p1SelVa = smash4_online::guest_layout::kAddrLocalCssBlock +
							static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssFighterSelOff);
						if (memory_isAddressRangeAccessible(p1SelVa, 10u))
						{
							const uint8_t kind0 = ReadGuestU8(p1SelVa + 6u);
							const uint8_t fid0 = ReadGuestU8(p1SelVa + 2u);
							const uint8_t cid0 = ReadGuestU8(p1SelVa + 4u);
							if (kind0 == smash4_online::guest_layout::kCssKindHuman && fid0 != 0xFFu)
							{
								const uint8_t prevFid = glue->livePickedFighterId.exchange(fid0, std::memory_order_acq_rel);
								const uint8_t prevCid = glue->livePickedCostumeId.exchange(cid0, std::memory_order_acq_rel);
								if (prevFid != fid0 || prevCid != cid0)
									glue->livePickDirty.store(true, std::memory_order_release);
							}
						}
						if (cssThis >= 0x10000000u)
						{
							glue->activeCssThis.store(cssThis, std::memory_order_release);
							PushDynamicCssLumenTexts(poyoCtx, glue, cssThis, inRoom, cssF);
						}
					}
					return PoyoBridge::GuestHookAction::RunOriginal;
				}

				// 4c. CSS::isReadyToFight (0x0290CD88): enable native flaming READY TO FIGHT! banner
				//     as soon as P1 has picked a fighter and is not already searching/ready.
				if (glue && va == smash4_online::plugins::room_css_v304::kVaCssIsReadyToFight)
				{
					if (!glue->onlineIntentActive.load(std::memory_order_acquire))
						return PoyoBridge::GuestHookAction::RunOriginal;
					const uint32_t p1SelVa = smash4_online::guest_layout::kAddrLocalCssBlock +
						static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssFighterSelOff);
					bool p1Ready = false;
					if (memory_isAddressRangeAccessible(p1SelVa, 10u))
					{
						const uint8_t kind0 = ReadGuestU8(p1SelVa + 6u);
						const uint8_t fid0 = ReadGuestU8(p1SelVa + 2u);
						p1Ready = (kind0 == smash4_online::guest_layout::kCssKindHuman && fid0 != 0xFFu);
					}
					const bool inRoom = glue->inRoomCssMode.load(std::memory_order_acquire);
					const bool searching = glue->session &&
						(glue->session->phase() == smash4_online::SessionPhase::kSearching ||
						 glue->session->matchmaking().state() == smash4_online::MatchmakingState::kQueuing);
					const bool roomReady = inRoom && glue->session && glue->session->room_css().is_local_ready();
					poyoCtx.gpr[3] = (p1Ready && !searching && !roomReady) ? 1u : 0u;
					return PoyoBridge::GuestHookAction::Return;
				}

				// 4d. CSS::onReadyBannerPressed (0x02051A58): START or clicking READY TO FIGHT! banner on Online CSS.
				if (glue && va == smash4_online::v304_hooks::kVaCssOnReadyBannerPressed)
				{
					if (!glue->onlineIntentActive.load(std::memory_order_acquire))
						return PoyoBridge::GuestHookAction::RunOriginal;
					const uint32_t p1SelVa = smash4_online::guest_layout::kAddrLocalCssBlock +
						static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssFighterSelOff);
					if (memory_isAddressRangeAccessible(p1SelVa, 10u))
					{
						const uint8_t fid0 = ReadGuestU8(p1SelVa + 2u);
						const uint8_t cid0 = ReadGuestU8(p1SelVa + 4u);
						if (fid0 != 0xFFu)
						{
							glue->livePickedFighterId.store(fid0, std::memory_order_release);
							glue->livePickedCostumeId.store(cid0, std::memory_order_release);
							glue->livePickDirty.store(true, std::memory_order_release);
						}
					}
					const bool inRoom = glue->inRoomCssMode.load(std::memory_order_acquire);
					const auto mode = static_cast<smash4_online::MatchQueueMode>(
						glue->requestedQueueMode.load(std::memory_order_acquire));
					if (inRoom)
					{
						if (glue->session && glue->session->matchmaking().state() == smash4_online::MatchmakingState::kInRoom)
						{
							if (!glue->session->room_css().is_local_ready())
							{
								glue->session->room_css().set_local_ready(true);
								cemuLog_log(LogType::Force, "[ForGlory] Room CSS START -> local player READY (room='{}')",
									glue->session->matchmaking().room_code());
							}
						}
						else
						{
							glue->openRoomModalRequested.store(true, std::memory_order_release);
						}
					}
					else if (mode == smash4_online::MatchQueueMode::kDirect)
					{
						const bool alreadyConnecting = glue->startDirectConnectRequested.load(std::memory_order_acquire) ||
							(glue->session && glue->session->matchmaking().state() != smash4_online::MatchmakingState::kIdle);
						if (glue->hasDirectTargetCode.load(std::memory_order_acquire))
						{
							if (!alreadyConnecting)
							{
								glue->startDirectConnectRequested.store(true, std::memory_order_release);
								ConfigureCssPluginUiState(glue, true, true);
								cemuLog_log(LogType::Force, "[ForGlory] Direct CSS START -> connecting with target code");
							}
						}
						else if (!alreadyConnecting)
						{
							glue->openDirectModalRequested.store(true, std::memory_order_release);
						}
					}
					else
					{
						const bool alreadySearching = glue->startQueueRequested.load(std::memory_order_acquire) ||
							(glue->session &&
							 (glue->session->phase() == smash4_online::SessionPhase::kSearching ||
							  glue->session->matchmaking().state() == smash4_online::MatchmakingState::kQueuing));
						if (!alreadySearching)
						{
							glue->startQueueRequested.store(true, std::memory_order_release);
							ConfigureCssPluginUiState(glue, true, true);
							cemuLog_log(LogType::Force, "[ForGlory] Online CSS START (0x02051A58) -> starting matchmaking ({})",
								smash4_online::queue_mode_name(mode));
						}
					}
					return PoyoBridge::GuestHookAction::Return;
				}

				// 4e. Hold B leaving Online CSS (0x020523B8): cancel search/room, clear ALL online CSS flags,
				//     clear BaseSnapshot, arm clean return to MenuViewWifiScene, and run original exit cleanly!
				if (glue && va == smash4_online::v304_hooks::kVaCssExitToStageSelectB)
				{
					const bool wasOnline = glue->onlineIntentActive.load(std::memory_order_acquire) ||
					                       (glue->session && glue->session->is_online_engaged());
					if (wasOnline)
					{
						glue->returnToWifiOnNextMenuOpen.store(true, std::memory_order_release);
						glue->onlineIntentActive.store(false, std::memory_order_release);
						glue->inRoomCssMode.store(false, std::memory_order_release);
						glue->pendingMenuViewExit.store(false, std::memory_order_release);
						glue->pendingMenuSeqToCss.store(false, std::memory_order_release);
						glue->transitionGuard.OnLeaveCssToMenu();
						glue->startQueueRequested.store(false, std::memory_order_release);
						glue->startDirectConnectRequested.store(false, std::memory_order_release);
						glue->cssLayoutBuilt.store(false, std::memory_order_release);
						glue->pendingBaseCapture.store(false, std::memory_order_release);
						glue->activeCssThis.store(0u, std::memory_order_release);
						glue->ResetCssPanelState();
						glue->seqSceneThis.store(0u, std::memory_order_release);
						glue->closeOverlayModalsRequested.store(true, std::memory_order_release);
						WriteGuestU8(kVaCssAllowSoloReadyFlag, 0u);
						Rollback::ClearBaseSnapshot();

						if (glue->session)
						{
							glue->session->online_menu().set_return_to_wifi_pending(
								true, smash4_online::guest_layout::kMenuViewWifiTop);
							smash4_online::GuestCallContext exitCtx{};
							exitCtx.hooked_pc = entry->va;
							exitCtx.gpr = poyoCtx.gpr;
							exitCtx.lr = poyoCtx.lr;
							exitCtx.pc = poyoCtx.pc;
							exitCtx.core_id = poyoCtx.coreId;
							exitCtx.opaque_engine = &poyoCtx;
							exitCtx.read_f_ps0 = &ReadFprPs0Bridge;
							exitCtx.write_f_ps0 = &WriteFprPs0Bridge;
							(void)entry->fn(exitCtx, entry->user);
							glue->session->css().set_online_engaged(false);
							glue->session->css().on_scene_change("MenuViewWifiScene");
							glue->session->room_css().set_online_engaged(false);
							glue->session->room_css().set_room_session_mode(false);
							glue->session->rules().set_online_engaged(false);
							glue->session->rules().set_room_session_mode(false);
							(void)glue->session->rules().restore_offline_app_state_if_saved();
						}
						cemuLog_log(LogType::Force,
							"[ForGlory] Hold B (0x020523B8) leaving Online CSS -> armed return to MenuViewWifiScene & cleared onlineIntentActive");
						return PoyoBridge::GuestHookAction::RunOriginal;
					}
				}

				if (va == smash4_online::plugins::room_css_v304::kVaBtn08CustomWidgetRefresh ||
				    va == smash4_online::plugins::css_v304::kVaApplyCustomEquipAndSpecials ||
				    va == smash4_online::plugins::css_v304::kVa1on1Ctor ||
				    va == smash4_online::plugins::css_v304::kVa1on1Init ||
				    va == smash4_online::v304_hooks::kVaBattleLoadStepMain ||
				    va == smash4_online::v304_hooks::kVaBattleLoadWorkerLoop ||
				    va == smash4_online::guest_layout::kVaSssV11Init ||
				    va == smash4_online::guest_layout::kVaSssV15Finalize ||
				    va == smash4_online::guest_layout::kVaSssV23Step)
				{
					return PoyoBridge::GuestHookAction::RunOriginal;
				}

				// 5. Track MeleeLocalSequenceScene pointer (strictly from EnterState/Update, NEVER PushCSS which takes 0 args!)
				//    and arm settled BaseSnapshot capture on PushCSS.
				if (glue && (va == smash4_online::v304_hooks::kVaMeleeLocalEnterState ||
				             va == smash4_online::v304_hooks::kVaMeleeLocalPushCss ||
				             va == smash4_online::v304_hooks::kVaMeleeLocalUpdate))
				{
					if ((va == smash4_online::v304_hooks::kVaMeleeLocalEnterState ||
					     va == smash4_online::v304_hooks::kVaMeleeLocalUpdate) &&
					    poyoCtx.gpr[3] >= 0x10000000u)
					{
						glue->seqSceneThis.store(poyoCtx.gpr[3], std::memory_order_release);
					}
					if (va == smash4_online::v304_hooks::kVaMeleeLocalEnterState)
					{
						uint32_t nextState = poyoCtx.gpr[4];
						if (poyoCtx.gpr[3] >= 0x10000000u &&
						    memory_isAddressRangeAccessible(poyoCtx.gpr[3] + smash4_online::guest_layout::kMeleeLocalStateMachineOff + 0x40u, 4u))
						{
							const uint32_t smState = ReadGuestBE32(poyoCtx.gpr[3] + smash4_online::guest_layout::kMeleeLocalStateMachineOff + 0x40u);
							if (smState != 0u)
								nextState = smState;
						}
						if (nextState == 1u)
							return PoyoBridge::GuestHookAction::RunOriginal;
					}
					if (va == smash4_online::v304_hooks::kVaMeleeLocalPushCss)
					{
						glue->transitionGuard.OnPushCssSettled();
						glue->pendingMenuViewExit.store(false, std::memory_order_release);
						glue->pendingMenuSeqToCss.store(false, std::memory_order_release);
						const bool isOnline = glue->onlineIntentActive.load(std::memory_order_acquire);
						if (isOnline && !Rollback::HasBaseSnapshot())
						{
							glue->cssEnteredBootFrame.store(Rollback::GetBootSwapCount(), std::memory_order_release);
							glue->pendingBaseCapture.store(true, std::memory_order_release);
							cemuLog_log(LogType::Force, "[ForGlory] MeleeLocalSequenceScene::PushCSS (seq=0x{:08x}, bootFrame={}) -> armed settled BaseSnapshot capture",
								glue->seqSceneThis.load(std::memory_order_acquire), Rollback::GetBootSwapCount());
						}
					}
					if (va == smash4_online::v304_hooks::kVaMeleeLocalUpdate &&
					    glue->awaitingEnterState3.load(std::memory_order_acquire))
					{
						if (glue->session && glue->session->phase() == smash4_online::SessionPhase::kLaunchingMatch)
							return PoyoBridge::GuestHookAction::Return;
						glue->awaitingEnterState3.store(false, std::memory_order_release);
					}
				}

				if (glue && va == smash4_online::v304_hooks::kVaMeleeLocalLaunchMelee)
				{
					glue->awaitingEnterState3.store(false, std::memory_order_release);
					cemuLog_log(LogType::Force, "[ForGlory] MeleeLocalSequenceScene::LaunchMelee (seq=0x{:08x}) reached",
						poyoCtx.gpr[3]);
				}
				if (glue && va == smash4_online::v304_hooks::kVaBattleSceneOnSimStart)
				{
					const auto curPhase = glue->session ? glue->session->phase() : smash4_online::SessionPhase::kDisabled;
					if (glue->session && glue->session->is_online_engaged() &&
					    curPhase == smash4_online::SessionPhase::kLaunchingMatch)
					{
						glue->session->reseed_match_prng_now();
						glue->unpausedTickCount.store(0u, std::memory_order_release);
						glue->waitingPostLoadUnpaused.store(true, std::memory_order_release);
						cemuLog_log(LogType::Force,
							"[ForGlory] BattleScene::OnSimStart (0x02FF69A8) at bootFrame={} -> waiting for post-load MeleePause::State_Unpaused (tick 12) before arming Network Rollback",
							Rollback::GetBootSwapCount());
						return PoyoBridge::GuestHookAction::RunOriginal;
					}
				}
				if (glue && va == smash4_online::v304_hooks::kVaMeleePauseUpdateUnpaused &&
				    glue->waitingPostLoadUnpaused.load(std::memory_order_acquire))
				{
					if (glue->session && glue->session->phase() == smash4_online::SessionPhase::kLaunchingMatch)
					{
						const uint32_t tick = glue->unpausedTickCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
						if (tick >= 12u && glue->waitingPostLoadUnpaused.exchange(false, std::memory_order_acq_rel))
						{
							smash4_online::GuestCallContext simCtx{};
							simCtx.hooked_pc = smash4_online::v304_hooks::kVaBattleSceneOnSimStart;
							simCtx.gpr = poyoCtx.gpr;
							simCtx.lr = poyoCtx.lr;
							simCtx.pc = poyoCtx.pc;
							simCtx.core_id = poyoCtx.coreId;
							simCtx.opaque_engine = &poyoCtx;
							simCtx.read_f_ps0 = &ReadFprPs0Bridge;
							simCtx.write_f_ps0 = &WriteFprPs0Bridge;
							(void)glue->session->on_battle_on_sim_start(simCtx);
							cemuLog_log(LogType::Force,
								"[ForGlory] Post-load MeleePause::State_Unpaused tick={} at bootFrame={} -> arming Frame-0 Network Rollback!",
								tick, Rollback::GetBootSwapCount());
						}
					}
					else
					{
						glue->waitingPostLoadUnpaused.store(false, std::memory_order_release);
					}
				}

				// 5. App::MainLoopSeam -> execute clean CSS pop + LaunchMelee when MatchFound handover is ready.
				if (glue && va == smash4_online::v304_hooks::kVaMainLoopSeam &&
				    glue->pendingForceLaunchGuest.load(std::memory_order_acquire))
				{
					const uint32_t seqThis = glue->seqSceneThis.load(std::memory_order_acquire);
					const bool practiceActive = (glue->session != nullptr) &&
					                            (glue->session->practice_queue().is_active() ||
					                             glue->session->practice_queue().is_pending_enter());
					if (seqThis >= 0x10000000u && Rollback::HasBaseSnapshot() && !practiceActive &&
					    glue->pendingForceLaunchGuest.exchange(false, std::memory_order_acq_rel))
					{
						const uint32_t seqMgr = memory_isAddressRangeAccessible(seqThis, 4u) ? ReadGuestBE32(seqThis) : 0u;
						const uint32_t savedR3 = poyoCtx.gpr[3];
						const uint32_t savedR4 = poyoCtx.gpr[4];
						// Ensure appState rule data & Regular 4P Smash mode (0x01) are set before BuildMatchFromCSS.
						if (glue->session &&
						    memory_isAddressRangeAccessible(smash4_online::guest_layout::kAddrAppState,
						                                    smash4_online::guest_layout::kAppStateRuleRegionBytes))
						{
							const auto setupNow = glue->session->active_match_setup();
							uint8_t* appBuf = memory_getPointerFromVirtualOffset(smash4_online::guest_layout::kAddrAppState);
							Rollback::EnsureWritable(appBuf, smash4_online::guest_layout::kAppStateRuleRegionBytes);
							smash4_online::guest_layout::AppStateRuleParams ap{};
							ap.style = setupNow.style;
							ap.time_minutes = setupNow.time_minutes;
							ap.stocks = setupNow.stock_count;
							ap.custom_specials = setupNow.custom_specials;
							ap.damage_ratio = setupNow.damage_ratio;
							ap.team_attack = setupNow.team_attack;
							ap.pause_normal = setupNow.pause_enabled;
							ap.item_frequency = 0u;
							(void)smash4_online::guest_layout::write_app_state_rule_data(
								appBuf, smash4_online::guest_layout::kAppStateRuleRegionBytes, ap);
							WriteGuestBE32(smash4_online::guest_layout::kVaGlobalModeId,
								smash4_online::guest_layout::kGlobalModeRegularSmash);
						}
						// BuildMatchFromCSS pre-hook in OnlineSession injects active_setup_ into LocalCssBlock.
						PoyoBridge::CallGuest(poyoCtx, smash4_online::v304_hooks::kVaMeleeLocalBuildMatchFromCss, seqThis);
						if (seqMgr >= 0x01000000u && memory_isAddressRangeAccessible(seqMgr, 0x48u) &&
						    glue->hasPopScene && glue->hasStateMachineRequestState)
						{
							cemuLog_log(LogType::Force,
								"[ForGlory] MainLoopSeam: popping CSS & entering MeleeLocalSequenceScene state 3 (seq=0x{:08x}, mgr=0x{:08x})",
								seqThis, seqMgr);
							glue->awaitingEnterState3.store(true, std::memory_order_release);
							PoyoBridge::CallGuest(poyoCtx, kVaSceneManagerPopScene, seqMgr);
							PoyoBridge::CallGuest(poyoCtx, kVaStateMachineRequestState,
								seqThis + smash4_online::guest_layout::kMeleeLocalStateMachineOff, 3u);
							cemuLog_log(LogType::Force, "[ForGlory] MainLoopSeam: PopScene + RequestState(3) complete");
						}
						else
						{
							cemuLog_log(LogType::Force,
								"[ForGlory] MainLoopSeam: fallback launching MeleeScene directly (seq=0x{:08x})",
								seqThis);
							PoyoBridge::CallGuest(poyoCtx, smash4_online::v304_hooks::kVaMeleeLocalLaunchMelee, seqThis);
						}
						poyoCtx.gpr[3] = savedR3;
						poyoCtx.gpr[4] = savedR4;
					}
				}

				// Capture pre-call state for MenuButtonSequenceScene::OnButtonDecide (0x0218AAA0).
				const bool isMenuOnButtonDecide = (glue != nullptr && va == smash4_online::plugins::online_menu_v304::kVaMenuOnButtonDecide);
				if (isMenuOnButtonDecide && glue->transitionGuard.IsTransitionInFlight())
				{
					// Strict single-shot idempotency: block duplicate OnButtonDecide calls while CSS exit is already in flight.
					return PoyoBridge::GuestHookAction::Return;
				}
				const uint32_t preDecideMenuThis = isMenuOnButtonDecide ? poyoCtx.gpr[3] : 0u;
				const uint32_t preDecideViewIdx = isMenuOnButtonDecide ? poyoCtx.gpr[4] : 0u;
				const uint32_t preDecideActionId = isMenuOnButtonDecide ? poyoCtx.gpr[5] : 0u;
				const bool preDecideInFlight = isMenuOnButtonDecide ? glue->transitionGuard.IsTransitionInFlight() : false;

				smash4_online::GuestCallContext ctx{};
				ctx.hooked_pc = entry->va;
				ctx.gpr = poyoCtx.gpr;
				ctx.lr = poyoCtx.lr;
				ctx.pc = poyoCtx.pc;
				ctx.core_id = poyoCtx.coreId;
				ctx.opaque_engine = &poyoCtx;
				ctx.read_f_ps0 = &ReadFprPs0Bridge;
				ctx.write_f_ps0 = &WriteFprPs0Bridge;
				const auto act = entry->fn(ctx, entry->user);

				// Write modified guest registers back to PoyoBridge before returning to guest.
				poyoCtx.gpr = ctx.gpr;
				poyoCtx.lr = ctx.lr;
				poyoCtx.pc = ctx.pc;

				if (isMenuOnButtonDecide && act == smash4_online::HookAction::kReturn)
				{
					const bool nowInFlight = glue->transitionGuard.IsTransitionInFlight();
					const bool armedCssExit = !preDecideInFlight && nowInFlight;
					if (armedCssExit)
					{
						const auto plan = smash4_online::resolve_online_menu_button_decide(preDecideViewIdx, preDecideActionId);
						const bool isRoom = (plan.queue_mode == smash4_online::MatchQueueMode::kWithFriends);
						glue->onlineIntentActive.store(true, std::memory_order_release);
						glue->inRoomCssMode.store(isRoom, std::memory_order_release);
						glue->requestedQueueMode.store(static_cast<uint8_t>(plan.queue_mode), std::memory_order_release);
						glue->startQueueRequested.store(false, std::memory_order_release);
						glue->startDirectConnectRequested.store(false, std::memory_order_release);
						if (!isRoom && glue->session)
						{
							// Enter 1v1 CSS idle-ready ("PRESS START TO QUEUE") so player picks fighter before queuing.
							glue->session->cancel_search();
							ConfigureCssPluginUiState(glue, false, false);
						}
						if (plan.queue_mode == smash4_online::MatchQueueMode::kDirect)
						{
							glue->openDirectModalRequested.store(true, std::memory_order_release);
						}
						else if (isRoom)
						{
							glue->openRoomModalRequested.store(true, std::memory_order_release);
						}
						cemuLog_log(LogType::Force,
							"[ForGlory] OnButtonDecide(view={}, action={}) -> entering Online CSS (mode={}, inRoom={})",
							preDecideViewIdx, preDecideActionId, smash4_online::queue_mode_name(plan.queue_mode), isRoom ? 1 : 0);
					}
					else if (!nowInFlight && glue->hasMenuChangeView && preDecideMenuThis >= 0x10000000u)
					{
						// Belt-and-suspenders anti-softlock: if OnlineMenuPlugin blocked a tile after setActive(0),
						// reopen the same menu view cleanly behind the native PopupManager notice.
						const uint32_t sr3 = poyoCtx.gpr[3];
						const uint32_t sr4 = poyoCtx.gpr[4];
						PoyoBridge::CallGuest(poyoCtx, kVaMenuChangeView, preDecideMenuThis, preDecideViewIdx);
						poyoCtx.gpr[3] = sr3;
						poyoCtx.gpr[4] = sr4;
						cemuLog_log(LogType::Force,
							"[ForGlory] OnButtonDecide(view={}, action={}) blocked -> reopened view {} cleanly (zero softlock)",
							preDecideViewIdx, preDecideActionId, preDecideViewIdx);
					}
				}

				// Keep MeleeLocalSequenceScene::EnterState(1) running natively so CSS always pushes
				// while OnlineSession / plugin captures BaseSnapshot at the next frame boundary.
				if (va == smash4_online::v304_hooks::kVaMeleeLocalEnterState &&
				    act == smash4_online::HookAction::kReturn)
				{
					return PoyoBridge::GuestHookAction::RunOriginal;
				}

				switch (act)
				{
				case smash4_online::HookAction::kReturn:
					return PoyoBridge::GuestHookAction::Return;
				case smash4_online::HookAction::kContinueAt:
					return PoyoBridge::GuestHookAction::ContinueAt;
				case smash4_online::HookAction::kRunOriginal:
				default:
					return PoyoBridge::GuestHookAction::RunOriginal;
				}
			}

			WiiuNetTransportBridge& m_transport;
			GuestTransitionGlue& m_glue;
			GuestScratchArena m_scratchArena;
			uint32_t m_hostPoolMptr = 0u;
			uint32_t m_cssLumenPoolMptr = 0u;
			std::mutex m_hookMtx;
			std::array<HookEntry, kMaxHookSlots> m_hookTable{};
			std::array<uint8_t, 32> m_manifestSha256{};
			bool m_nonVanillaMod = false;
			std::atomic<bool> m_stripOnlineStart{ false };
			std::atomic<bool> m_popupDraining{ false };
		};

		// ---- Thin OnlinePlugin::IPlugin Wrapper ----
		class ForGloryOnlinePluginImpl final : public OnlinePlugin::IPlugin
		{
		public:
			ForGloryOnlinePluginImpl()
				: m_host(m_transport, m_glue)
				, m_session(m_host)
			{
				m_glue.session = &m_session;
				if (const char* noRumble = LookupEnv4Glory("NO_RUMBLE"))
				{
					const bool optIn = (std::strcmp(noRumble, "0") == 0 ||
					                    std::strcmp(noRumble, "false") == 0 ||
					                    std::strcmp(noRumble, "off") == 0);
					m_rumbleDisabled = !optIn;
				}
				if (const char* trigFix = LookupEnv4Glory("GC_TRIGGER_FIX"))
				{
					const bool req = (trigFix[0] != '0' && std::strcmp(trigFix, "false") != 0 && std::strcmp(trigFix, "off") != 0);
					m_session.set_gc_trigger_fix_requested(req);
				}
				const auto gcPol = m_session.active_gc_trigger_fix_policy();
				Rollback::SetLocalGcTriggerFixPolicy(gcPol.effective_enabled, gcPol.threshold);
			}

			void OnTitleLoaded() override
			{
				m_armed.store(false, std::memory_order_release);
				m_host.release_code_cave_pools();
				m_glue.Reset();
				m_glue.session = &m_session;
				UnregisterAdapterMenuHooks();
				m_mmSock.Close();
				m_portRes.Release();
				m_pendingModalActions.Clear();
				m_overlayStatusStore.Reset();
				m_frameTickCount = 0u;
				m_queueSubmittedForSearch = false;
				m_ipcAutoStartRoomHost = false;
				m_roomCreatedAtMs = 0u;
				m_lastRoomStartTryMs = 0u;
				m_lastArmedLaunchMatchId = 0u;
				m_lastFlushedReplaySize = 0u;
				m_lastFlushedReplayHash = 0u;
				m_lastRecordedReplayFrame = -1;
				m_savedCssPick = {};
				m_hasSavedCssPick = false;
				m_pendingSaveCssPick = false;
				m_seededCssSlot = false;
				{
					std::lock_guard lk(m_modalMtx);
					m_recentDirectCodes.clear();
					m_modalKind = InGameModalKind::None;
					m_modalInputBuf[0] = '\0';
					m_modalError.clear();
					m_activeDirectCode.clear();
					m_directAutoCreatePending = false;
					m_searchStartMs = 0u;
					m_lastStatusWriteFrame = 0u;
					m_lastStatusSignature.clear();
					m_lastIpcRequestId.clear();
					m_lastIpcRequestResult.clear();
					m_lastIpcRequestMessage.clear();
				}
				{
					std::lock_guard lk(m_saveRestoreMtx);
					m_pendingSaveRestores.clear();
				}

				if (CafeSystem::GetForegroundTitleId() != smash4_online::kSmash4UsaTitleId ||
				    CafeSystem::GetRPXHashUpdated() != smash4_online::kSmash4UsaV304RpxHash)
				{
					return;
				}
				if (!m_host.allocate_code_cave_pools())
				{
					return;
				}
				const auto validation = smash4_online::adapters::validate_host_adapter_contract(m_host);
				if (!validation.ok)
				{
					cemuLog_log(LogType::Force, "[ForGlory] Host adapter contract check failed ({} error(s))", validation.errors.size());
					for (const auto& e : validation.errors)
						cemuLog_log(LogType::Force, "[ForGlory]   - {}", e);
					m_host.release_code_cave_pools();
					return;
				}
				m_host.reset_scratch();

				const auto gcPol = m_session.active_gc_trigger_fix_policy();
				Rollback::SetLocalGcTriggerFixPolicy(gcPol.effective_enabled, gcPol.threshold);
				Rollback::SetTransportAdapter(&m_transport);
				RollbackGameOpt::OnRollbackArmed();
				m_session.set_replay_recording_enabled(true);
				const bool armedNow = m_session.on_title_loaded();
				m_armed.store(armedNow, std::memory_order_release);
				if (!armedNow)
				{
					m_host.release_code_cave_pools();
					return;
				}

				LoadUserConfigAndConfigureMatchmaking();
				InstallAdapterMenuHooks();

				const bool bootToOnline = ParseEnvBool4Glory("BOOT_TO_ONLINE", false);
				if (bootToOnline)
				{
					m_glue.bootToOnlinePending.store(true, std::memory_order_release);
					cemuLog_log(LogType::Force, "[ForGlory] Boot-to-Online armed (FORGLORY_BOOT_TO_ONLINE=1)");
				}

				// Consume any pre-seeded launcher join-room.json before BootSequenceScene runs
				// so cold-boot launches automatically skip Title/Online Menu straight into CSS!
				PollJoinRoomIpc();
				UpdateOverlayStatusSnapshot();
				WriteGameStatusJson(true);

				cemuLog_log(LogType::Force,
					"[ForGlory] Mounted shared libs/smash4_online (armed={}, hooks={}/{}, resimOpt={}, mm={}:{}, manifest={}..., gcTriggerFix={})",
					m_armed ? 1 : 0,
					m_session.last_hook_report().installed,
					m_session.last_hook_report().total_specs,
					RollbackGameOpt::GetActiveOptLevel(),
					m_mmHost, m_mmPort,
					FormatHexSha256(m_host.active_manifest_sha256()).substr(0, 8),
					gcPol.effective_enabled ? 1 : 0);
			}

			void OnFrameBoundary(int32_t& coreIndex) override
			{
				if (!m_armed)
					return;

				++m_frameTickCount;

				// 0. Drain UI modal requests and sync P1 live fighter/costume picks off guest hook stacks.
				if (m_glue.closeOverlayModalsRequested.exchange(false, std::memory_order_acq_rel))
				{
					std::lock_guard lk(m_modalMtx);
					m_modalKind = InGameModalKind::None;
					m_modalError.clear();
					m_directAutoCreatePending = false;
					m_searchStartMs = 0u;
				}
				if (m_glue.openDirectModalRequested.exchange(false, std::memory_order_acq_rel))
				{
					OpenInGameModal(InGameModalKind::DirectCode);
				}
				if (m_glue.openRoomModalRequested.exchange(false, std::memory_order_acq_rel))
				{
					if (m_session.matchmaking().state() != smash4_online::MatchmakingState::kInRoom)
						OpenInGameModal(InGameModalKind::RoomCode);
				}
				ProcessPendingModalActions();
				if (m_glue.livePickDirty.exchange(false, std::memory_order_acq_rel))
				{
					const uint8_t fid = m_glue.livePickedFighterId.load(std::memory_order_acquire);
					const uint8_t cid = m_glue.livePickedCostumeId.load(std::memory_order_acquire);
					if (fid != 0xFFu)
					{
						auto setup = m_session.active_match_setup();
						setup.players[0].fighter_id = fid;
						setup.players[0].costume_id = cid;
						m_session.set_active_match_setup(setup);
						QueueCssPickSave(fid, cid);
					}
				}

				// 1. Poll <online_dir>/join-room.json (and legacy room-request.json) atomically every ~15 frames.
				if ((m_frameTickCount % kIpcPollIntervalFrames) == 1u)
					PollJoinRoomIpc();

				// 2. Process menu-triggered queue requests and phase transitions into MatchmakingClient.
				DriveMatchmakingStateMachine();

				// 3. Pump non-blocking UDP SM4M matchmaking socket (outbound + inbound).
				PumpMatchmakingSocket();

				// 3b. Keep pre-match WiiuNet transport alive while loading BattleScene before Frame-0 engage.
				if (m_transport.IsConnected() && !Rollback::IsSessionRunning())
					m_transport.PollNetwork();

				// 4. Advance shared libs/smash4_online OnlineSession (MatchFound handover, OnSimStart engage, etc.).
				m_session.on_frame(coreIndex);

				// 5. Flush any outbound heartbeats/packets queued inside OnlineSession::on_frame().
				DrainOutboundMmDatagrams();

				// 6. Capture settled pre-CSS BaseSnapshot cleanly off guest fiber stacks (after CSS layout builds).
				if (m_glue.pendingBaseCapture.load(std::memory_order_acquire))
				{
					const uint64_t bootNow = Rollback::GetBootSwapCount();
					const uint64_t cssEntered = m_glue.cssEnteredBootFrame.load(std::memory_order_acquire);
					const bool layoutReady = m_glue.cssLayoutBuilt.load(std::memory_order_acquire);
					const bool settled = layoutReady ? (bootNow >= cssEntered + 15u) : (bootNow >= cssEntered + 90u);
					if (settled && m_glue.pendingBaseCapture.exchange(false, std::memory_order_acq_rel))
					{
						if (!Rollback::HasBaseSnapshot())
						{
							if (Rollback::CaptureBaseSnapshot(coreIndex))
								cemuLog_log(LogType::Force, "[ForGlory] Captured settled BaseSnapshot at bootFrame={} (layoutReady={})",
									bootNow, layoutReady ? 1 : 0);
						}
					}
				}

				// 6b. Seed remembered fighter/costume into local CSS slot on first Online CSS visit.
				SeedSavedCssPickIfNeeded();

				// 7. When MatchFound completed handover + transport connect, arm guest MeleeScene launch.
				CheckArmGuestMatchLaunch();

				// 8. Forward confirmed frames into ReplayRecorder & SpectateUploader, then flush completed .sm4rep v2.
				DrainConfirmedReplayFrames();
				FlushCompletedReplayIfNeeded();

				// 9. Flush pending css-picks.json atomically off guest PPC hook stacks.
				FlushPendingCssPickIfNeeded();

				// 10. Refresh render-thread-safe overlay status snapshot and keep game-status.json fresh.
				UpdateOverlayStatusSnapshot();
				if (m_frameTickCount == 1u || (m_frameTickCount % kGameStatusHeartbeatFrames) == 0u ||
				    (m_frameTickCount % 15u) == 0u)
				{
					WriteGameStatusJson((m_frameTickCount % kGameStatusHeartbeatFrames) == 0u);
				}
			}

			void Shutdown() override
			{
				const bool wasArmed = m_armed.exchange(false, std::memory_order_acq_rel);
				UnregisterAdapterMenuHooks();
				if (wasArmed)
				{
					DrainConfirmedReplayFrames();
					FlushPendingCssPickIfNeeded();
					m_session.shutdown();
					FlushCompletedReplayIfNeeded();
				}
				m_pendingModalActions.Clear();
				m_overlayStatusStore.Reset();
				{
					std::lock_guard lk(m_saveRestoreMtx);
					m_pendingSaveRestores.clear();
				}
				m_lastRecordedReplayFrame = -1;
				m_seededCssSlot = false;
				m_mmSock.Close();
				m_portRes.Release();
				m_host.release_code_cave_pools();
				m_glue.Reset();
				Rollback::SetTransportAdapter(nullptr);
				m_transport.Shutdown();
			}

			// Keep OnlinePlugin::g_active armed at title load (matching Smash4Session contract),
			// while strictly gating rollback eligibility to kLaunchingMatch / kInMatch.
			bool IsGameplayRollbackEnabled() const override { return m_armed; }
			bool IsGameplayRollbackEligible() const override { return m_armed && m_session.is_gameplay_rollback_eligible(); }
			bool IsMatchActiveForSlot(uint8_t slotBit) const override { return m_armed && m_session.is_match_active_for_slot(slotBit); }
			uint8_t GetGcSlotMask() const override { return m_armed ? m_session.gc_slot_mask() : 0u; }

			bool GetDeterministicCalendarTicks(uint64_t& ticksOut) const noexcept override
			{
				return m_armed && m_session.get_deterministic_calendar_ticks(ticksOut);
			}
			uint32_t ComputeGameplayChecksum(int32_t simFrame) override
			{
				return m_armed ? m_session.compute_gameplay_checksum(simFrame) : 0u;
			}
			std::string DescribeGameplayState() const override
			{
				return m_armed ? m_session.describe_gameplay_state() : std::string{};
			}
			std::string LookupGameplayChecksumTrace(int32_t simFrame) const override
			{
				return m_armed ? m_session.lookup_gameplay_checksum_trace(simFrame) : std::string{};
			}
			void ReseedMatchPrngNow() override
			{
				if (m_armed)
					m_session.reseed_match_prng_now();
			}
			void RequestReturnToCss() override
			{
				if (m_armed)
					m_session.request_return_to_css();
			}

			void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
			                            const Rollback::PadInput inputs[4],
			                            const GameCube::PadStatus gcInputs[4],
			                            uint32_t checksum) override
			{
				if (!m_armed)
					return;
				std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> slots{};
				uint8_t numPlayers = 0u;
				for (uint8_t s = 0u; s < 4u; ++s)
				{
					const bool active = ((activeSlotMask & (1u << s)) != 0u);
					if (!active)
						continue;
					numPlayers = static_cast<uint8_t>(s + 1u);
					slots[s].input_flags = smash4_online::kReplayInputFlagConnected;
					if ((gcSlotMask & (1u << s)) != 0u)
					{
						slots[s].pad = GcPadToSmash4Pad(gcInputs[s]);
					}
					else
					{
						const auto blob = Rollback::PackPadInputToWiiuNetBlob(
							inputs[s], Rollback::WiiuNetWireMode::Smash4CrossplayHpad, false);
						std::memcpy(&slots[s].pad, blob.data.data(), sizeof(slots[s].pad));
					}
				}
				const uint64_t syncHash = Rollback::GetCachedMatchRamHash();
				m_session.on_confirmed_frame(static_cast<int32_t>(frame), slots, syncHash, checksum, true,
					std::max<uint8_t>(2u, numPlayers));
			}

			uint32_t GetSyntheticPrincipalId() const override { return m_session.user_identity().synthetic_principal_id(); }
			std::string GetSyntheticAccountId() const override { return m_session.user_identity().synthetic_account_id(); }

			OnlinePlugin::LocalPadSource GetActiveLocalPadSource() const override
			{
				switch (m_host.active_local_pad_source())
				{
				case smash4_online::LocalPadSource::kGameCube: return OnlinePlugin::LocalPadSource::GameCube;
				case smash4_online::LocalPadSource::kKpad: return OnlinePlugin::LocalPadSource::Kpad;
				case smash4_online::LocalPadSource::kVpad:
				default: return OnlinePlugin::LocalPadSource::Vpad;
				}
			}
			uint32_t GetActiveLocalGcPort() const override { return m_host.active_local_gc_port(); }

			bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
			                     float& lx, float& ly, float& rx, float& ry) override
			{
				if (!m_armed)
					return false;
				if (HasOpenInGameModal())
				{
					constexpr uint32_t kVpadBtnB = 0x4000u;
					if (channel == 0 && (trig & kVpadBtnB) != 0u)
						CloseInGameModal();
					hold = trig = release = 0u;
					lx = ly = rx = ry = 0.0f;
					return true;
				}
				if (channel == 0 && HandleDirectOrSearchCssInput((trig & 0x0008u) != 0u, (trig & 0x00C0u) != 0u))
				{
					hold &= ~0x00C8u;
					trig &= ~0x00C8u;
					release &= ~0x00C8u;
					return true;
				}
				return m_session.filter_vpad_input(channel, hold, trig, release, lx, ly, rx, ry);
			}
			bool FilterKpadInput(int channel, uint8_t devType, uint32_t& hold, uint32_t& trig, uint32_t& release,
			                     float& lx, float& ly, float& rx, float& ry) override
			{
				if (!m_armed)
					return false;
				const bool isProOrClassic = (devType >= 2u);
				const uint32_t btnB = isProOrClassic ? 0x0040u : 0x0400u;
				const uint32_t btnPlus = isProOrClassic ? 0x0400u : 0x0010u;
				const uint32_t btnZ = isProOrClassic ? 0x0084u : 0x2000u;
				if (HasOpenInGameModal())
				{
					if (channel == 0 && (trig & btnB) != 0u)
						CloseInGameModal();
					hold = trig = release = 0u;
					lx = ly = rx = ry = 0.0f;
					return true;
				}
				if (channel == 0 && HandleDirectOrSearchCssInput((trig & btnPlus) != 0u, (trig & btnZ) != 0u))
				{
					hold &= ~(btnPlus | btnZ);
					trig &= ~(btnPlus | btnZ);
					release &= ~(btnPlus | btnZ);
					return true;
				}
				return m_session.filter_kpad_input(channel, devType, hold, trig, release, lx, ly, rx, ry);
			}
			void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports) override
			{
				if (!m_armed)
					return;
				if (HasOpenInGameModal())
				{
					const uint32_t localPort = m_host.active_local_gc_port();
					if (localPort < 4u && ports[localPort].IsConnected())
					{
						const bool bNow = (ports[localPort].buttons & GameCube::BTN_B) != 0u;
						if (bNow && !m_prevGcModalB)
							CloseInGameModal();
						m_prevGcModalB = bNow;
					}
					for (auto& p : ports)
					{
						if (!p.IsConnected())
							continue;
						p.buttons = 0u;
						p.stickX = 128u;
						p.stickY = 128u;
						p.cStickX = 128u;
						p.cStickY = 128u;
						p.triggerL = 0u;
						p.triggerR = 0u;
					}
					return;
				}
				m_prevGcModalB = false;

				const uint32_t localPort = m_host.active_local_gc_port();
				if (localPort < 4u && ports[localPort].IsConnected())
				{
					const bool startNow = (ports[localPort].buttons & GameCube::BTN_START) != 0u;
					const bool zNow = (ports[localPort].buttons & GameCube::BTN_Z) != 0u;
					const bool startEdge = startNow && !m_prevGcStart;
					const bool zEdge = zNow && !m_prevGcZ;
					m_prevGcStart = startNow;
					m_prevGcZ = zNow;
					if (HandleDirectOrSearchCssInput(startEdge, zEdge))
					{
						ports[localPort].buttons = static_cast<uint16_t>(
							ports[localPort].buttons & ~(GameCube::BTN_START | GameCube::BTN_Z));
					}
				}

				std::array<wiiunet::smash4::Smash4Pad, 4> s4{};
				for (size_t i = 0; i < 4u; ++i)
				{
					s4[i].buttons = static_cast<uint16_t>(ports[i].buttons & GameCube::BTN_MASK);
					s4[i].tl = ClampRetailTriggerByte(ports[i].triggerL);
					s4[i].tr = ClampRetailTriggerByte(ports[i].triggerR);
				}
				const auto origS4 = s4;
				m_session.filter_gc_adapter_ports(s4);
				for (size_t i = 0; i < 4u; ++i)
				{
					if (!ports[i].IsConnected())
						continue;
					ports[i].buttons = static_cast<uint16_t>((ports[i].buttons & ~GameCube::BTN_MASK) | (s4[i].buttons & GameCube::BTN_MASK));
					if (s4[i].tl != origS4[i].tl)
						ports[i].triggerL = static_cast<uint8_t>(std::min(255, static_cast<int>(s4[i].tl) + wiiunet::smash4::kTriggerDeadzone));
					if (s4[i].tr != origS4[i].tr)
						ports[i].triggerR = static_cast<uint8_t>(std::min(255, static_cast<int>(s4[i].tr) + wiiunet::smash4::kTriggerDeadzone));
				}
			}

			bool IsOverlayActive(bool padView) const override
			{
				if (!m_armed || padView)
					return false;
				return m_session.is_overlay_active(padView) || HasOpenInGameModal() || WantsStatusStripOverlay();
			}
			bool WantsOverlayRender(bool padView) const override
			{
				if (!m_armed || padView)
					return false;
				return m_session.wants_overlay_render(padView) || HasOpenInGameModal() || WantsStatusStripOverlay();
			}

			void PrepareOverlay(bool padView, float presentX, float presentY,
			                    float presentW, float presentH,
			                    float windowW, float windowH) override
			{
				if (!m_armed || padView)
					return;
				m_lastViewport.is_gamepad_view = padView;
				m_lastViewport.present_x = presentX;
				m_lastViewport.present_y = presentY;
				m_lastViewport.present_w = presentW;
				m_lastViewport.present_h = presentH;
				m_lastViewport.window_w = windowW;
				m_lastViewport.window_h = windowH;
				m_lastViewport.font_scale = 1.0f;
				m_session.prepare_overlay(m_lastViewport);
			}

			void RenderOverlay(float windowWidth, float windowHeight, float fontSize) override
			{
				if (!m_armed.load(std::memory_order_acquire))
					return;

				const float reqFontSize = (fontSize > 1.0f) ? fontSize : 15.0f;
				ImFont* precachedFont = ImGui_GetFont(reqFontSize);
				ImFont* activeFont = precachedFont ? precachedFont : ImGui::GetFont();
				if (!activeFont)
					return;
				const bool pushedFont = (precachedFont != nullptr);
				if (pushedFont)
					ImGui::PushFont(precachedFont);

				auto vp = m_lastViewport;
				if (vp.present_w <= 0.0f || vp.present_h <= 0.0f)
				{
					vp.window_w = windowWidth;
					vp.window_h = windowHeight;
					vp.present_w = windowWidth;
					vp.present_h = windowHeight;
				}
				ImDrawList* bg = ImGui::GetBackgroundDrawList();
				ImDrawList* fg = ImGui::GetForegroundDrawList();
				m_session.render_overlay(vp, bg, fg);

				if (fg && m_session.ranked_sss().is_active())
				{
					const auto layout = smash4_online::stage_strike::compute_ranked_sss_card_layout(
						vp.present_x, vp.present_y, vp.present_w, vp.present_h);
					const float u = std::max(0.5f, vp.present_h / 1080.0f);
					const float pad = std::ceil(12.0f * u);
					if (void* lt = m_session.ranked_sss().left_card_texture())
					{
						fg->AddImage(reinterpret_cast<ImTextureID>(lt),
							ImVec2(layout.left_p1.card.x - pad, layout.left_p1.card.y - pad),
							ImVec2(layout.left_p1.card.x + layout.left_p1.card.w + pad,
							       layout.left_p1.card.y + layout.left_p1.card.h + pad));
					}
					if (void* rt = m_session.ranked_sss().right_card_texture())
					{
						fg->AddImage(reinterpret_cast<ImTextureID>(rt),
							ImVec2(layout.right_p2.card.x - pad, layout.right_p2.card.y - pad),
							ImVec2(layout.right_p2.card.x + layout.right_p2.card.w + pad,
							       layout.right_p2.card.y + layout.right_p2.card.h + pad));
					}
				}

				RenderOnlineStatusStrip(vp, fg, activeFont);
				RenderInGameModal(vp, fg);

				if (pushedFont)
					ImGui::PopFont();
			}

			void ReleaseOverlayGpuResources() override
			{
				if (m_armed)
					m_session.release_overlay_gpu_resources();
			}

			void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len) override
			{
				if (m_armed)
					m_session.save_unlock().capture_disk_baseline_range(filePos, data, len);
			}

			void OnSaveDataWriteBegin(const void* token, uint64_t filePos, uint8_t* data, size_t len) override
			{
				if (!m_armed || !token || !data || len == 0u)
					return;
				using namespace smash4_online::plugins::save_layout;
				if (filePos >= kSystemDataSize)
					return;

				// Snapshot ONLY the overlapping slices of the 9 unlock-protected spans PLUS the mod-ruleset
				// span (0x001074..0x00109C, covering item/random-stage switches and 0x001098 bit 29) so
				// disk sanitization never clobbers live 4xM switches in RAM and partial writes never leak to disk.
				const uint64_t clampedLen = std::min<uint64_t>(len, kSystemDataSize - filePos);
				const uint64_t writeEnd = filePos + clampedLen;
				PendingSaveRestore restore{ data, {} };
				auto snapshotSpan = [&](uint32_t spanStart, uint32_t spanEnd) {
					const uint64_t lo = std::max<uint64_t>(filePos, spanStart);
					const uint64_t hi = std::min<uint64_t>(writeEnd, spanEnd);
					if (lo >= hi)
						return;
					const size_t dstOff = static_cast<size_t>(lo - filePos);
					const size_t n = static_cast<size_t>(hi - lo);
					restore.spans.emplace_back(dstOff, std::vector<uint8_t>(data + dstOff, data + dstOff + n));
				};
				for (const auto& span : kUnlockProtectedSpans)
					snapshotSpan(span.start, span.end);
				snapshotSpan(kModRulesetProtectedSpan.start, kOptionsNoticeFlagsOff + 4u);
				if (restore.spans.empty())
					return;

				if (m_session.save_unlock().sanitize_disk_write_range(filePos, data, len))
				{
					std::lock_guard lk(m_saveRestoreMtx);
					m_pendingSaveRestores[token] = std::move(restore);
				}
			}

			void OnSaveDataWriteEnd(const void* token) override
			{
				PendingSaveRestore restore{};
				{
					std::lock_guard lk(m_saveRestoreMtx);
					const auto it = m_pendingSaveRestores.find(token);
					if (it == m_pendingSaveRestores.end())
						return;
					restore = std::move(it->second);
					m_pendingSaveRestores.erase(it);
				}
				for (const auto& [off, bytes] : restore.spans)
					std::memcpy(restore.guestPtr + off, bytes.data(), bytes.size());
			}

			bool UseRetailHpadClamp() const override { return m_armed; }
			bool ShouldStripOnlineStartButton() const override { return m_armed && m_host.strip_online_start(); }
			bool SuppressVpadInGcMode() const override { return m_armed && m_session.is_gameplay_rollback_eligible(); }
			bool IsRumbleDisabled() const override { return m_rumbleDisabled; }
			bool ShouldSuppressEmptySdDuringBoot() const override
			{
				return m_armed && m_session.save_unlock().should_suppress_empty_sd_during_boot();
			}

			OnlinePlugin::HarnessResult HandleHarnessCommand(const std::string& cmd, const picojson::object& args,
			                                                 picojson::object& res, std::string& errOut) override
			{
				if (cmd == "online_status" || cmd == "forglory_status")
				{
					FillForGloryStatusObject(res);
					return OnlinePlugin::HarnessResult::Ok;
				}
				if (cmd == "forglory_set_ranked_visibility")
				{
					auto it = args.find("mode");
					if (it == args.end() || !it->second.is<std::string>())
					{
						errOut = "missing string field 'mode' (full|name_only|blind)";
						return OnlinePlugin::HarnessResult::Error;
					}
					const auto parsed = smash4_online::stage_strike::parse_ranked_opponent_visibility(it->second.get<std::string>());
					m_session.set_ranked_opponent_visibility(parsed);
					res["mode"] = picojson::value(smash4_online::stage_strike::ranked_opponent_visibility_name(parsed));
					res["label"] = picojson::value(smash4_online::stage_strike::ranked_opponent_visibility_label(parsed));
					return OnlinePlugin::HarnessResult::Ok;
				}
				if (cmd == "forglory_cycle_ranked_visibility")
				{
					const auto next = m_session.cycle_ranked_opponent_visibility(1);
					res["mode"] = picojson::value(smash4_online::stage_strike::ranked_opponent_visibility_name(next));
					res["label"] = picojson::value(smash4_online::stage_strike::ranked_opponent_visibility_label(next));
					return OnlinePlugin::HarnessResult::Ok;
				}
				if (cmd.rfind("forglory_", 0) != 0 && cmd != "status" && cmd != "return_to_css" &&
				    cmd != "replay_status" && cmd != "spectate_status")
					return OnlinePlugin::HarnessResult::Unhandled;
				const std::string trimmedCmd = (cmd.rfind("forglory_", 0) == 0) ? cmd.substr(9u) : cmd;
				const std::string argsJson = picojson::value(args).serialize();
				std::string outJson;
				if (!m_session.handle_harness_command(trimmedCmd, argsJson, outJson, errOut))
					return OnlinePlugin::HarnessResult::Error;
				picojson::value parsed;
				if (picojson::parse(parsed, outJson).empty() && parsed.is<picojson::object>())
					res = parsed.get<picojson::object>();
				if (trimmedCmd == "status")
					FillForGloryStatusObject(res);
				return OnlinePlugin::HarnessResult::Ok;
			}

		private:
			void FillForGloryStatusObject(picojson::object& out)
			{
				const auto id = m_session.user_identity();
				const auto& mm = m_session.matchmaking();
				const auto gcPol = m_session.active_gc_trigger_fix_policy();
				const bool paired = mm.has_match_assignment() || m_session.has_active_handover_plan() || m_transport.IsConnected();
				const bool onlineActive = m_session.is_online_engaged() || m_glue.onlineIntentActive.load(std::memory_order_acquire) ||
				                          m_session.phase() == smash4_online::SessionPhase::kOnlineMenu || paired;

				out["plugin"] = picojson::value("4glory");
				out["armed"] = picojson::value(m_armed);
				out["phase"] = picojson::value(smash4_online::session_phase_name(m_session.phase()));
				out["scene"] = picojson::value(m_session.current_scene());
				out["online"] = picojson::value(onlineActive);
				out["hooks_installed"] = picojson::value(static_cast<double>(m_session.last_hook_report().installed));
				out["salty_resets"] = picojson::value(static_cast<double>(m_session.salty_runback_reset_count()));
				out["disconnect_popups"] = picojson::value(static_cast<double>(m_session.disconnect_popup_count()));
				out["in_practice_queue"] = picojson::value(m_session.in_practice_queue());
				out["ranked_desync_cancelled"] = picojson::value(m_session.is_ranked_desync_cancelled());
				out["rollback_opt_level"] = picojson::value(static_cast<double>(RollbackGameOpt::GetActiveOptLevel()));
				out["mm_host"] = picojson::value(m_mmHost);
				out["mm_port"] = picojson::value(static_cast<double>(m_mmPort));
				out["mm_state"] = picojson::value(smash4_online::matchmaking_state_name(mm.state()));
				out["mm_packets_sent"] = picojson::value(static_cast<double>(m_mmSock.TxCount()));
				out["mm_packets_received"] = picojson::value(static_cast<double>(m_mmSock.RxCount()));
				out["room_code"] = picojson::value(mm.room_code());
				out["paired"] = picojson::value(paired);
				out["transport_connected"] = picojson::value(m_transport.IsConnected());
				out["manifest_sha256"] = picojson::value(FormatHexSha256(m_host.active_manifest_sha256()));
				out["non_vanilla_mod"] = picojson::value(m_host.is_non_vanilla_mod_active());
				out["gc_trigger_fix_effective"] = picojson::value(gcPol.effective_enabled);
				out["ranked_opponent_visibility"] = picojson::value(
					smash4_online::stage_strike::ranked_opponent_visibility_name(m_session.ranked_opponent_visibility()));
				out["save_unlock_applied"] = picojson::value(m_session.save_unlock().has_unlock_overlay_applied());
				out["save_disk_baseline"] = picojson::value(m_session.save_unlock().has_disk_baseline());
				out["save_live_patches"] = picojson::value(static_cast<double>(m_session.save_unlock().live_patch_count()));
				out["save_in_boot_phase"] = picojson::value(m_session.save_unlock().in_boot_phase());
				out["saved_css_fighter"] = picojson::value(static_cast<double>(m_savedCssPick.fighter_id));
				out["saved_css_costume"] = picojson::value(static_cast<double>(m_savedCssPick.costume_id));
				size_t recentCount = 0u;
				{
					std::lock_guard lk(m_modalMtx);
					recentCount = m_recentDirectCodes.size();
				}
				out["recent_direct_codes_count"] = picojson::value(static_cast<double>(recentCount));
				out["logged_in"] = picojson::value(id.present);
				out["uid"] = picojson::value(id.uid_str);
				out["display_name"] = picojson::value(id.display_name);
				out["connect_code"] = picojson::value(id.connect_code);
				out["online_dir"] = picojson::value(m_host.online_dir().generic_string());
				out["replay_dir"] = picojson::value(m_host.replay_dir().generic_string());
				out["last_replay_path"] = picojson::value(m_lastFlushedReplayPath);
				out["conn"] = picojson::value(m_mmSock.IsOpen() ? "online" : "idle");
			}

			void LoadUserConfigAndConfigureMatchmaking()
			{
				const std::filesystem::path onlineDir = m_host.online_dir();
				UserJsonEndpoints ep{};
				ParseUserJsonEndpoints(onlineDir / "user.json", ep);

				m_mmHost = !ep.mmHost.empty() ? ep.mmHost : std::string(kDefaultMmHost);
				m_mmPort = (ep.mmPort != 0u) ? ep.mmPort : kDefaultMmPort;
				m_relayHost = ep.relayHost;
				m_relayPort = ep.relayPort;
				m_region = ep.region;

				if (const char* mmEnv = LookupEnv4Glory("MM_SERVER"))
				{
					std::string h;
					uint16_t p = kDefaultMmPort;
					if (ParseHostPort(mmEnv, h, p, kDefaultMmPort))
					{
						m_mmHost = h;
						m_mmPort = p;
					}
				}
				if (const char* regEnv = LookupEnv4Glory("REGION"))
					m_region = TrimAscii(regEnv);
				if (m_region.empty())
				{
					const bool isLoopback = (m_mmHost == "127.0.0.1" || m_mmHost == "::1" || m_mmHost == "localhost");
					m_region = isLoopback ? "local" : "us-east";
				}
				if (const char* relaysEnv = LookupEnv4Glory("RELAYS"))
				{
					std::string_view sv(relaysEnv);
					const size_t eq = sv.find('=');
					const size_t comma = sv.find(',');
					std::string_view part = (comma == std::string_view::npos) ? sv : sv.substr(0u, comma);
					if (eq != std::string_view::npos && eq < part.size())
						part = part.substr(eq + 1u);
					std::string rh;
					uint16_t rp = 0u;
					if (ParseHostPort(part, rh, rp, 0u) && rp != 0u)
					{
						m_relayHost = rh;
						m_relayPort = rp;
					}
				}

				m_maxPingMs = 120u;
				const char* pingEnv = LookupEnv4Glory("MAX_PING");
				if (!pingEnv || !pingEnv[0])
					pingEnv = LookupEnv4Glory("MAX_PING_MS");
				if (pingEnv && pingEnv[0])
				{
					const unsigned long v = std::strtoul(pingEnv, nullptr, 10);
					if (v >= 10ul && v <= 2000ul)
						m_maxPingMs = static_cast<uint16_t>(v);
				}
				m_relayOnly = ParseEnvBool4Glory("RELAY_ONLY", false);

				const auto id = m_session.user_identity();
				m_clientId = GenerateUniqueClientId(id.uid_str, id.effective_player_tag());

				{
					const std::string uid = id.uid_str;
					smash4_online::persistence::SavedCssPick loadedPick{};
					if (smash4_online::persistence::load_css_pick(onlineDir, uid, loadedPick) && loadedPick.fighter_id != 0xFFu)
					{
						m_savedCssPick = loadedPick;
						m_hasSavedCssPick = true;
						auto setup = m_session.active_match_setup();
						if (setup.players[0].fighter_id == 0xFFu)
						{
							setup.players[0].fighter_id = loadedPick.fighter_id;
							setup.players[0].costume_id = loadedPick.costume_id;
							m_session.set_active_match_setup(setup);
						}
						cemuLog_log(LogType::Force, "[ForGlory] Loaded css-picks.json (uid='{}', fighter={}, costume={})",
							smash4_online::persistence::sanitize_uid(uid),
							static_cast<unsigned>(loadedPick.fighter_id),
							static_cast<unsigned>(loadedPick.costume_id));
					}
					{
						auto loadedCodes = smash4_online::persistence::load_direct_codes(onlineDir, uid);
						std::lock_guard lk(m_modalMtx);
						m_recentDirectCodes = std::move(loadedCodes);
					}
					if (!ep.rankedOpponentVisibility.empty() && LookupEnv4Glory("RANKED_OPPONENT_VISIBILITY") == nullptr)
					{
						m_session.set_ranked_opponent_visibility(
							smash4_online::stage_strike::parse_ranked_opponent_visibility(ep.rankedOpponentVisibility));
					}
				}

				{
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
						LaunchSettings::GetInputDelay());
					m_transport.ConfigureDelayPolicy(delayPol);
					cemuLog_log(LogType::Force,
						"[ForGlory] Input delay policy configured (mode={}, profile={}, fixed={}f, initial={}f)",
						DelayModeName(delayPol.mode), AutoDelayProfileName(delayPol.profile),
						delayPol.fixedFrames, m_transport.InputDelay());
				}

				(void)m_mmSock.ConfigureEndpoint(m_mmHost, m_mmPort);
				(void)m_mmSock.EnsureOpen();
				ApplyMatchmakingClientConfig();
			}

			void ApplyMatchmakingClientConfig()
			{
				const auto id = m_session.user_identity();
				smash4_online::MatchmakingClientConfig cfg = m_session.matchmaking().config();
				cfg.client_id = m_clientId ? m_clientId : 1ull;
				cfg.region = m_region.empty() ? "us-east" : m_region;
				if (const char* tagEnv = LookupEnv4Glory("PLAYER_TAG"); tagEnv && tagEnv[0])
					cfg.player_tag = TrimAscii(tagEnv);
				else
					cfg.player_tag = id.effective_player_tag();
				cfg.max_ping_ms = m_maxPingMs;
				cfg.measured_rtt_ms = 12u;
				cfg.queue_timeout_ms = 0ull; // No artificial search timeout; heartbeat until paired or user cancels.
				cfg.relay_only = m_relayOnly;
				cfg.gameplay_only = true;
				cfg.netcode_version = smash4_online::kCurrentNetcodeVersion;
				cfg.identity = id;
				cfg.local_ipv4_be = m_relayOnly ? 0u : m_mmSock.LocalIpv4Be();
				cfg.local_port = m_relayOnly ? 0u : m_portRes.EnsureReserved();
				m_session.matchmaking().configure(cfg);
			}

			void InstallAdapterMenuHooks()
			{
				m_glue.hasSceneReqSetName = PoyoBridge::VerifyGuestSig4(kVaSceneRequestSetName, kSigSceneRequestSetName);
				m_glue.hasPopScene = PoyoBridge::VerifyGuestSig4(kVaSceneManagerPopScene, kSigSceneManagerPopScene);
				m_glue.hasStateMachineRequestState = PoyoBridge::VerifyGuestSig4(kVaStateMachineRequestState, kSigStateMachineRequestState);
				m_glue.hasMenuViewSetActive = PoyoBridge::VerifyGuestSig4(kVaMenuViewSetActive, kSigMenuViewSetActive);
				m_glue.hasMenuChangeView = PoyoBridge::VerifyGuestSig4(kVaMenuChangeView, kSigMenuChangeView);
				m_glue.hasMenuLayoutGetSelectedSlot = PoyoBridge::VerifyGuestSig4(kVaMenuLayoutGetSelectedSlot, kSigMenuLayoutGetSelectedSlot);
				m_glue.hasLumenSetTextUtf16 = PoyoBridge::VerifyGuestSig4(
					smash4_online::plugins::css_v304::kVaLumenSetTextUtf16, kSigLumenSetTextUtf16);
				m_glue.hasLumenSetTextUtf16BySlot = PoyoBridge::VerifyGuestSig4(
					kVaLumenSetTextUtf16BySlot, kSigLumenSetTextUtf16BySlot);
				m_glue.hasLumenMcSetVisible = PoyoBridge::VerifyGuestSig4(
					kVaLumenMcSetVisible, kSigLumenMcSetVisible);

				if (PoyoBridge::VerifyGuestSig4(kVaMenuButtonOpenView, kSigMenuButtonOpenView))
				{
					m_hookOpenViewInstalled = PoyoBridge::RegisterGuestHook(kVaMenuButtonOpenView, &HookMenuButtonOpenView, this, true);
				}
				if (PoyoBridge::VerifyGuestSig4(kVaMenuBtnSeqUpdate, kSigMenuBtnSeqUpdate))
				{
					m_hookMenuBtnSeqUpdateInstalled = PoyoBridge::RegisterGuestHook(kVaMenuBtnSeqUpdate, &HookMenuBtnSeqUpdate, this, true);
				}
				if (PoyoBridge::VerifyGuestSig4(kVaMenuViewUpdate, kSigMenuViewUpdate))
				{
					m_hookMenuViewUpdateInstalled = PoyoBridge::RegisterGuestHook(kVaMenuViewUpdate, &HookMenuViewUpdate, this, false);
				}
				if (m_glue.hasMenuViewSetActive)
				{
					m_hookMenuSetActiveInstalled = PoyoBridge::RegisterGuestHook(kVaMenuViewSetActive, &HookMenuSetActive, this, false);
				}
				if (PoyoBridge::VerifyGuestSig4(kVaMenuViewOnDecideSlot, kSigMenuViewOnDecideSlot))
				{
					m_hookMenuOnDecideInstalled = PoyoBridge::RegisterGuestHook(kVaMenuViewOnDecideSlot, &HookMenuViewOnDecideSlot, this, true);
				}
			}

			void UnregisterAdapterMenuHooks() noexcept
			{
				if (m_hookOpenViewInstalled)
				{
					PoyoBridge::UnregisterGuestHook(kVaMenuButtonOpenView);
					m_hookOpenViewInstalled = false;
				}
				if (m_hookMenuBtnSeqUpdateInstalled)
				{
					PoyoBridge::UnregisterGuestHook(kVaMenuBtnSeqUpdate);
					m_hookMenuBtnSeqUpdateInstalled = false;
				}
				if (m_hookMenuViewUpdateInstalled)
				{
					PoyoBridge::UnregisterGuestHook(kVaMenuViewUpdate);
					m_hookMenuViewUpdateInstalled = false;
				}
				if (m_hookMenuSetActiveInstalled)
				{
					PoyoBridge::UnregisterGuestHook(kVaMenuViewSetActive);
					m_hookMenuSetActiveInstalled = false;
				}
				if (m_hookMenuOnDecideInstalled)
				{
					PoyoBridge::UnregisterGuestHook(kVaMenuViewOnDecideSlot);
					m_hookMenuOnDecideInstalled = false;
				}
			}

			bool ShouldKeepMenuOpenInPlace(uint32_t vtable, uint32_t globalButtonId, std::string& noticeOut) noexcept
			{
				noticeOut.clear();
				if (HasOpenInGameModal())
					return true;

				if (vtable == kVtblMenuViewWifiScene)
				{
					const uint32_t deadAct = MapDeadWifiBtnIdToActionId(globalButtonId);
					if (deadAct != 0u)
					{
						const auto sv = smash4_online::online_menu_coming_soon_popup(
							smash4_online::guest_layout::kMenuViewWifiTop, deadAct);
						noticeOut.assign(sv.data(), sv.size());
						return true;
					}
					return false;
				}
				if (vtable == kVtblMenuViewWifiOtherScene && (globalButtonId == 23u || globalButtonId == 24u))
				{
					const auto mode = (globalButtonId == 24u)
						? smash4_online::MatchQueueMode::kRanked1v1
						: smash4_online::MatchQueueMode::kForGlory1v1;
					const auto pol = m_session.active_wave1_queue_gate_policy();
					if (!smash4_online::evaluate_wave1_queue_gate(mode, pol, noticeOut))
						return true;
					return false;
				}
				if (vtable == kVtblMenuViewWifiFriendSubScene && (globalButtonId == 21u || globalButtonId == 22u))
				{
					const auto mode = (globalButtonId == 21u)
						? smash4_online::MatchQueueMode::kWithFriends
						: smash4_online::MatchQueueMode::kDirect;
					const auto pol = m_session.active_wave1_queue_gate_policy();
					if (!smash4_online::evaluate_wave1_queue_gate(mode, pol, noticeOut))
						return true;
					return false;
				}
				return false;
			}

			void DisarmOnlineForLocalMenu(uint32_t viewId) noexcept
			{
				m_glue.onlineIntentActive.store(false, std::memory_order_release);
				m_glue.inRoomCssMode.store(false, std::memory_order_release);
				m_glue.pendingMenuViewExit.store(false, std::memory_order_release);
				m_glue.pendingMenuSeqToCss.store(false, std::memory_order_release);
				m_glue.transitionGuard.OnMenuOpenView(viewId);
				m_glue.returnToWifiOnNextMenuOpen.store(false, std::memory_order_release);
				m_glue.startQueueRequested.store(false, std::memory_order_release);
				m_glue.startDirectConnectRequested.store(false, std::memory_order_release);
				m_glue.cssLayoutBuilt.store(false, std::memory_order_release);
				m_glue.pendingBaseCapture.store(false, std::memory_order_release);
				m_glue.activeCssThis.store(0u, std::memory_order_release);
				m_glue.seqSceneThis.store(0u, std::memory_order_release);
				m_glue.closeOverlayModalsRequested.store(true, std::memory_order_release);
				WriteGuestU8(kVaCssAllowSoloReadyFlag, 0u);
				m_session.online_menu().set_return_to_wifi_pending(false);
				m_session.css().set_online_engaged(false);
				m_session.css().on_scene_change("MenuViewMainScene");
				m_session.room_css().set_online_engaged(false);
				m_session.room_css().set_room_session_mode(false);
				m_session.rules().set_online_engaged(false);
				m_session.rules().set_room_session_mode(false);
				(void)m_session.rules().restore_offline_app_state_if_saved();
			}

			static PoyoBridge::GuestHookAction HookMenuButtonOpenView(PoyoBridge::GuestHookContext& ctx, void* user) noexcept
			{
				auto* self = static_cast<ForGloryOnlinePluginImpl*>(user);
				if (!self)
					return PoyoBridge::GuestHookAction::RunOriginal;
				if ((self->m_glue.bootToOnlineWantWifiView.load(std::memory_order_acquire) ||
				     self->m_glue.transitionGuard.IsPendingIpcAutoEnter()) &&
				    ctx.gpr[4] == smash4_online::guest_layout::kMenuViewMain)
				{
					self->m_glue.bootToOnlineWantWifiView.store(false, std::memory_order_release);
					ctx.gpr[4] = smash4_online::guest_layout::kMenuViewWifiTop; // MenuViewWifiScene
					cemuLog_log(LogType::Force, "[ForGlory] Boot-to-Online: opening MenuViewWifiScene (viewId=2) directly");
				}
				else if ((self->m_glue.returnToWifiOnNextMenuOpen.exchange(false, std::memory_order_acq_rel) ||
				          self->m_session.online_menu().return_to_wifi_pending()) &&
				         (ctx.gpr[4] == smash4_online::guest_layout::kMenuViewMain ||
				          ctx.gpr[4] == smash4_online::guest_layout::kMenuViewSmash))
				{
					self->m_session.online_menu().set_return_to_wifi_pending(false);
					ctx.gpr[4] = smash4_online::guest_layout::kMenuViewWifiTop; // MenuViewWifiScene
					cemuLog_log(LogType::Force, "[ForGlory] Hold B return: redirecting MenuButtonSequenceScene::openView -> MenuViewWifiScene (viewId=2)");
				}

				const uint32_t viewId = ctx.gpr[4];
				self->m_glue.transitionGuard.OnMenuOpenView(viewId);
				if (viewId == smash4_online::guest_layout::kMenuViewMain)
				{
					self->DisarmOnlineForLocalMenu(viewId);
					self->m_session.on_scene_change("MenuViewMainScene");
				}
				else if (viewId == smash4_online::guest_layout::kMenuViewSmash)
				{
					self->DisarmOnlineForLocalMenu(viewId);
					self->m_session.on_scene_change("MenuViewMainScene");
				}
				else if (viewId == smash4_online::guest_layout::kMenuViewWifiTop)
				{
					self->m_session.on_scene_change("MenuViewWifiScene");
					if (self->m_glue.transitionGuard.IsPendingIpcAutoEnter())
					{
						cemuLog_log(LogType::Force,
							"[ForGlory:IPC] MenuViewWifiScene opened with pending launcher CSS request -> waiting for settled MenuBtnSeqUpdate tick before exit");
					}
				}
				else if (viewId == smash4_online::guest_layout::kMenuViewWifiFriends)
				{
					self->m_session.on_scene_change("MenuViewWifiFriendSubScene");
				}
				else if (viewId == smash4_online::guest_layout::kMenuViewWifiAnyone)
				{
					self->m_session.on_scene_change("MenuViewWifiOtherScene");
				}
				return PoyoBridge::GuestHookAction::RunOriginal;
			}

			static PoyoBridge::GuestHookAction HookMenuBtnSeqUpdate(PoyoBridge::GuestHookContext& ctx, void* user) noexcept
			{
				auto* self = static_cast<ForGloryOnlinePluginImpl*>(user);
				if (!self)
					return PoyoBridge::GuestHookAction::RunOriginal;
				const uint32_t menuBtnSeq = ctx.gpr[3];
				uint32_t liveViewId = self->m_glue.transitionGuard.ActiveMenuViewId();
				if (menuBtnSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuBtnSeq + 0x90u, 4u))
				{
					liveViewId = ReadGuestBE32(menuBtnSeq + 0x90u);
				}
				if (self->m_glue.transitionGuard.OnMenuBtnSeqUpdateTick(liveViewId))
				{
					if (menuBtnSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuBtnSeq + 168u, 4u))
					{
						self->m_glue.pendingMenuSeqToCss.store(true, std::memory_order_release);
						self->m_glue.pendingMenuViewExit.store(true, std::memory_order_release);
						WriteGuestU8(menuBtnSeq + 152u, 0u);
						WriteGuestBE16(menuBtnSeq + 160u, 0u);
						WriteGuestBE16(menuBtnSeq + 162u, 0xFFFFu);
						WriteGuestBE32(menuBtnSeq + 164u, kVaMenuBtnSeqExitState);
						cemuLog_log(LogType::Force,
							"[ForGlory] MenuButtonSequenceScene -> native exit state (0x029AD5C0) -> CSS (view={})",
							liveViewId);
						// Return early on the transition frame so MenuBtnSeqUpdate does not re-dispatch OnButtonDecide.
						return PoyoBridge::GuestHookAction::Return;
					}
				}
				return PoyoBridge::GuestHookAction::RunOriginal;
			}

			static PoyoBridge::GuestHookAction HookMenuViewUpdate(PoyoBridge::GuestHookContext& ctx, void* user) noexcept
			{
				auto* self = static_cast<ForGloryOnlinePluginImpl*>(user);
				if (!self || !self->m_glue.hasMenuViewSetActive)
					return PoyoBridge::GuestHookAction::RunOriginal;
				if (self->m_glue.pendingMenuViewExit.load(std::memory_order_acquire))
				{
					const uint32_t viewThis = ctx.gpr[3];
					if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x228u, 4u))
					{
						const uint32_t ctrl = ReadGuestBE32(viewThis + 0x228u);
						if (ctrl >= 0x10000000u && memory_isAddressRangeAccessible(ctrl + 0x20u, 4u) &&
						    ReadGuestBE32(ctrl + 0x20u) <= 3u &&
						    self->m_glue.pendingMenuViewExit.exchange(false, std::memory_order_acq_rel))
						{
							const uint32_t savedR3 = ctx.gpr[3];
							const uint32_t savedR4 = ctx.gpr[4];
							PoyoBridge::CallGuest(ctx, kVaMenuViewSetActive, viewThis, 0u);
							ctx.gpr[3] = savedR3;
							ctx.gpr[4] = savedR4;
						}
					}
				}
				return PoyoBridge::GuestHookAction::RunOriginal;
			}

			static PoyoBridge::GuestHookAction HookMenuSetActive(PoyoBridge::GuestHookContext& ctx, void* user) noexcept
			{
				// MenuViewBase::setActive(r3=viewThis, r4=activate) at 0x029ABF58.
				// MenuViewBase::update calls setActive(this, 0) BEFORE onDecideSlot(0x029ABBE8),
				// setting ctrl+0x20 = 4 (teardown). For blocked Wave 1 / dead tiles, skip setActive(0)
				// so the menu stays responsive behind the native PopupManager notice with ZERO softlock!
				auto* self = static_cast<ForGloryOnlinePluginImpl*>(user);
				if (!self || ctx.gpr[4] != 0u || !self->m_glue.hasMenuLayoutGetSelectedSlot)
					return PoyoBridge::GuestHookAction::RunOriginal;
				const uint32_t viewThis = ctx.gpr[3];
				if (viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x228u, 4u))
					return PoyoBridge::GuestHookAction::RunOriginal;
				const uint32_t ctrl = ReadGuestBE32(viewThis + 0x228u);
				if (ctrl < 0x10000000u || !memory_isAddressRangeAccessible(ctrl + 74u, 1u) || ReadGuestU8(ctrl + 74u) == 0u)
					return PoyoBridge::GuestHookAction::RunOriginal;

				const uint32_t vtable = ReadGuestBE32(viewThis + 0x54u);
				if (vtable != kVtblMenuViewWifiScene &&
				    vtable != kVtblMenuViewWifiOtherScene &&
				    vtable != kVtblMenuViewWifiFriendSubScene)
					return PoyoBridge::GuestHookAction::RunOriginal;

				const uint32_t buttonCount = ReadGuestBE32(viewThis + 0x144u);
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				const uint32_t slotPtr = PoyoBridge::CallGuest(ctx, kVaMenuLayoutGetSelectedSlot, ctrl);
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				const uint32_t slot = (slotPtr >= 0x10000000u && memory_isAddressRangeAccessible(slotPtr, 4u))
					? (ReadGuestBE32(slotPtr) & 0xFFu)
					: 0xFFu;
				const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
					? ReadGuestBE32(viewThis + 0x1E8u + slot * 4u)
					: 0u;
				std::string dummyNotice;
				if (self->ShouldKeepMenuOpenInPlace(vtable, globalButtonId, dummyNotice))
					return PoyoBridge::GuestHookAction::Return;
				return PoyoBridge::GuestHookAction::RunOriginal;
			}

			static PoyoBridge::GuestHookAction HookMenuViewOnDecideSlot(PoyoBridge::GuestHookContext& ctx, void* user) noexcept
			{
				auto* self = static_cast<ForGloryOnlinePluginImpl*>(user);
				if (!self)
					return PoyoBridge::GuestHookAction::RunOriginal;
				const uint32_t viewThis = ctx.gpr[3];
				const uint32_t slot = ctx.gpr[4];
				if (viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x1E8u, 64u))
					return PoyoBridge::GuestHookAction::RunOriginal;

				const uint32_t vtable = ReadGuestBE32(viewThis + 0x54u);
				const uint32_t buttonCount = ReadGuestBE32(viewThis + 0x144u);
				const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
					? ReadGuestBE32(viewThis + 0x1E8u + slot * 4u)
					: 0u;

				if (vtable == kVtblMenuViewWifiScene ||
				    vtable == kVtblMenuViewWifiFriendSubScene ||
				    vtable == kVtblMenuViewWifiOtherScene)
				{
					cemuLog_log(LogType::Force, "[ForGlory] MenuViewBase::onDecideSlot(vtbl=0x{:08x}, slot={}, btnId={})",
						vtable, slot, globalButtonId);
				}

				std::string notice;
				if (self->ShouldKeepMenuOpenInPlace(vtable, globalButtonId, notice))
				{
					// Reset pendingActionId + MenuLayoutController back to active idle input state (0x0299F7A0).
					// Combined with skipping setActive(0), cursor & B-button control stay 100% responsive!
					WriteGuestBE32(viewThis + 0x138u, 0u);
					const uint32_t ctrl = ReadGuestBE32(viewThis + 0x228u);
					if (ctrl >= 0x10000000u)
					{
						WriteGuestU8(ctrl + 72u, 0u);
						WriteGuestU8(ctrl + 73u, 0u);
						WriteGuestU8(ctrl + 74u, 0u);
						WriteGuestBE16(ctrl + 92u, 0u);
						WriteGuestBE16(ctrl + 94u, 0xFFFFu);
						WriteGuestBE32(ctrl + 96u, kVaMenuLayoutIdleState);
					}
					if (!notice.empty())
						(void)self->m_session.popup().queue_notice(notice, smash4_online::plugins::PopupPurpose::kOnlineMenuNotice);
					cemuLog_log(LogType::Force, "[ForGlory] Blocked in-place menu tile (vtbl=0x{:08x}, btnId={}): {}",
						vtable, globalButtonId, notice);
					return PoyoBridge::GuestHookAction::Return;
				}

				// Let all allowed tiles (With Friends -> Rooms/Direct, With Anyone -> Unranked/Ranked, Back)
				// flow natively to MenuButtonSequenceScene::OnButtonDecide (0x0218AAA0 -> OnlineMenuPlugin).
				return PoyoBridge::GuestHookAction::RunOriginal;
			}

			void PrepareOnlineCssFromIpc(smash4_online::MatchQueueMode mode, bool isRoom, bool startSearchingNow, const std::string& directCode)
			{
				m_glue.onlineIntentActive.store(true, std::memory_order_release);
				m_glue.inRoomCssMode.store(isRoom, std::memory_order_release);
				m_glue.requestedQueueMode.store(static_cast<uint8_t>(mode), std::memory_order_release);
				m_glue.returnToWifiOnNextMenuOpen.store(false, std::memory_order_release);
				m_session.online_menu().set_return_to_wifi_pending(true, smash4_online::guest_layout::kMenuViewWifiTop);
				m_session.css().set_online_engaged(!isRoom);
				m_session.room_css().set_online_engaged(true);
				m_session.room_css().set_room_session_mode(isRoom);
				m_session.rules().set_online_engaged(true);
				m_session.rules().set_room_session_mode(isRoom);
				m_session.ranked_sss().set_online_engaged(true);
				if (!directCode.empty())
				{
					std::lock_guard lk(m_modalMtx);
					m_activeDirectCode = directCode;
					m_glue.hasDirectTargetCode.store(true, std::memory_order_release);
				}
				if (!isRoom)
				{
					smash4_online::plugins::CssUiState ui{};
					ui.queue_mode = mode;
					ui.idle_queue_label = ModePillLabelForQueue(mode);
					ui.idle_search_active = startSearchingNow;
					ui.connected = false;
					ui.local_locked = startSearchingNow;
					ui.stock_count = 2u;
					if (mode == smash4_online::MatchQueueMode::kDirect && !directCode.empty())
						ui.opponent_tag = directCode;
					m_session.css().apply_ui_state(ui);
				}
				if (startSearchingNow)
				{
					std::lock_guard lk(m_modalMtx);
					if (m_searchStartMs == 0u)
						m_searchStartMs = m_host.monotonic_now_ms();
				}
				RequestEnterCssFromMenuIfNeeded();
			}

			void RecordLastIpcAck(const std::string& id, const std::string& result, const std::string& message = {})
			{
				if (id.empty())
					return;
				{
					std::lock_guard lk(m_modalMtx);
					m_lastIpcRequestId = id;
					m_lastIpcRequestResult = result;
					m_lastIpcRequestMessage = message;
				}
				WriteGameStatusJson(true);
			}

			void WriteGameStatusJson(bool force)
			{
				const std::filesystem::path dir = m_host.online_dir();
				if (dir.empty())
					return;

				const auto phase = m_session.phase();
				const auto mmState = const_cast<smash4_online::OnlineSession&>(m_session).matchmaking().state();
				const bool inMatch = (phase == smash4_online::SessionPhase::kInMatch || Rollback::IsSessionRunning());
				const bool searching = (phase == smash4_online::SessionPhase::kSearching || mmState == smash4_online::MatchmakingState::kQueuing);
				const bool inRoom = (mmState == smash4_online::MatchmakingState::kInRoom) || m_glue.inRoomCssMode.load(std::memory_order_acquire);
				const bool onCss = m_glue.cssLayoutBuilt.load(std::memory_order_acquire) ||
				                   (m_glue.seqSceneThis.load(std::memory_order_acquire) >= 0x10000000u && m_glue.onlineIntentActive.load(std::memory_order_acquire));

				const char* stateStr = (inMatch || searching) ? "busy" : "idle";
				const char* screenStr = "menus";
				if (inMatch)
					screenStr = "match";
				else if (searching)
					screenStr = "searching";
				else if (inRoom && onCss)
					screenStr = "room";
				else if (onCss)
					screenStr = "online-css";

				const std::string roomCode = m_session.matchmaking().room_code();
				std::string reqId, reqResult, reqMsg;
				{
					std::lock_guard lk(m_modalMtx);
					reqId = m_lastIpcRequestId;
					reqResult = m_lastIpcRequestResult;
					reqMsg = m_lastIpcRequestMessage;
					const std::string sig = std::string(stateStr) + "|" + screenStr + "|" + roomCode + "|" + reqId + "|" + reqResult;
					if (!force && sig == m_lastStatusSignature)
						return;
					m_lastStatusSignature = sig;
					m_lastStatusWriteFrame = m_frameTickCount;
				}

				picojson::object root;
				root["version"] = picojson::value(1.0);
				root["state"] = picojson::value(std::string(stateStr));
				root["screen"] = picojson::value(std::string(screenStr));
				root["room"] = roomCode.empty() ? picojson::value() : picojson::value(roomCode);
				root["updatedAt"] = picojson::value(FormatUtcIso8601Now());
#ifdef _WIN32
				const int pid = ::_getpid();
#else
				const int pid = ::getpid();
#endif
				root["pid"] = picojson::value(static_cast<double>(pid));
				{
					picojson::object delayObj;
					delayObj["current"] = picojson::value(static_cast<double>(m_transport.InputDelay()));
					root["inputDelay"] = picojson::value(delayObj);
				}
				if (!reqId.empty())
				{
					picojson::object lr;
					lr["id"] = picojson::value(reqId);
					lr["result"] = picojson::value(reqResult);
					lr["status"] = picojson::value(reqResult);
					if (!reqMsg.empty())
						lr["message"] = picojson::value(reqMsg);
					root["lastRequest"] = picojson::value(lr);
				}

				std::error_code ec;
				std::filesystem::create_directories(dir, ec);
				const std::filesystem::path finalPath = dir / "game-status.json";
				const std::filesystem::path tmpPath = dir / ("game-status.json.tmp." + std::to_string(pid));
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
					// On Windows rename over existing file can fail if reader briefly opened it; replace cleanly.
					std::filesystem::remove(finalPath, ec);
					ec.clear();
					std::filesystem::rename(tmpPath, finalPath, ec);
					if (ec)
						std::filesystem::remove(tmpPath, ec);
				}
			}

			void PollJoinRoomIpc()
			{
				const std::filesystem::path dir = m_host.online_dir();
				if (dir.empty())
					return;
				std::error_code ec;
				std::filesystem::path ipcPath = dir / "join-room.json";
				bool isLegacy = false;
				if (!std::filesystem::is_regular_file(ipcPath, ec))
				{
					ipcPath = dir / "room-request.json";
					isLegacy = true;
					if (!std::filesystem::is_regular_file(ipcPath, ec))
						return;
				}

				// Consume atomically via rename before reading so concurrent writes never collide or replay.
				const std::filesystem::path consumedPath =
					dir / ((isLegacy ? "room-request.json.consumed." : "join-room.json.consumed.") + std::to_string(m_frameTickCount));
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
					cemuLog_log(LogType::Force, "[ForGlory:IPC] Ignoring malformed {}", isLegacy ? "room-request.json" : "join-room.json");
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

				// Enforce optional targetManifestSha256 fail-closed check.
				std::string targetManifestHex = getStr("targetManifestSha256");
				if (targetManifestHex.empty())
					targetManifestHex = getStr("manifestSha256");
				if (!targetManifestHex.empty())
				{
					std::array<uint8_t, 32> wanted{};
					if (!ParseHexSha256(targetManifestHex, wanted) || wanted != m_host.active_manifest_sha256())
					{
						cemuLog_log(LogType::Force, "[ForGlory:IPC] Refused join-room.json: targetManifestSha256 mismatch");
						RecordLastIpcAck(reqId, "refused", "mod manifest mismatch");
						return;
					}
				}

				// Ignore IPC if already actively inside a rollback match.
				if (m_session.phase() == smash4_online::SessionPhase::kInMatch || Rollback::IsSessionRunning())
				{
					cemuLog_log(LogType::Force, "[ForGlory:IPC] Refused join-room.json: match already in progress");
					RecordLastIpcAck(reqId, "refused", "match already in progress");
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
					m_relayOnly = it->second.get<bool>();

				const JoinRoomIpcPlan plan = ClassifyJoinRoomIpcPayload(
					kind, action, code, connectCode, queueName, pairedFlag);

				ApplyMatchmakingClientConfig();
				(void)m_mmSock.EnsureOpen();
				std::string err;
				bool ok = false;

				if (plan.dispatch == JoinRoomIpcDispatchKind::CreateRoom)
				{
					ok = m_session.matchmaking().create_room(plan.code, maxPlayers, isPrivate, &err);
					if (ok)
					{
						m_ipcAutoStartRoomHost = true;
						m_roomCreatedAtMs = m_host.monotonic_now_ms();
						m_lastRoomStartTryMs = 0u;
						PrepareOnlineCssFromIpc(smash4_online::MatchQueueMode::kWithFriends, true, false, {});
						cemuLog_log(LogType::Force, "[ForGlory:IPC] create_room(id='{}', code='{}', max={}, private={}, mm={}:{})",
							reqId, plan.code, maxPlayers, isPrivate ? 1 : 0, m_mmHost, m_mmPort);
					}
				}
				else if (plan.dispatch == JoinRoomIpcDispatchKind::JoinRoom)
				{
					ok = m_session.matchmaking().join_room(plan.code, &err);
					if (ok)
					{
						m_ipcAutoStartRoomHost = false;
						PrepareOnlineCssFromIpc(smash4_online::MatchQueueMode::kWithFriends, true, false, {});
						cemuLog_log(LogType::Force, "[ForGlory:IPC] join_room(id='{}', code='{}', mm={}:{})",
							reqId, plan.code, m_mmHost, m_mmPort);
					}
				}
				else if (plan.dispatch == JoinRoomIpcDispatchKind::Direct)
				{
					const std::string normCode = smash4_online::persistence::normalize_connect_code(plan.code);
					if (!normCode.empty())
						RecordDirectCodeUsed(normCode);
					const bool connectImmediately = plan.paired || action == "create" || action == "join";
					if (connectImmediately)
					{
						if (action == "create")
						{
							ok = m_session.matchmaking().create_room(normCode, 2u, true, &err);
							m_ipcAutoStartRoomHost = ok;
							m_roomCreatedAtMs = m_host.monotonic_now_ms();
							m_lastRoomStartTryMs = 0u;
						}
						else if (!normCode.empty())
						{
							ok = m_session.matchmaking().join_room(normCode, &err);
							m_ipcAutoStartRoomHost = false;
							if (ok)
							{
								std::lock_guard lk(m_modalMtx);
								m_directAutoCreatePending = true;
							}
						}
						else
						{
							ok = m_session.matchmaking().join_queue(smash4_online::MatchQueueMode::kDirect, 2u, &err);
						}
					}
					else
					{
						// Launcher Direct handoff: jump straight into Direct 1v1 CSS with target connectCode armed;
						// player picks fighter and presses START to connect (or opens modal if code empty).
						ok = true;
						if (normCode.empty())
							m_glue.openDirectModalRequested.store(true, std::memory_order_release);
					}
					if (ok)
					{
						PrepareOnlineCssFromIpc(smash4_online::MatchQueueMode::kDirect, false, connectImmediately, normCode);
						cemuLog_log(LogType::Force, "[ForGlory:IPC] direct(id='{}', action='{}', code='{}', immediate={}, mm={}:{})",
							reqId, action, normCode, connectImmediately ? 1 : 0, m_mmHost, m_mmPort);
					}
				}
				else if (plan.dispatch == JoinRoomIpcDispatchKind::Queue)
				{
					smash4_online::MatchQueueMode mode = smash4_online::MatchQueueMode::kForGlory1v1;
					uint8_t defMax = 2u;
					if (ParseQueueModeFromName(plan.queueToken, mode, defMax))
					{
						std::string gateNotice;
						const auto pol = m_session.active_wave1_queue_gate_policy();
						if (!smash4_online::evaluate_wave1_queue_gate(mode, pol, gateNotice))
						{
							err = gateNotice;
							(void)m_session.popup().queue_notice(gateNotice, smash4_online::plugins::PopupPurpose::kOnlineMenuNotice);
							RecordLastIpcAck(reqId, "refused", gateNotice);
							cemuLog_log(LogType::Force, "[ForGlory:IPC] Refused queue '{}' by Wave1 policy: {}", plan.queueToken, gateNotice);
							return;
						}
						const uint8_t effMax = (obj.count("maxPlayers") || obj.count("max_players")) ? maxPlayers : defMax;
						if (plan.paired)
						{
							ok = m_session.matchmaking().join_queue(mode, effMax, &err);
							if (ok)
								m_queueSubmittedForSearch = true;
						}
						else
						{
							// Default launcher Play Unranked: jump straight into idle 1v1 Online CSS
							// so player picks fighter -> presses START to queue against mm.4glory.gg!
							ok = true;
							m_queueSubmittedForSearch = false;
						}
						if (ok)
						{
							m_ipcAutoStartRoomHost = false;
							PrepareOnlineCssFromIpc(mode, false, plan.paired, {});
							cemuLog_log(LogType::Force, "[ForGlory:IPC] queue(id='{}', mode={}, paired={}, max={}, mm={}:{}) -> entering 1v1 Online CSS",
								reqId, smash4_online::queue_mode_name(mode), plan.paired ? 1 : 0, effMax, m_mmHost, m_mmPort);
						}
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

				if (ok)
				{
					RecordLastIpcAck(reqId, "accepted");
				}
				else
				{
					cemuLog_log(LogType::Force, "[ForGlory:IPC] {} dispatch failed (kind='{}', action='{}', err='{}')",
						isLegacy ? "room-request.json" : "join-room.json", kind, action, err);
					RecordLastIpcAck(reqId, "failed", err);
				}
			}

			void RequestEnterCssFromMenuIfNeeded() noexcept
			{
				const bool alreadyInCss = (m_glue.seqSceneThis.load(std::memory_order_acquire) >= 0x10000000u);
				const auto res = m_glue.transitionGuard.RequestEnterCssFromIpc(alreadyInCss);
				switch (res)
				{
				case MenuCssTransitionGuard::IpcEnterResult::DeferredColdBoot:
					m_glue.bootToOnlinePending.store(true, std::memory_order_release);
					cemuLog_log(LogType::Force, "[ForGlory:IPC] Cold boot detected -> armed Boot-to-Online + deferred CSS entry until MenuViewWifiScene settles");
					break;
				case MenuCssTransitionGuard::IpcEnterResult::DeferredUntilViewSettled:
					cemuLog_log(LogType::Force, "[ForGlory:IPC] Menu view still settling -> deferred CSS entry until MenuBtnSeqUpdate settles");
					break;
				case MenuCssTransitionGuard::IpcEnterResult::ArmedImmediateExit:
					cemuLog_log(LogType::Force, "[ForGlory:IPC] Menu settled -> armed single-shot MenuButtonSequenceScene exit to Online CSS");
					break;
				case MenuCssTransitionGuard::IpcEnterResult::AlreadyInCss:
				case MenuCssTransitionGuard::IpcEnterResult::AlreadyInFlight:
				default:
					break;
				}
			}

			void DriveMatchmakingStateMachine()
			{
				auto& mm = m_session.matchmaking();

				// 1a. Trigger Direct Connect by code when START or Direct modal submitted.
				if (m_glue.startDirectConnectRequested.exchange(false, std::memory_order_acq_rel))
				{
					std::string code;
					{
						std::lock_guard lk(m_modalMtx);
						code = m_activeDirectCode;
					}
					if (!code.empty())
						BeginDirectConnectWithCode(code);
				}

				// 1b. Trigger queue join when CSS START / READY TO FIGHT! or OnlineSession entered Searching.
				const bool menuRequested = m_glue.startQueueRequested.exchange(false, std::memory_order_acq_rel);
				const bool sessionSearching = (m_session.phase() == smash4_online::SessionPhase::kSearching);
				if ((menuRequested || (sessionSearching && !m_queueSubmittedForSearch)) &&
				    mm.state() == smash4_online::MatchmakingState::kIdle)
				{
					ApplyMatchmakingClientConfig();
					(void)m_mmSock.EnsureOpen();
					const auto mode = static_cast<smash4_online::MatchQueueMode>(
						m_glue.requestedQueueMode.load(std::memory_order_acquire));
					std::string err;
					if (mm.join_queue(mode, 2u, &err))
					{
						m_queueSubmittedForSearch = true;
						m_ipcAutoStartRoomHost = false;
						{
							std::lock_guard lk(m_modalMtx);
							m_searchStartMs = m_host.monotonic_now_ms();
						}
						smash4_online::plugins::CssUiState ui{};
						ui.queue_mode = mode;
						ui.idle_queue_label = ModePillLabelForQueue(mode);
						ui.idle_search_active = true;
						ui.connected = false;
						ui.local_locked = true;
						ui.stock_count = 2u;
						m_session.css().apply_ui_state(ui);
						cemuLog_log(LogType::Force,
							"[ForGlory:MM] Sent QueueJoin(mode={}, region={}, clientId=0x{:016x}, gamePort={}) -> {}:{}",
							smash4_online::queue_mode_name(mode), m_region, m_clientId,
							m_portRes.Port(), m_mmHost, m_mmPort);
						WriteGameStatusJson(true);
					}
					else
					{
						cemuLog_log(LogType::Force, "[ForGlory:MM] join_queue failed: {}", err);
					}
				}
				else if (!sessionSearching && mm.state() == smash4_online::MatchmakingState::kIdle)
				{
					m_queueSubmittedForSearch = false;
				}

				// 2. Host room start trigger (IPC-driven create_room, Direct auto-host, or host room ready once >=2 players).
				if (mm.state() == smash4_online::MatchmakingState::kInRoom &&
				    mm.room_local_slot() == 0u &&
				    !mm.room_code().empty())
				{
					const bool shouldStart = m_ipcAutoStartRoomHost ||
					                         (m_session.room_css().is_local_ready() && mm.room_current_players() >= 2u);
					if (shouldStart)
					{
						const uint64_t nowMs = m_host.monotonic_now_ms();
						const bool initialElapsed = (m_roomCreatedAtMs == 0u) ||
						                            (nowMs >= m_roomCreatedAtMs && (nowMs - m_roomCreatedAtMs) >= kRoomStartInitialDelayMs);
						const bool retryElapsed = (m_lastRoomStartTryMs == 0u) ||
						                          (nowMs >= m_lastRoomStartTryMs && (nowMs - m_lastRoomStartTryMs) >= kRoomStartRetryMs);
						if (initialElapsed && retryElapsed)
						{
							m_lastRoomStartTryMs = nowMs;
							std::string err;
							if (mm.start_room_match(1u, 0u, 0u, nullptr, &err))
							{
								cemuLog_log(LogType::Force, "[ForGlory:MM] Sent RoomStart(code='{}') -> {}:{}",
									mm.room_code(), m_mmHost, m_mmPort);
							}
						}
					}
				}
			}

			void DrainOutboundMmDatagrams()
			{
				auto out = m_session.matchmaking().poll_outbound_datagrams();
				for (const auto& dgram : out)
				{
					if (!dgram.empty())
						(void)m_mmSock.SendDatagram(dgram.data(), dgram.size());
				}
			}

			void PumpMatchmakingSocket()
			{
				DrainOutboundMmDatagrams();
				if (!m_mmSock.IsOpen())
					return;

				std::array<uint8_t, smash4_online::kMmMaxDatagramBytes> buf{};
				auto& mm = m_session.matchmaking();
				for (int i = 0; i < 64; ++i)
				{
					size_t len = 0u;
					if (!m_mmSock.RecvDatagram(buf.data(), buf.size(), len))
						break;
					smash4_online::MmPacket pkt{};
					if (!smash4_online::decode_mm_packet(buf.data(), len, pkt))
						continue;

					// Transient RoomStart before 2nd player joins returns kNotEnoughPlayers:
					// keep MatchmakingClient in kInRoom so host retries cleanly once peer joins.
					if (pkt.type == smash4_online::MmMsgType::kRoomReply &&
					    pkt.status == smash4_online::MatchmakingError::kNotEnoughPlayers &&
					    m_ipcAutoStartRoomHost &&
					    mm.state() == smash4_online::MatchmakingState::kInRoom)
					{
						continue;
					}

					if (pkt.type == smash4_online::MmMsgType::kMatchFound)
					{
						m_ipcAutoStartRoomHost = false;
						m_transport.SetPendingHandoverAuthMetadata(
							pkt.match.match_id,
							pkt.match.relay_expiry_s,
							pkt.match.connect_token,
							&m_portRes);
						cemuLog_log(LogType::Force,
							"[ForGlory:MM] MatchFound! matchId={} slot={}/{} seed=0x{:016x} relayPort={} expiry={} peers={}",
							pkt.match.match_id, pkt.match.local_slot, pkt.match.num_players,
							pkt.match.effective_session_seed(), pkt.match.relay_port,
							pkt.match.relay_expiry_s, pkt.match.peers.size());
					}
					else if (pkt.type == smash4_online::MmMsgType::kRoomReply)
					{
						cemuLog_log(LogType::Force,
							"[ForGlory:MM] RoomReply(status={}, code='{}', slot={}, players={}/{}, detail='{}')",
							smash4_online::matchmaking_error_name(pkt.status), pkt.room_code,
							pkt.local_slot, pkt.current_players, pkt.max_players, pkt.detail);

						// Direct Connect seamless pairing: if join_room(code) returns RoomNotFound,
						// automatically create the private 2P Direct room with that code so either peer can go first!
						if (pkt.status == smash4_online::MatchmakingError::kRoomNotFound)
						{
							std::string directFallbackCode;
							{
								std::lock_guard lk(m_modalMtx);
								if (m_directAutoCreatePending && !m_activeDirectCode.empty())
								{
									m_directAutoCreatePending = false;
									directFallbackCode = m_activeDirectCode;
								}
							}
							if (!directFallbackCode.empty())
							{
								mm.reset();
								ApplyMatchmakingClientConfig();
								std::string cerr;
								if (mm.create_room(directFallbackCode, 2u, true, &cerr))
								{
									m_ipcAutoStartRoomHost = true;
									m_roomCreatedAtMs = m_host.monotonic_now_ms();
									m_lastRoomStartTryMs = 0u;
									cemuLog_log(LogType::Force,
										"[ForGlory:MM] Direct code '{}' not yet hosted -> created private 2P Direct room",
										directFallbackCode);
									continue;
								}
							}
						}
						else if (pkt.status == smash4_online::MatchmakingError::kOk)
						{
							std::lock_guard lk(m_modalMtx);
							m_directAutoCreatePending = false;
							if (m_modalKind == InGameModalKind::RoomCode || m_modalKind == InGameModalKind::DirectCode)
								m_modalError.clear();
						}
						else
						{
							std::lock_guard lk(m_modalMtx);
							m_directAutoCreatePending = false;
							m_modalError = !pkt.detail.empty()
								? pkt.detail
								: std::string(smash4_online::matchmaking_error_name(pkt.status));
						}
					}
					else if (pkt.type == smash4_online::MmMsgType::kQueueAck)
					{
						cemuLog_log(LogType::Force,
							"[ForGlory:MM] QueueAck(status={}, ticket={}, queued={})",
							smash4_online::matchmaking_error_name(pkt.status), pkt.queue_ticket, pkt.queued_players);
					}

					(void)mm.on_datagram(buf.data(), len);
				}
			}

			void CheckArmGuestMatchLaunch()
			{
				if (m_session.phase() != smash4_online::SessionPhase::kLaunchingMatch)
					return;
				if (!m_session.has_active_handover_plan() || !m_transport.IsConnected())
					return;
				const auto plan = m_session.active_handover_plan();
				if (plan.match_id != 0u && plan.match_id == m_lastArmedLaunchMatchId)
					return;

				// Ensure distinct default P1/P2 Mario costumes deterministically across both peers.
				auto setup = m_session.active_match_setup();
				if (setup.players[0].active && setup.players[1].active &&
				    setup.players[0].fighter_id == setup.players[1].fighter_id &&
				    setup.players[0].costume_id == setup.players[1].costume_id)
				{
					setup.players[1].costume_id = static_cast<uint8_t>((setup.players[0].costume_id + 1u) % 8u);
					m_session.set_active_match_setup(setup);
				}

				if (plan.local_slot < 4u && setup.players[plan.local_slot].active &&
				    setup.players[plan.local_slot].fighter_id != 0xFFu)
				{
					QueueCssPickSave(setup.players[plan.local_slot].fighter_id, setup.players[plan.local_slot].costume_id);
				}

				m_lastArmedLaunchMatchId = plan.match_id ? plan.match_id : 1u;
				m_glue.onlineIntentActive.store(true, std::memory_order_release);
				RequestEnterCssFromMenuIfNeeded();
				m_glue.pendingForceLaunchGuest.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force,
					"[ForGlory] Armed guest MeleeScene launch (matchId={}, stage={}, seed=0x{:016x}, seq=0x{:08x})",
					m_lastArmedLaunchMatchId, setup.stage_id, setup.match_seed,
					m_glue.seqSceneThis.load(std::memory_order_acquire));
			}

			void RecordDirectCodeUsed(std::string_view rawCode)
			{
				const std::string norm = smash4_online::persistence::normalize_connect_code(rawCode);
				if (norm.empty())
					return;
				std::vector<std::string> snapshot;
				{
					std::lock_guard lk(m_modalMtx);
					m_recentDirectCodes.erase(
						std::remove(m_recentDirectCodes.begin(), m_recentDirectCodes.end(), norm),
						m_recentDirectCodes.end());
					m_recentDirectCodes.insert(m_recentDirectCodes.begin(), norm);
					if (m_recentDirectCodes.size() > 8u)
						m_recentDirectCodes.resize(8u);
					snapshot = m_recentDirectCodes;
				}
				(void)smash4_online::persistence::save_direct_codes(
					m_host.online_dir(), m_session.user_identity().uid_str, snapshot);
			}

			void QueueCssPickSave(uint8_t fighterId, uint8_t costumeId, uint8_t slotColor = 0u)
			{
				if (fighterId == 0xFFu)
					return;
				smash4_online::persistence::SavedCssPick next{ fighterId, costumeId, slotColor };
				if (m_hasSavedCssPick && next == m_savedCssPick)
					return;
				m_savedCssPick = next;
				m_hasSavedCssPick = true;
				m_pendingSaveCssPick = true;
			}

			void FlushPendingCssPickIfNeeded()
			{
				if (!m_pendingSaveCssPick || !m_hasSavedCssPick)
					return;
				m_pendingSaveCssPick = false;
				(void)smash4_online::persistence::save_css_pick(
					m_host.online_dir(), m_session.user_identity().uid_str, m_savedCssPick);
			}

			void SeedSavedCssPickIfNeeded()
			{
				if (!m_hasSavedCssPick || m_seededCssSlot || m_savedCssPick.fighter_id == 0xFFu)
					return;
				if (!m_glue.cssLayoutBuilt.load(std::memory_order_acquire))
					return;
				const uint32_t sb = smash4_online::guest_layout::kAddrLocalCssBlock;
				if (!memory_isAddressRangeAccessible(sb, 0x24u))
					return;
				m_seededCssSlot = true;
				if (m_host.read_u8(sb + 0x1Au) == 0xFFu)
				{
					WriteGuestU8(sb + 0x1Au, m_savedCssPick.fighter_id);
					WriteGuestU8(sb + 0x1Cu, m_savedCssPick.costume_id);
					WriteGuestU8(sb + 0x1Eu, smash4_online::guest_layout::kCssKindHuman);
					WriteGuestU8(sb + 0x1Fu, m_savedCssPick.fighter_id);
					WriteGuestU8(sb + 0x20u, m_savedCssPick.costume_id);
				}
			}

			void DrainConfirmedReplayFrames()
			{
				if (!m_armed || !m_transport.IsConnected())
					return;
				if (m_session.phase() != smash4_online::SessionPhase::kInMatch)
				{
					if (!Rollback::IsSessionRunning())
						m_lastRecordedReplayFrame = -1;
					return;
				}
				const int32_t conf = m_transport.ConfirmedFrame();
				if (conf < 0)
					return;
				if (conf < m_lastRecordedReplayFrame)
					m_lastRecordedReplayFrame = -1;

				const uint8_t numPlayers = static_cast<uint8_t>(std::clamp(m_transport.NumPlayers(), 2, wiiunet::kMaxPlayers));
				const uint64_t syncHash = Rollback::GetCachedMatchRamHash();
				std::array<wiiunet::smash4::Smash4Pad, wiiunet::kMaxPlayers> pads{};
				std::array<uint8_t, wiiunet::kMaxPlayers> flags{};
				uint32_t inputCrc = 0u;
				while (m_lastRecordedReplayFrame < conf)
				{
					const int32_t f = m_lastRecordedReplayFrame + 1;
					if (!m_transport.GetConfirmedFramePads(f, pads, flags, inputCrc))
					{
						if (conf - f > 64)
						{
							m_lastRecordedReplayFrame = conf - 64;
							continue;
						}
						break;
					}
					std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> slots{};
					for (uint8_t s = 0u; s < numPlayers && s < wiiunet::kMaxPlayers; ++s)
					{
						slots[s].pad = pads[s];
						slots[s].input_flags = flags[s];
					}
					const uint32_t gameplayCrc = (f == conf) ? m_session.compute_gameplay_checksum(f) : 0u;
					m_session.on_confirmed_frame(f, slots, syncHash, gameplayCrc, gameplayCrc != 0u, numPlayers);
					m_lastRecordedReplayFrame = f;
				}
			}

			void FlushCompletedReplayIfNeeded()
			{
				const std::vector<uint8_t> bytes = m_session.last_completed_replay_bytes();
				if (bytes.empty())
					return;
				const uint64_t digest = Fnv1aBytes(bytes.data(), bytes.size());
				if (bytes.size() == m_lastFlushedReplaySize && digest == m_lastFlushedReplayHash)
					return;

				const std::filesystem::path dir = m_host.replay_dir();
				if (dir.empty())
					return;
				std::error_code ec;
				std::filesystem::create_directories(dir, ec);
				if (ec)
					return;

				const auto now = std::chrono::system_clock::now();
				const std::time_t tt = std::chrono::system_clock::to_time_t(now);
				const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
				std::tm tmUtc{};
#ifdef _WIN32
				gmtime_s(&tmUtc, &tt);
				const int pid = ::_getpid();
#else
				gmtime_r(&tt, &tmUtc);
				const int pid = ::getpid();
#endif
				char nameBuf[96]{};
				std::snprintf(nameBuf, sizeof(nameBuf),
					"4glory_%04d%02d%02d_%02d%02d%02d_%03lld.sm4rep",
					tmUtc.tm_year + 1900, tmUtc.tm_mon + 1, tmUtc.tm_mday,
					tmUtc.tm_hour, tmUtc.tm_min, tmUtc.tm_sec,
					static_cast<long long>(ms));
				const std::filesystem::path finalPath = dir / nameBuf;
				const std::filesystem::path tmpPath = dir / (std::string(nameBuf) + ".tmp." + std::to_string(pid));

				{
					std::ofstream out(tmpPath, std::ios::out | std::ios::binary | std::ios::trunc);
					if (!out.is_open())
						return;
					out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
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
					std::filesystem::remove(tmpPath, ec);
					return;
				}
				m_lastFlushedReplaySize = bytes.size();
				m_lastFlushedReplayHash = digest;
				m_lastFlushedReplayPath = finalPath.generic_string();
				cemuLog_log(LogType::Force, "[ForGlory:Replay] Flushed {} bytes (.sm4rep v2) to {}",
					bytes.size(), m_lastFlushedReplayPath);
			}

			bool HasOpenInGameModal() const noexcept
			{
				std::lock_guard lk(m_modalMtx);
				return m_modalKind != InGameModalKind::None;
			}

			void OpenInGameModal(InGameModalKind kind)
			{
				std::lock_guard lk(m_modalMtx);
				m_modalKind = kind;
				m_modalError.clear();
				if (kind == InGameModalKind::DirectCode)
				{
					const std::string prefill = !m_activeDirectCode.empty()
						? m_activeDirectCode
						: (!m_recentDirectCodes.empty() ? m_recentDirectCodes.front() : std::string{});
					std::snprintf(m_modalInputBuf, sizeof(m_modalInputBuf), "%s", prefill.c_str());
				}
				else
				{
					m_modalInputBuf[0] = '\0';
				}
			}

			void CloseInGameModal() noexcept
			{
				std::lock_guard lk(m_modalMtx);
				m_modalKind = InGameModalKind::None;
				m_modalError.clear();
			}

			void BeginDirectConnectWithCode(std::string_view rawCode)
			{
				const std::string norm = smash4_online::persistence::normalize_connect_code(rawCode);
				if (norm.empty())
				{
					std::lock_guard lk(m_modalMtx);
					m_modalError = "Enter a Connect Code (e.g. ABCD#123).";
					return;
				}
				RecordDirectCodeUsed(norm);
				{
					std::lock_guard lk(m_modalMtx);
					m_activeDirectCode = norm;
					m_directAutoCreatePending = true;
					m_modalKind = InGameModalKind::None;
					m_modalError.clear();
					m_searchStartMs = m_host.monotonic_now_ms();
				}
				m_glue.hasDirectTargetCode.store(true, std::memory_order_release);
				ApplyMatchmakingClientConfig();
				(void)m_mmSock.EnsureOpen();
				auto& mm = m_session.matchmaking();
				if (mm.state() != smash4_online::MatchmakingState::kIdle)
					mm.reset();
				std::string err;
				if (mm.join_room(norm, &err))
				{
					m_ipcAutoStartRoomHost = false;
					smash4_online::plugins::CssUiState ui{};
					ui.queue_mode = smash4_online::MatchQueueMode::kDirect;
					ui.idle_queue_label = "DIRECT";
					ui.idle_search_active = true;
					ui.connected = false;
					ui.local_locked = true;
					ui.stock_count = 2u;
					ui.opponent_tag = norm;
					m_session.css().apply_ui_state(ui);
					cemuLog_log(LogType::Force, "[ForGlory:MM] Direct Connect -> join_room('{}') -> {}:{}",
						norm, m_mmHost, m_mmPort);
					WriteGameStatusJson(true);
				}
				else
				{
					std::lock_guard lk(m_modalMtx);
					m_directAutoCreatePending = false;
					m_modalKind = InGameModalKind::DirectCode;
					m_modalError = err.empty() ? "Failed to send Direct Connect request." : err;
				}
			}

			bool HandleDirectOrSearchCssInput(bool startEdge, bool zEdge) noexcept
			{
				if (!m_glue.onlineIntentActive.load(std::memory_order_acquire))
					return false;
				if (!m_glue.cssLayoutBuilt.load(std::memory_order_acquire))
					return false;
				if (m_session.phase() == smash4_online::SessionPhase::kInMatch ||
				    m_session.phase() == smash4_online::SessionPhase::kLaunchingMatch ||
				    m_session.in_practice_queue())
					return false;

				const auto mmState = const_cast<smash4_online::OnlineSession&>(m_session).matchmaking().state();
				const bool searching = (m_session.phase() == smash4_online::SessionPhase::kSearching ||
				                        mmState == smash4_online::MatchmakingState::kQueuing);
				const bool inRoom = m_glue.inRoomCssMode.load(std::memory_order_acquire);
				const auto mode = static_cast<smash4_online::MatchQueueMode>(
					m_glue.requestedQueueMode.load(std::memory_order_acquire));

				// Tap Z while searching on 1v1 CSS -> cancel search and unlock CSS cleanly.
				if (zEdge && searching && !inRoom)
				{
					m_session.cancel_search();
					m_queueSubmittedForSearch = false;
					{
						std::lock_guard lk(m_modalMtx);
						m_directAutoCreatePending = false;
						m_searchStartMs = 0u;
					}
					smash4_online::plugins::CssUiState ui{};
					ui.queue_mode = mode;
					ui.idle_queue_label = ModePillLabelForQueue(mode);
					ui.idle_search_active = false;
					ui.connected = false;
					ui.local_locked = false;
					ui.stock_count = 2u;
					m_session.css().apply_ui_state(ui);
					cemuLog_log(LogType::Force, "[ForGlory] Z pressed on Online CSS -> cancelled matchmaking search");
					WriteGameStatusJson(true);
					return true;
				}

				// In Direct mode without a code, pressing START opens the Direct Connect code input modal.
				if (startEdge && !inRoom && mode == smash4_online::MatchQueueMode::kDirect &&
				    !m_glue.hasDirectTargetCode.load(std::memory_order_acquire) &&
				    mmState == smash4_online::MatchmakingState::kIdle)
				{
					m_glue.openDirectModalRequested.store(true, std::memory_order_release);
					return true;
				}

				// In Room mode before creating/joining a room, START opens the Room Create/Join modal.
				if (startEdge && inRoom && mmState == smash4_online::MatchmakingState::kIdle)
				{
					m_glue.openRoomModalRequested.store(true, std::memory_order_release);
					return true;
				}

				return false;
			}

			void ProcessPendingModalActions()
			{
				const auto actions = m_pendingModalActions.Drain();
				if (actions.empty())
					return;
				auto& mm = m_session.matchmaking();
				for (const auto& act : actions)
				{
					switch (act.kind)
					{
					case PendingModalActionKind::CloseModal:
						CloseInGameModal();
						break;
					case PendingModalActionKind::DirectConnectCode:
						BeginDirectConnectWithCode(act.code);
						break;
					case PendingModalActionKind::CreatePublicRoom:
					{
						if (mm.state() == smash4_online::MatchmakingState::kInRoom)
						{
							CloseInGameModal();
							break;
						}
						ApplyMatchmakingClientConfig();
						(void)m_mmSock.EnsureOpen();
						std::string err;
						if (mm.create_room("", 4u, false, &err))
						{
							m_ipcAutoStartRoomHost = false;
							m_roomCreatedAtMs = m_host.monotonic_now_ms();
							m_lastRoomStartTryMs = 0u;
							CloseInGameModal();
							cemuLog_log(LogType::Force, "[ForGlory:MM] In-game Create Room sent -> {}:{}", m_mmHost, m_mmPort);
							WriteGameStatusJson(true);
						}
						else
						{
							std::lock_guard lk(m_modalMtx);
							m_modalError = err.empty() ? "Create room failed." : err;
						}
						break;
					}
					case PendingModalActionKind::JoinRoomCode:
					{
						if (mm.state() == smash4_online::MatchmakingState::kInRoom)
						{
							CloseInGameModal();
							break;
						}
						const std::string entered = TrimAscii(act.code);
						if (entered.empty())
						{
							std::lock_guard lk(m_modalMtx);
							m_modalError = "Enter a Room Code.";
						}
						else
						{
							ApplyMatchmakingClientConfig();
							(void)m_mmSock.EnsureOpen();
							std::string err;
							if (mm.join_room(entered, &err))
							{
								m_ipcAutoStartRoomHost = false;
								CloseInGameModal();
								cemuLog_log(LogType::Force, "[ForGlory:MM] In-game Join Room '{}' sent -> {}:{}",
									entered, m_mmHost, m_mmPort);
								WriteGameStatusJson(true);
							}
							else
							{
								std::lock_guard lk(m_modalMtx);
								m_modalError = err.empty() ? "Join room failed." : err;
							}
						}
						break;
					}
					case PendingModalActionKind::None:
					default:
						break;
					}
				}
			}

			void UpdateOverlayStatusSnapshot()
			{
				OnlineOverlayStatusSnapshot snap{};
				const auto& pal = m_session.theme().palette();
				snap.cardFillSoft = static_cast<uint32_t>(pal.card_fill_soft);
				snap.cardBorder = static_cast<uint32_t>(pal.card_border);
				snap.textPrimary = static_cast<uint32_t>(pal.text_primary);

				const auto& mm = m_session.matchmaking();
				const auto mmState = mm.state();
				if (mmState == smash4_online::MatchmakingState::kInRoom && !mm.room_code().empty())
				{
					snap.inLiveRoom = true;
					snap.liveRoomCode = mm.room_code();
					snap.liveRoomPlayers = static_cast<uint32_t>(mm.room_current_players());
					snap.liveRoomMaxPlayers = static_cast<uint32_t>(mm.room_max_players());
				}

				const bool onlineActive = m_glue.onlineIntentActive.load(std::memory_order_acquire);
				const bool inMatchOrPractice =
					(m_session.phase() == smash4_online::SessionPhase::kInMatch) ||
					m_session.in_practice_queue();

				if (onlineActive && !inMatchOrPractice)
				{
					const auto mode = static_cast<smash4_online::MatchQueueMode>(
						m_glue.requestedQueueMode.load(std::memory_order_acquire));
					const bool inRoom = m_glue.inRoomCssMode.load(std::memory_order_acquire);

					if (mmState == smash4_online::MatchmakingState::kInRoom)
					{
						const std::string rcode = mm.room_code().empty() ? "..." : mm.room_code();
						char buf[160]{};
						if (inRoom)
						{
							std::snprintf(buf, sizeof(buf),
								"Room %s (%u/%u)  |  %s  |  Hold B: Leave",
								rcode.c_str(),
								static_cast<unsigned>(mm.room_current_players()),
								static_cast<unsigned>(mm.room_max_players()),
								m_session.room_css().is_local_ready() ? "READY" : "Pick Fighter & Press START");
						}
						else
						{
							std::snprintf(buf, sizeof(buf),
								"Direct %s (%u/2)  |  Waiting for opponent...  |  Hold B: Leave",
								rcode.c_str(), static_cast<unsigned>(mm.room_current_players()));
						}
						snap.wantsStatusStrip = true;
						snap.statusStripLine = buf;
					}
					else if (mmState == smash4_online::MatchmakingState::kQueuing ||
					         m_session.phase() == smash4_online::SessionPhase::kSearching)
					{
						uint64_t startedMs = 0u;
						{
							std::lock_guard lk(m_modalMtx);
							startedMs = m_searchStartMs;
						}
						const uint64_t nowMs = m_host.monotonic_now_ms();
						const uint32_t elapsedSec = (startedMs > 0u && nowMs >= startedMs)
							? static_cast<uint32_t>((nowMs - startedMs) / 1000u)
							: 0u;
						char buf[160]{};
						std::snprintf(buf, sizeof(buf),
							"Searching %s (%u:%02u)  |  %s  |  Z: Cancel  |  Hold B: Menu",
							ModePillLabelForQueue(mode), elapsedSec / 60u, elapsedSec % 60u, m_mmHost.c_str());
						snap.wantsStatusStrip = true;
						snap.statusStripLine = buf;
					}
					else if (m_glue.cssLayoutBuilt.load(std::memory_order_acquire) &&
					         mode == smash4_online::MatchQueueMode::kDirect)
					{
						std::string code;
						{
							std::lock_guard lk(m_modalMtx);
							code = m_activeDirectCode;
						}
						snap.wantsStatusStrip = true;
						if (!code.empty())
							snap.statusStripLine = "Direct Target: " + code + "  |  Pick Fighter & Press START to Connect";
						else
							snap.statusStripLine = "Direct 1v1  |  Press START to Enter Connect Code";
					}
				}

				m_overlayStatusStore.Update(std::move(snap));
			}

			bool WantsStatusStripOverlay() const noexcept
			{
				return m_overlayStatusStore.WantsStatusStrip();
			}

			void RenderOnlineStatusStrip(const smash4_online::OverlayViewport& vp, ImDrawList* fg, ImFont* font)
			{
				if (!fg || !font || !WantsStatusStripOverlay())
					return;
				const auto snap = m_overlayStatusStore.Read();
				if (!snap.wantsStatusStrip || snap.statusStripLine.empty())
					return;
				const float gw = (vp.present_w > 0.0f) ? vp.present_w : vp.window_w;
				const float gh = (vp.present_h > 0.0f) ? vp.present_h : vp.window_h;
				const float gx = vp.present_x;
				const float gy = vp.present_y;
				if (gw <= 1.0f || gh <= 1.0f)
					return;

				const float sc = std::max(0.6f, gh / 1080.0f);
				const float fontSz = 18.0f * sc;
				const ImVec2 tsz = font->CalcTextSizeA(fontSz, FLT_MAX, 0.0f, snap.statusStripLine.c_str());
				const float padX = 18.0f * sc;
				const float padY = 8.0f * sc;
				const float pw = tsz.x + padX * 2.0f;
				const float ph = tsz.y + padY * 2.0f;
				const float x0 = std::round(gx + (gw - pw) * 0.5f);
				const float y0 = std::round(gy + gh * 0.945f - ph);

				fg->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + ph), static_cast<ImU32>(snap.cardFillSoft), 6.0f * sc);
				fg->AddRect(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + ph), static_cast<ImU32>(snap.cardBorder), 6.0f * sc, 0, 1.0f);
				fg->AddText(font, fontSz, ImVec2(std::round(x0 + padX), std::round(y0 + padY)),
					static_cast<ImU32>(snap.textPrimary), snap.statusStripLine.c_str());
			}

			void RenderInGameModal(const smash4_online::OverlayViewport& vp, ImDrawList* fg)
			{
				InGameModalKind kind = InGameModalKind::None;
				std::string errMsg;
				std::vector<std::string> recentCodes;
				char inputBuf[sizeof(m_modalInputBuf)]{};
				{
					std::lock_guard lk(m_modalMtx);
					kind = m_modalKind;
					errMsg = m_modalError;
					recentCodes = m_recentDirectCodes;
					std::memcpy(inputBuf, m_modalInputBuf, sizeof(inputBuf));
					inputBuf[sizeof(inputBuf) - 1u] = '\0';
				}
				if (kind == InGameModalKind::None)
					return;

				const auto statusSnap = m_overlayStatusStore.Read();
				const float gw = (vp.present_w > 0.0f) ? vp.present_w : vp.window_w;
				const float gh = (vp.present_h > 0.0f) ? vp.present_h : vp.window_h;
				const float gx = vp.present_x;
				const float gy = vp.present_y;
				const float sc = std::max(0.65f, gh / 1080.0f);

				if (fg)
					fg->AddRectFilled(ImVec2(gx, gy), ImVec2(gx + gw, gy + gh), IM_COL32(6, 7, 11, 138));

				const float winW = std::clamp(gw * 0.36f, 380.0f * sc, 540.0f * sc);
				ImGui::SetNextWindowPos(ImVec2(gx + gw * 0.5f, gy + gh * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
				ImGui::SetNextWindowSize(ImVec2(winW, 0.0f), ImGuiCond_Always);
				ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * sc);
				ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f * sc, 18.0f * sc));
				ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.08f, 0.09f, 0.12f, 0.96f));
				ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.32f, 0.36f, 0.44f, 0.80f));

				constexpr ImGuiWindowFlags flags =
					ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
					ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

				if (kind == InGameModalKind::DirectCode)
				{
					if (ImGui::Begin("Direct 1v1 Connect##4GloryDirect", nullptr, flags))
					{
						ImGui::TextUnformatted("Enter opponent Connect Code (e.g. ABCD#123):");
						ImGui::Spacing();
						ImGui::SetNextItemWidth(-1.0f);
						const bool enterPressed = ImGui::InputText("##DirectCodeInput", inputBuf, sizeof(inputBuf),
							ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_EnterReturnsTrue);
						if (ImGui::IsItemEdited())
						{
							std::lock_guard lk(m_modalMtx);
							std::memcpy(m_modalInputBuf, inputBuf, sizeof(m_modalInputBuf));
							m_modalInputBuf[sizeof(m_modalInputBuf) - 1u] = '\0';
						}
						if (!errMsg.empty())
						{
							ImGui::Spacing();
							ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.42f, 1.0f), "%s", errMsg.c_str());
						}
						ImGui::Spacing();
						if (enterPressed || ImGui::Button("Connect", ImVec2(130.0f * sc, 34.0f * sc)))
						{
							m_pendingModalActions.Enqueue(PendingModalActionKind::DirectConnectCode, std::string(inputBuf));
						}
						ImGui::SameLine();
						if (ImGui::Button("Cancel (Esc / B)", ImVec2(145.0f * sc, 34.0f * sc)) ||
						    ImGui::IsKeyPressed(ImGuiKey_Escape))
						{
							m_pendingModalActions.Enqueue(PendingModalActionKind::CloseModal);
						}

						if (!recentCodes.empty())
						{
							ImGui::Spacing();
							ImGui::Separator();
							ImGui::TextUnformatted("Recent Connect Codes:");
							const size_t maxShow = std::min<size_t>(6u, recentCodes.size());
							for (size_t i = 0u; i < maxShow; ++i)
							{
								if (i > 0u && (i % 3u) != 0u)
									ImGui::SameLine();
								if (ImGui::Button(recentCodes[i].c_str(), ImVec2(110.0f * sc, 28.0f * sc)))
								{
									m_pendingModalActions.Enqueue(PendingModalActionKind::DirectConnectCode, recentCodes[i]);
								}
							}
						}
					}
					ImGui::End();
				}
				else if (kind == InGameModalKind::RoomCode)
				{
					if (ImGui::Begin("4Glory Room (2-4P)##4GloryRoom", nullptr, flags))
					{
						if (statusSnap.inLiveRoom && !statusSnap.liveRoomCode.empty())
						{
							ImGui::Text("Room Code: %s  (%u/%u players)",
								statusSnap.liveRoomCode.c_str(),
								statusSnap.liveRoomPlayers,
								statusSnap.liveRoomMaxPlayers);
							ImGui::Spacing();
							if (ImGui::Button("Copy Code", ImVec2(120.0f * sc, 32.0f * sc)))
								ImGui::SetClipboardText(statusSnap.liveRoomCode.c_str());
							ImGui::SameLine();
							if (ImGui::Button("Pick Fighter", ImVec2(130.0f * sc, 32.0f * sc)) ||
							    ImGui::IsKeyPressed(ImGuiKey_Escape))
								m_pendingModalActions.Enqueue(PendingModalActionKind::CloseModal);
						}
						else
						{
							if (ImGui::Button("Create Public Room (4P)", ImVec2(-1.0f, 36.0f * sc)))
							{
								m_pendingModalActions.Enqueue(PendingModalActionKind::CreatePublicRoom);
							}
							ImGui::Spacing();
							ImGui::Separator();
							ImGui::Spacing();
							ImGui::TextUnformatted("Or join by Room Code:");
							ImGui::SetNextItemWidth(-1.0f);
							const bool enterPressed = ImGui::InputText("##RoomCodeInput", inputBuf, sizeof(inputBuf),
								ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_EnterReturnsTrue);
							if (ImGui::IsItemEdited())
							{
								std::lock_guard lk(m_modalMtx);
								std::memcpy(m_modalInputBuf, inputBuf, sizeof(m_modalInputBuf));
								m_modalInputBuf[sizeof(m_modalInputBuf) - 1u] = '\0';
							}
							if (!errMsg.empty())
							{
								ImGui::Spacing();
								ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.42f, 1.0f), "%s", errMsg.c_str());
							}
							ImGui::Spacing();
							if (enterPressed || ImGui::Button("Join Room", ImVec2(130.0f * sc, 34.0f * sc)))
							{
								m_pendingModalActions.Enqueue(PendingModalActionKind::JoinRoomCode, TrimAscii(inputBuf));
							}
							ImGui::SameLine();
							if (ImGui::Button("Close (Esc / B)", ImVec2(140.0f * sc, 34.0f * sc)) ||
							    ImGui::IsKeyPressed(ImGuiKey_Escape))
							{
								m_pendingModalActions.Enqueue(PendingModalActionKind::CloseModal);
							}
						}
					}
					ImGui::End();
				}

				ImGui::PopStyleColor(2);
				ImGui::PopStyleVar(2);
			}

			WiiuNetTransportBridge m_transport;
			GuestTransitionGlue m_glue;
			CemuPoyoSmash4Host m_host;
			smash4_online::OnlineSession m_session;
			NonBlockingMmSocket m_mmSock;
			GameplayPortReservation m_portRes;
			smash4_online::OverlayViewport m_lastViewport{};
			std::string m_mmHost = kDefaultMmHost;
			uint16_t m_mmPort = kDefaultMmPort;
			std::string m_relayHost;
			uint16_t m_relayPort = 0u;
			std::string m_region = "us-east";
			uint16_t m_maxPingMs = 120u;
			bool m_relayOnly = false;
			uint64_t m_clientId = 1ull;
			uint64_t m_frameTickCount = 0u;
			std::atomic<bool> m_armed{ false };
			bool m_rumbleDisabled = true;
			bool m_queueSubmittedForSearch = false;
			bool m_ipcAutoStartRoomHost = false;
			uint64_t m_roomCreatedAtMs = 0u;
			uint64_t m_lastRoomStartTryMs = 0u;
			uint32_t m_lastArmedLaunchMatchId = 0u;
			bool m_hookOpenViewInstalled = false;
			bool m_hookMenuBtnSeqUpdateInstalled = false;
			bool m_hookMenuViewUpdateInstalled = false;
			bool m_hookMenuSetActiveInstalled = false;
			bool m_hookMenuOnDecideInstalled = false;
			size_t m_lastFlushedReplaySize = 0u;
			uint64_t m_lastFlushedReplayHash = 0u;
			std::string m_lastFlushedReplayPath;
			int32_t m_lastRecordedReplayFrame = -1;

			struct PendingSaveRestore
			{
				uint8_t* guestPtr = nullptr;
				std::vector<std::pair<size_t, std::vector<uint8_t>>> spans;
			};
			std::mutex m_saveRestoreMtx;
			std::unordered_map<const void*, PendingSaveRestore> m_pendingSaveRestores;
			smash4_online::persistence::SavedCssPick m_savedCssPick{};
			bool m_hasSavedCssPick = false;
			bool m_pendingSaveCssPick = false;
			bool m_seededCssSlot = false;
			std::vector<std::string> m_recentDirectCodes;

			PendingModalActionQueue m_pendingModalActions;
			OverlayStatusSnapshotStore m_overlayStatusStore;
			mutable std::mutex m_modalMtx;
			InGameModalKind m_modalKind = InGameModalKind::None;
			char m_modalInputBuf[32]{};
			std::string m_modalError;
			std::string m_activeDirectCode;
			bool m_directAutoCreatePending = false;
			uint64_t m_searchStartMs = 0u;
			uint64_t m_lastStatusWriteFrame = 0u;
			std::string m_lastStatusSignature;
			std::string m_lastIpcRequestId;
			std::string m_lastIpcRequestResult;
			std::string m_lastIpcRequestMessage;
			bool m_prevGcModalB = false;
			bool m_prevGcStart = false;
			bool m_prevGcZ = false;
		};
	} // namespace

	bool IsEnabledByLaunchConfig() noexcept
	{
		return LaunchSettings::IsForGloryEnabled();
	}

	OnlinePlugin::IPlugin* GetPlugin()
	{
		static ForGloryOnlinePluginImpl s_instance;
		return &s_instance;
	}
} // namespace ForGloryOnline
