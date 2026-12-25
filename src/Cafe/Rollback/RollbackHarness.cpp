#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Rollback/BrawlOnlineBridge.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackGameOpt.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cemu/Logging/CemuLogging.h"
#include "Common/socket.h"
#include "config/LaunchSettings.h"
#include "gui/interface/WindowSystem.h"
#include "input/InputManager.h"

#include <fmt/format.h>
#include <openssl/sha.h>
#include <picojson.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__linux__) || defined(__APPLE__)
#include <arpa/inet.h>
#include <netinet/tcp.h>
#endif

namespace RollbackHarness
{
	namespace
	{
		constexpr uint64_t kMaxMemTransfer = 16ULL * 1024 * 1024;
#if defined(MSG_NOSIGNAL)
		constexpr int kSendFlags = MSG_NOSIGNAL;
#else
		constexpr int kSendFlags = 0;
#endif

		std::atomic<bool> g_running{ false };
		std::atomic<bool> g_quitAfterReply{ false };
		intptr_t g_listenSock = -1;
		std::atomic<intptr_t> g_clientSock{ -1 };
		std::thread g_serverThread;
		std::mutex g_lifecycleMtx;

		// ---- Base64 encode/decode (RFC 4648) ----
		std::string Base64Encode(const uint8_t* data, size_t len)
		{
			static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
			std::string out;
			out.reserve(((len + 2) / 3) * 4);
			for (size_t i = 0; i < len; i += 3)
			{
				const uint32_t a = data[i];
				const uint32_t b = (i + 1 < len) ? data[i + 1] : 0;
				const uint32_t c = (i + 2 < len) ? data[i + 2] : 0;
				const uint32_t triple = (a << 16) | (b << 8) | c;
				out.push_back(kTab[(triple >> 18) & 0x3F]);
				out.push_back(kTab[(triple >> 12) & 0x3F]);
				out.push_back((i + 1 < len) ? kTab[(triple >> 6) & 0x3F] : '=');
				out.push_back((i + 2 < len) ? kTab[triple & 0x3F] : '=');
			}
			return out;
		}

		bool Base64Decode(std::string_view in, std::vector<uint8_t>& out)
		{
			static const std::array<int8_t, 256> kDec = [] {
				std::array<int8_t, 256> t{};
				t.fill(-1);
				const char* s = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
				for (int i = 0; i < 64; ++i)
					t[static_cast<uint8_t>(s[i])] = static_cast<int8_t>(i);
				return t;
			}();
			out.clear();
			uint32_t buf = 0;
			int bits = 0;
			for (char ch : in)
			{
				if (ch == '=' || ch == '\r' || ch == '\n' || ch == ' ')
					continue;
				const int8_t v = kDec[static_cast<uint8_t>(ch)];
				if (v < 0)
					return false;
				buf = (buf << 6) | static_cast<uint32_t>(v);
				bits += 6;
				if (bits >= 8)
				{
					bits -= 8;
					out.push_back(static_cast<uint8_t>((buf >> bits) & 0xFF));
				}
			}
			return true;
		}

		// ---- Minimal PNG writer using zlib (already linked by CemuCafe) ----
		void AppendBe32(std::vector<uint8_t>& dst, uint32_t v)
		{
			dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
			dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
			dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
			dst.push_back(static_cast<uint8_t>(v & 0xFF));
		}

		void AppendPngChunk(std::vector<uint8_t>& dst, const char type[4], const uint8_t* payload, size_t len)
		{
			AppendBe32(dst, static_cast<uint32_t>(len));
			const size_t typePos = dst.size();
			dst.insert(dst.end(), type, type + 4);
			if (len > 0)
				dst.insert(dst.end(), payload, payload + len);
			const uint32_t crc = static_cast<uint32_t>(::crc32(0L, dst.data() + typePos, static_cast<uInt>(4 + len)));
			AppendBe32(dst, crc);
		}

		bool WriteRgbImageFile(const std::string& path, const std::vector<uint8_t>& rgb, int w, int h)
		{
			if (w <= 0 || h <= 0 || rgb.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 3)
				return false;
			fs::path fp(path);
			std::error_code ec;
			if (fp.has_parent_path())
				fs::create_directories(fp.parent_path(), ec);

			// PPM output if requested explicitly
			if (fp.extension() == ".ppm")
			{
				FILE* f = std::fopen(path.c_str(), "wb");
				if (!f)
					return false;
				std::fprintf(f, "P6\n%d %d\n255\n", w, h);
				std::fwrite(rgb.data(), 1, static_cast<size_t>(w) * h * 3, f);
				std::fclose(f);
				return true;
			}

			// PNG output (8-bit RGB, filter type 0 per scanline)
			const size_t stride = static_cast<size_t>(w) * 3;
			std::vector<uint8_t> raw(static_cast<size_t>(h) * (1 + stride));
			for (int y = 0; y < h; ++y)
			{
				raw[static_cast<size_t>(y) * (1 + stride)] = 0;
				std::memcpy(raw.data() + static_cast<size_t>(y) * (1 + stride) + 1,
				            rgb.data() + static_cast<size_t>(y) * stride, stride);
			}
			uLongf compLen = ::compressBound(static_cast<uLong>(raw.size()));
			std::vector<uint8_t> comp(compLen);
			if (::compress2(comp.data(), &compLen, raw.data(), static_cast<uLong>(raw.size()), 1) != Z_OK)
				return false;
			comp.resize(compLen);

			std::vector<uint8_t> png;
			png.reserve(comp.size() + 128);
			static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
			png.insert(png.end(), kSig, kSig + 8);
			uint8_t ihdr[13]{};
			ihdr[0] = static_cast<uint8_t>((w >> 24) & 0xFF);
			ihdr[1] = static_cast<uint8_t>((w >> 16) & 0xFF);
			ihdr[2] = static_cast<uint8_t>((w >> 8) & 0xFF);
			ihdr[3] = static_cast<uint8_t>(w & 0xFF);
			ihdr[4] = static_cast<uint8_t>((h >> 24) & 0xFF);
			ihdr[5] = static_cast<uint8_t>((h >> 16) & 0xFF);
			ihdr[6] = static_cast<uint8_t>((h >> 8) & 0xFF);
			ihdr[7] = static_cast<uint8_t>(h & 0xFF);
			ihdr[8] = 8; // bit depth
			ihdr[9] = 2; // RGB
			AppendPngChunk(png, "IHDR", ihdr, sizeof(ihdr));
			AppendPngChunk(png, "IDAT", comp.data(), comp.size());
			AppendPngChunk(png, "IEND", nullptr, 0);

			std::ofstream ofs(fp, std::ios::binary | std::ios::trunc);
			if (!ofs)
				return false;
			ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
			return ofs.good();
		}

		// ---- JSON argument helpers ----
		const picojson::value* FindArg(const picojson::object& o, const char* key)
		{
			auto it = o.find(key);
			if (it == o.end() || it->second.is<picojson::null>())
				return nullptr;
			return &it->second;
		}

		std::optional<uint64_t> ParseU64(const picojson::value& v)
		{
			if (v.is<double>())
			{
				const double d = v.get<double>();
				if (d < 0.0 || d != std::floor(d))
					return std::nullopt;
				return static_cast<uint64_t>(d);
			}
			if (v.is<std::string>())
			{
				const std::string& s = v.get<std::string>();
				char* end = nullptr;
				const unsigned long long val = std::strtoull(s.c_str(), &end, 0);
				if (end && *end == '\0' && !s.empty())
					return static_cast<uint64_t>(val);
			}
			return std::nullopt;
		}

		std::string GetStrArg(const picojson::object& o, const char* key, const std::string& def = "")
		{
			const auto* v = FindArg(o, key);
			return (v && v->is<std::string>()) ? v->get<std::string>() : def;
		}

		double GetNumArg(const picojson::object& o, const char* key, double def = 0.0)
		{
			const auto* v = FindArg(o, key);
			return (v && v->is<double>()) ? v->get<double>() : def;
		}

		bool GetBoolArg(const picojson::object& o, const char* key, bool def = false)
		{
			const auto* v = FindArg(o, key);
			return (v && v->is<bool>()) ? v->get<bool>() : def;
		}

		// Accept both "gc" and "gc_mode" so Python HarnessClient (which sends "gc_mode")
		// and legacy callers (which send "gc") both select GC mode cleanly.
		bool GetGcModeArg(const picojson::object& o, bool def = false)
		{
			const auto* vGc = FindArg(o, "gc");
			const auto* vGcMode = FindArg(o, "gc_mode");
			std::optional<bool> gcOpt = (vGc && vGc->is<bool>()) ? std::optional<bool>(vGc->get<bool>()) : std::nullopt;
			std::optional<bool> gcModeOpt = (vGcMode && vGcMode->is<bool>()) ? std::optional<bool>(vGcMode->get<bool>()) : std::nullopt;
			const std::string kindStr = GetStrArg(o, "device_kind");
			const VirtualDeviceKind kind = kindStr.empty() ? VirtualDeviceKind::None : ParseVirtualDeviceKind(kindStr);
			return ResolveGcModeFlag(gcOpt, gcModeOpt, kind, def);
		}

		uint8_t GetWpadDevTypeArg(const picojson::object& o, uint8_t def = kVctrlWpadUrcc)
		{
			const auto* v = FindArg(o, "dev_type");
			if (!v)
				return def;
			if (v->is<double>())
				return static_cast<uint8_t>(std::clamp(static_cast<int>(v->get<double>()), 0, 255));
			if (v->is<std::string>())
				return ParseWpadDevTypeName(v->get<std::string>(), def);
			return def;
		}

		VirtualScriptClock GetScriptClockArg(const picojson::object& o, VirtualScriptClock def = VirtualScriptClock::Auto)
		{
			const std::string c = GetStrArg(o, "clock");
			if (c == "sim" || c == "sim_frame") return VirtualScriptClock::SimFrame;
			if (c == "boot" || c == "boot_frame") return VirtualScriptClock::BootFrame;
			if (c == "auto") return VirtualScriptClock::Auto;
			return def;
		}

		int ResolveWxKeyCodeFromArg(const picojson::object& o)
		{
			const auto* kv = FindArg(o, "key");
			if (!kv)
				return 0;
			if (kv->is<double>())
				return static_cast<int>(kv->get<double>());
			if (!kv->is<std::string>())
				return 0;
			const std::string& s = kv->get<std::string>();
			if (s.size() == 1u)
				return static_cast<unsigned char>(s[0]);
			if (s == "Backspace" || s == "BACKSPACE") return 8;
			if (s == "Tab" || s == "TAB") return 9;
			if (s == "Enter" || s == "ENTER" || s == "Return" || s == "RETURN") return 13;
			if (s == "Escape" || s == "ESCAPE" || s == "Esc" || s == "ESC") return 27;
			if (s == "Space" || s == "SPACE") return 32;
			if (s == "Delete" || s == "DELETE") return 127;
			if (s == "Shift" || s == "SHIFT") return 306;
			if (s == "Alt" || s == "ALT") return 307;
			if (s == "Ctrl" || s == "CTRL" || s == "Control") return 308;
			if (s == "End" || s == "END") return 312;
			if (s == "Home" || s == "HOME") return 313;
			if (s == "Left" || s == "LEFT") return 314;
			if (s == "Up" || s == "UP") return 315;
			if (s == "Right" || s == "RIGHT") return 316;
			if (s == "Down" || s == "DOWN") return 317;
			if (s == "Insert" || s == "INSERT") return 322;
			if (s == "PageUp" || s == "PAGEUP") return 366;
			if (s == "PageDown" || s == "PAGEDOWN") return 367;
			if (s == "KeypadEnter" || s == "NUMPAD_ENTER") return 370;
			return 0;
		}

		// Safe read-only guest RAM helpers for vctrl_probe_state (never writes guest memory).
		bool ProbeReadU8(uint32_t va, uint8_t& out) noexcept
		{
			if (!memory_isAddressRangeAccessible(va, 1u))
				return false;
			const auto* p = static_cast<const uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(va));
			if (!p)
				return false;
			out = *p;
			return true;
		}

		bool ProbeReadBE16(uint32_t va, uint16_t& out) noexcept
		{
			if (!memory_isAddressRangeAccessible(va, 2u))
				return false;
			const auto* p = static_cast<const uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(va));
			if (!p)
				return false;
			out = static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | p[1]);
			return true;
		}

		bool ProbeReadBE32(uint32_t va, uint32_t& out) noexcept
		{
			if (!memory_isAddressRangeAccessible(va, 4u))
				return false;
			const auto* p = static_cast<const uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(va));
			if (!p)
				return false;
			out = (static_cast<uint32_t>(p[0]) << 24u) |
			      (static_cast<uint32_t>(p[1]) << 16u) |
			      (static_cast<uint32_t>(p[2]) << 8u) |
			      static_cast<uint32_t>(p[3]);
			return true;
		}

		float ProbeBitsToFloat(uint32_t bits) noexcept
		{
			float f = 0.0f;
			std::memcpy(&f, &bits, sizeof(f));
			return std::isfinite(f) ? f : 0.0f;
		}

		void BuildVctrlProbeState(picojson::object& res)
		{
			// Verified USA v304 cross_f.rpx guest RAM addresses (read-only ground truth)
			constexpr uint32_t kVaAppState = 0x10488240u;
			constexpr uint32_t kVaCssSelectionBlock = 0x1048BDCCu;
			constexpr uint32_t kCssSlotStride = 0x80u;
			constexpr uint32_t kVaMatchPlayerSetupBase = 0x10472888u;
			constexpr uint32_t kMatchPlayerSetupStride = 0x3A0u;
			constexpr uint32_t kVaBattleMapperPtr = 0x102F7038u;
			constexpr uint32_t kVaFighterManagerPtr = 0x102F7024u;

			res["boot_frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
			res["sim_frame"] = picojson::value(static_cast<double>(Rollback::GetSimFrame()));
			res["rollback_active"] = picojson::value(Rollback::IsActive());
			res["net_connected"] = picojson::value(Rollback::IsNetConnected());
			res["local_player_slot"] = picojson::value(static_cast<double>(Rollback::GetLocalPlayerSlot()));
			res["active_slot_mask"] = picojson::value(static_cast<double>(Rollback::GetNetActiveSlotMask()));
			res["gc_slot_mask"] = picojson::value(static_cast<double>(Rollback::GetGCModeSlotMask()));
			res["vctrl_active"] = picojson::value(IsVirtualControllerActive());

			// 1. appState + 0xB58[0..7] (padSlot, nametagIdx)
			picojson::array appPads;
			for (uint32_t s = 0u; s < 8u; ++s)
			{
				picojson::object o;
				o["slot"] = picojson::value(static_cast<double>(s));
				uint8_t padSlot = 0xFFu, tagIdx = 120u;
				if (ProbeReadU8(kVaAppState + 0xB58u + s * 12u + 0u, padSlot))
					o["pad_slot"] = picojson::value(static_cast<double>(static_cast<int8_t>(padSlot)));
				if (ProbeReadU8(kVaAppState + 0xB58u + s * 12u + 1u, tagIdx))
					o["nametag_idx"] = picojson::value(static_cast<double>(tagIdx));
				appPads.push_back(picojson::value(o));
			}
			res["app_state_pads"] = picojson::value(appPads);

			// 2. LocalCssBlock + 0x4AC[0..7], +0x4BC[0..7], +0x459, and per-slot fighter/costume/kind
			picojson::object cssObj;
			picojson::array css4ac;
			picojson::array css4bc;
			picojson::array cssSlots;
			for (uint32_t s = 0u; s < 8u; ++s)
			{
				uint8_t v4ac = 0xFFu, v4bc = 0xFFu;
				(void)ProbeReadU8(kVaCssSelectionBlock + 0x4ACu + s, v4ac);
				(void)ProbeReadU8(kVaCssSelectionBlock + 0x4BCu + s, v4bc);
				css4ac.push_back(picojson::value(static_cast<double>(static_cast<int8_t>(v4ac))));
				css4bc.push_back(picojson::value(static_cast<double>(static_cast<int8_t>(v4bc))));

				picojson::object cs;
				cs["slot"] = picojson::value(static_cast<double>(s));
				uint8_t fid = 0xFFu, cid = 0u, kind = 1u;
				const uint32_t sb = kVaCssSelectionBlock + s * kCssSlotStride;
				(void)ProbeReadU8(sb + 0x18u + 0x02u, fid);
				(void)ProbeReadU8(sb + 0x18u + 0x04u, cid);
				(void)ProbeReadU8(sb + 0x18u + 0x06u, kind);
				cs["fighter_id"] = picojson::value(static_cast<double>(fid));
				cs["costume_id"] = picojson::value(static_cast<double>(cid));
				cs["player_kind"] = picojson::value(static_cast<double>(kind));
				cssSlots.push_back(picojson::value(cs));
			}
			uint8_t handicap459 = 0u;
			(void)ProbeReadU8(kVaCssSelectionBlock + 0x459u, handicap459);
			cssObj["pad_slots_4ac"] = picojson::value(css4ac);
			cssObj["pcr_pad_slots_4bc"] = picojson::value(css4bc);
			cssObj["handicap_mode_459"] = picojson::value(static_cast<double>(handicap459));
			cssObj["slots"] = picojson::value(cssSlots);
			res["css_block"] = picojson::value(cssObj);

			// 3. MatchPlayerSetup[0..7] (+0x02 kind, +0x05 stock, +0x06 costume, +0x09 padSlot, +0x26 kcIdx, +0xE6/+0xE8 nametag)
			picojson::array mpArr;
			for (uint32_t s = 0u; s < 8u; ++s)
			{
				const uint32_t mp = kVaMatchPlayerSetupBase + s * kMatchPlayerSetupStride;
				picojson::object o;
				o["slot"] = picojson::value(static_cast<double>(s));
				uint8_t kind = 2u, stock = 0u, cost = 0u, padSlot = 0xFFu, kcIdx = 120u, hasTag = 0u;
				(void)ProbeReadU8(mp + 0x02u, kind);
				(void)ProbeReadU8(mp + 0x05u, stock);
				(void)ProbeReadU8(mp + 0x06u, cost);
				(void)ProbeReadU8(mp + 0x09u, padSlot);
				(void)ProbeReadU8(mp + 0x26u, kcIdx);
				(void)ProbeReadU8(mp + 0xE6u, hasTag);
				o["kind"] = picojson::value(static_cast<double>(kind));
				o["stock_count"] = picojson::value(static_cast<double>(stock));
				o["costume_id"] = picojson::value(static_cast<double>(cost));
				o["pad_slot"] = picojson::value(static_cast<double>(static_cast<int8_t>(padSlot)));
				o["keyconfig_idx"] = picojson::value(static_cast<double>(kcIdx));
				o["has_nametag"] = picojson::value(hasTag != 0u);
				std::string tagAscii;
				if (hasTag != 0u)
				{
					for (uint32_t i = 0u; i < 10u; ++i)
					{
						uint16_t ch = 0u;
						if (!ProbeReadBE16(mp + 0xE8u + i * 2u, ch) || ch == 0u)
							break;
						tagAscii.push_back((ch >= 0x20u && ch < 0x7Fu) ? static_cast<char>(ch) : '?');
					}
				}
				o["nametag"] = picojson::value(tagAscii);
				mpArr.push_back(picojson::value(o));
			}
			res["match_player_setup"] = picojson::value(mpArr);

			// 4. BattleMapper live 60B KeyConfig[0..7], +0x2C8 action9_mask[0..7], +0x2F4 bound_pad_slot[0..7]
			picojson::object bmObj;
			uint32_t bmPtr = 0u;
			(void)ProbeReadBE32(kVaBattleMapperPtr, bmPtr);
			bmObj["ptr"] = picojson::value(fmt::format("0x{:08x}", bmPtr));
			picojson::array bmSlots;
			if (bmPtr >= 0x10000000u && memory_isAddressRangeAccessible(bmPtr, 0x314u))
			{
				for (uint32_t s = 0u; s < 8u; ++s)
				{
					picojson::object so;
					so["slot"] = picojson::value(static_cast<double>(s));
					uint32_t a9 = 0u, boundPad = 0u;
					(void)ProbeReadBE32(bmPtr + 0x2C8u + s * 4u, a9);
					(void)ProbeReadBE32(bmPtr + 0x2F4u + s * 4u, boundPad);
					so["action9_mask"] = picojson::value(fmt::format("0x{:08x}", a9));
					so["bound_pad_slot"] = picojson::value(static_cast<double>(boundPad));
					const uint32_t kcVa = bmPtr + s * 60u;
					const auto* kcPtr = static_cast<const uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(kcVa));
					if (kcPtr && memory_isAddressRangeAccessible(kcVa, 60u))
					{
						std::string hex;
						hex.reserve(120);
						for (size_t i = 0u; i < 60u; ++i)
							hex += fmt::format("{:02x}", kcPtr[i]);
						so["keyconfig_hex"] = picojson::value(hex);
						picojson::array gcArr;
						for (size_t i = 0u; i < 12u; ++i)
							gcArr.push_back(picojson::value(static_cast<double>(kcPtr[i])));
						picojson::array proArr;
						for (size_t i = 0u; i < 13u; ++i)
							proArr.push_back(picojson::value(static_cast<double>(kcPtr[0x21u + i])));
						picojson::array clArr;
						for (size_t i = 0u; i < 13u; ++i)
							clArr.push_back(picojson::value(static_cast<double>(kcPtr[0x2Eu + i])));
						so["gc_slice"] = picojson::value(gcArr);
						so["pro_slice"] = picojson::value(proArr);
						so["classic_slice"] = picojson::value(clArr);
						so["ab_smash_byte"] = picojson::value(static_cast<double>(kcPtr[0x3Bu]));
					}
					bmSlots.push_back(picojson::value(so));
				}
			}
			bmObj["slots"] = picojson::value(bmSlots);
			res["battle_mapper"] = picojson::value(bmObj);

			// 5. FighterManager live fighter ActionState & posture [0..slotCount-1]
			picojson::object fmObj;
			uint32_t fmPtr = 0u;
			(void)ProbeReadBE32(kVaFighterManagerPtr, fmPtr);
			fmObj["mgr_ptr"] = picojson::value(fmt::format("0x{:08x}", fmPtr));
			uint32_t slotCount = 0u;
			picojson::array fighterArr;
			if (fmPtr >= 0x10000000u && memory_isAddressRangeAccessible(fmPtr, 0x48u))
			{
				(void)ProbeReadBE32(fmPtr + 0x18u, slotCount);
				slotCount = std::min<uint32_t>(slotCount, 8u);
				for (uint32_t s = 0u; s < slotCount; ++s)
				{
					picojson::object fo;
					fo["slot"] = picojson::value(static_cast<double>(s));
					uint32_t entry = 0u;
					(void)ProbeReadBE32(fmPtr + 0x24u + s * 4u, entry);
					fo["entry_ptr"] = picojson::value(fmt::format("0x{:08x}", entry));
					if (entry >= 0x10000000u && memory_isAddressRangeAccessible(entry + 0xDC0u, 16u))
					{
						uint8_t subIdx = 0u, stateByte = 0u;
						(void)ProbeReadU8(entry + 0x14E9u, subIdx);
						if (subIdx >= 4u) subIdx = 0u;
						(void)ProbeReadU8(entry + 0x14EFu, stateByte);
						fo["sub_idx"] = picojson::value(static_cast<double>(subIdx));
						fo["state_byte"] = picojson::value(static_cast<double>(stateByte));
						uint32_t fighter = 0u;
						(void)ProbeReadBE32(entry + 0xDC0u + subIdx * 4u, fighter);
						fo["fighter_ptr"] = picojson::value(fmt::format("0x{:08x}", fighter));
						if (fighter >= 0x10000000u)
						{
							uint32_t bObj = 0u, stMod = 0u, actionState = 0xFFFFFFFFu;
							if (ProbeReadBE32(fighter + 0x28u, bObj) && bObj >= 0x10000000u &&
							    ProbeReadBE32(bObj + 0x20u, stMod) && stMod >= 0x10000000u &&
							    ProbeReadBE32(stMod + 0x48u, actionState))
							{
								fo["action_state"] = picojson::value(static_cast<double>(actionState));
							}
							uint32_t modAcc = 0u, posture = 0u;
							if (ProbeReadBE32(fighter + 0x0Cu, modAcc) && modAcc >= 0x10000000u &&
							    ProbeReadBE32(modAcc + 0x18u, posture) && posture >= 0x10000000u)
							{
								uint32_t bx = 0u, by = 0u, bz = 0u, blr = 0u;
								if (ProbeReadBE32(posture + 0x1Cu, bx) &&
								    ProbeReadBE32(posture + 0x20u, by) &&
								    ProbeReadBE32(posture + 0x24u, bz) &&
								    ProbeReadBE32(posture + 0x60u, blr))
								{
									fo["pos_x"] = picojson::value(static_cast<double>(ProbeBitsToFloat(bx)));
									fo["pos_y"] = picojson::value(static_cast<double>(ProbeBitsToFloat(by)));
									fo["pos_z"] = picojson::value(static_cast<double>(ProbeBitsToFloat(bz)));
									fo["lr"] = picojson::value(static_cast<double>(ProbeBitsToFloat(blr)));
								}
							}
						}
					}
					fighterArr.push_back(picojson::value(fo));
				}
			}
			fmObj["slot_count"] = picojson::value(static_cast<double>(slotCount));
			fmObj["slots"] = picojson::value(fighterArr);
			res["fighters"] = picojson::value(fmObj);
		}

		uint32_t ParseButtonSpec(const picojson::value* v, bool gcMode)
		{
			if (!v)
				return 0;
			if (v->is<double>())
				return static_cast<uint32_t>(v->get<double>());
			auto mapName = [&](const std::string& tok) -> uint32_t {
				if (gcMode)
				{
					if (tok == "A") return GameCube::BTN_A;
					if (tok == "B") return GameCube::BTN_B;
					if (tok == "X") return GameCube::BTN_X;
					if (tok == "Y") return GameCube::BTN_Y;
					if (tok == "Z") return GameCube::BTN_Z;
					if (tok == "L") return GameCube::BTN_L;
					if (tok == "R") return GameCube::BTN_R;
					if (tok == "START" || tok == "PLUS") return GameCube::BTN_START;
					if (tok == "UP") return GameCube::BTN_UP;
					if (tok == "DOWN") return GameCube::BTN_DOWN;
					if (tok == "LEFT") return GameCube::BTN_LEFT;
					if (tok == "RIGHT") return GameCube::BTN_RIGHT;
					return 0;
				}
				if (tok == "A") return 0x8000u;
				if (tok == "B") return 0x4000u;
				if (tok == "X") return 0x2000u;
				if (tok == "Y") return 0x1000u;
				if (tok == "LEFT") return 0x0800u;
				if (tok == "RIGHT") return 0x0400u;
				if (tok == "UP") return 0x0200u;
				if (tok == "DOWN") return 0x0100u;
				if (tok == "ZL") return 0x0080u;
				if (tok == "ZR") return 0x0040u;
				if (tok == "L") return 0x0020u;
				if (tok == "R" || tok == "Z") return 0x0010u;
				if (tok == "PLUS" || tok == "START") return 0x0008u;
				if (tok == "MINUS" || tok == "SELECT") return 0x0004u;
				return 0;
			};
			uint32_t mask = 0;
			if (v->is<std::string>())
			{
				const std::string& s = v->get<std::string>();
				size_t pos = 0;
				while (pos < s.size())
				{
					size_t comma = s.find(',', pos);
					std::string tok = (comma == std::string::npos) ? s.substr(pos) : s.substr(pos, comma - pos);
					mask |= mapName(tok);
					if (comma == std::string::npos)
						break;
					pos = comma + 1;
				}
			}
			else if (v->is<picojson::array>())
			{
				for (const auto& item : v->get<picojson::array>())
				{
					if (item.is<std::string>())
						mask |= mapName(item.get<std::string>());
				}
			}
			return mask;
		}

		VirtualPadSpec ParsePadSpecFromObject(const picojson::object& o, bool gcMode)
		{
			VirtualPadSpec spec{};
			spec.gcMode = gcMode;
			spec.connected = GetBoolArg(o, "connected", true);
			spec.bootZeroInvalid = GetBoolArg(o, "boot_zero_invalid", false);
			spec.buttons = ParseButtonSpec(FindArg(o, "buttons"), gcMode);
			spec.stickX = static_cast<float>(std::clamp(GetNumArg(o, "stick_x", 0.0), -1.0, 1.0));
			spec.stickY = static_cast<float>(std::clamp(GetNumArg(o, "stick_y", 0.0), -1.0, 1.0));
			spec.cStickX = static_cast<float>(std::clamp(GetNumArg(o, "c_x", 0.0), -1.0, 1.0));
			spec.cStickY = static_cast<float>(std::clamp(GetNumArg(o, "c_y", 0.0), -1.0, 1.0));
			spec.triggerL = static_cast<float>(std::clamp(GetNumArg(o, "l", 0.0), 0.0, 1.0));
			spec.triggerR = static_cast<float>(std::clamp(GetNumArg(o, "r", 0.0), 0.0, 1.0));

			auto readOptByte = [&](const char* key, bool& hasOut, uint8_t& valOut) {
				if (const auto* v = FindArg(o, key); v && v->is<double>())
				{
					hasOut = true;
					valOut = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v->get<double>())), 0, 255));
				}
			};
			readOptByte("raw_sx", spec.hasRawSx, spec.rawSx);
			readOptByte("raw_sy", spec.hasRawSy, spec.rawSy);
			readOptByte("raw_cx", spec.hasRawCx, spec.rawCx);
			readOptByte("raw_cy", spec.hasRawCy, spec.rawCy);
			readOptByte("raw_tl", spec.hasRawTl, spec.rawTl);
			readOptByte("raw_tr", spec.hasRawTr, spec.rawTr);
			return spec;
		}

		void ParsePadObject(const picojson::object& o, bool gcMode, Rollback::PadInput& padOut, GameCube::PadStatus& gcOut)
		{
			const VirtualPadSpec spec = ParsePadSpecFromObject(o, gcMode);
			BuildPadFromSpec(spec, padOut, gcOut);
		}

		bool SendAll(SOCKET sock, std::string_view data)
		{
			while (!data.empty())
			{
				const int sent = static_cast<int>(::send(sock, data.data(), static_cast<int>(data.size()), kSendFlags));
				if (sent <= 0)
					return false;
				data.remove_prefix(static_cast<size_t>(sent));
			}
			return true;
		}

		bool DispatchCommand(const std::string& cmd, const picojson::object& args, picojson::object& res, std::string& errOut)
		{
			if (cmd == "ping")
			{
				res["pong"] = picojson::value(true);
				res["protocol_version"] = picojson::value(1.0);
				res["emulator"] = picojson::value("cemu");
				return true;
			}

			if (cmd == "status")
			{
				const uint64_t titleId = CafeSystem::GetForegroundTitleId();
				const uint32_t rpxHash = CafeSystem::GetRPXHashUpdated();
				const bool paused = Rollback::IsHarnessPaused();
				const uint64_t bootFrame = Rollback::GetBootSwapCount();
				res["state"] = picojson::value(paused ? "paused" : (titleId != 0 ? "running" : "booting"));
				res["game_id"] = picojson::value(titleId != 0 ? fmt::format("{:016X}", titleId) : std::string());
				res["title_id"] = picojson::value(fmt::format("{:016x}", titleId));
				res["rpx_hash"] = picojson::value(fmt::format("{:08x}", rpxHash));
				res["build_hash"] = picojson::value(BrawlOnline::ComputeContentBuildHash());
				res["frame"] = picojson::value(static_cast<double>(bootFrame));
				res["sim_frame"] = picojson::value(static_cast<double>(Rollback::GetSimFrame()));
				res["input_polls"] = picojson::value(static_cast<double>(bootFrame));
				res["paused"] = picojson::value(paused);
				res["audio_muted"] = picojson::value(LaunchSettings::MuteAudioEnabled());
				res["rollback_active"] = picojson::value(Rollback::IsActive());
				res["rollback_opt_level"] = picojson::value(static_cast<double>(RollbackGameOpt::GetActiveOptLevel()));
				picojson::object np;
				Rollback::FillHarnessNetplayStatus(np);
				res["netplay"] = picojson::value(np);
				res["mods_room"] = picojson::value(BrawlOnline::GetModsStatusJson());
				return true;
			}

			if (cmd == "read_mem")
			{
				const auto* av = FindArg(args, "addr");
				const auto* lv = FindArg(args, "len");
				const auto addr = av ? ParseU64(*av) : std::nullopt;
				const auto len = lv ? ParseU64(*lv) : std::nullopt;
				if (!addr || !len || *len > kMaxMemTransfer || *addr > 0xFFFFFFFFULL)
				{
					errOut = "invalid addr or len";
					return false;
				}
				const uint32_t vaddr = static_cast<uint32_t>(*addr);
				const uint32_t n = static_cast<uint32_t>(*len);
				if (!memory_isAddressRangeAccessible(vaddr, n))
				{
					errOut = fmt::format("memory range 0x{:08x}+{} is not mapped", vaddr, n);
					return false;
				}
				const uint8_t* ptr = static_cast<const uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(vaddr));
				if (!ptr)
				{
					errOut = "unmapped address";
					return false;
				}
				res["data"] = picojson::value(Base64Encode(ptr, n));
				return true;
			}

			if (cmd == "write_mem")
			{
				const auto* av = FindArg(args, "addr");
				const auto addr = av ? ParseU64(*av) : std::nullopt;
				const std::string b64 = GetStrArg(args, "data");
				std::vector<uint8_t> bytes;
				if (!addr || *addr > 0xFFFFFFFFULL || !Base64Decode(b64, bytes) || bytes.size() > kMaxMemTransfer)
				{
					errOut = "invalid addr or base64 data";
					return false;
				}
				const uint32_t vaddr = static_cast<uint32_t>(*addr);
				if (!memory_isAddressRangeAccessible(vaddr, static_cast<uint32_t>(bytes.size())))
				{
					errOut = fmt::format("memory range 0x{:08x}+{} is not mapped", vaddr, bytes.size());
					return false;
				}
				uint8_t* ptr = static_cast<uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(vaddr));
				if (!ptr)
				{
					errOut = "unmapped address";
					return false;
				}
				Rollback::EnsureWritable(ptr, bytes.size());
				std::memcpy(ptr, bytes.data(), bytes.size());
				res["written"] = picojson::value(static_cast<double>(bytes.size()));
				return true;
			}

			if (cmd == "read_u32")
			{
				const auto* av = FindArg(args, "addr");
				const auto addr = av ? ParseU64(*av) : std::nullopt;
				if (!addr || *addr > 0xFFFFFFFCULL)
				{
					errOut = "invalid addr";
					return false;
				}
				const uint32_t vaddr = static_cast<uint32_t>(*addr);
				if (!memory_isAddressRangeAccessible(vaddr, 4))
				{
					errOut = fmt::format("address 0x{:08x} is not mapped", vaddr);
					return false;
				}
				const uint32_t val = memory_readU32(vaddr);
				res["value"] = picojson::value(static_cast<double>(val));
				res["hex"] = picojson::value(fmt::format("0x{:08x}", val));
				return true;
			}

			if (cmd == "hash_mem")
			{
				const auto* av = FindArg(args, "addr");
				const auto* lv = FindArg(args, "len");
				const auto addr = av ? ParseU64(*av) : std::nullopt;
				const auto len = lv ? ParseU64(*lv) : std::nullopt;
				if (!addr || !len || *len > kMaxMemTransfer || *addr > 0xFFFFFFFFULL)
				{
					errOut = "invalid addr or len";
					return false;
				}
				const uint32_t vaddr = static_cast<uint32_t>(*addr);
				const uint32_t n = static_cast<uint32_t>(*len);
				if (!memory_isAddressRangeAccessible(vaddr, n))
				{
					errOut = fmt::format("memory range 0x{:08x}+{} is not mapped", vaddr, n);
					return false;
				}
				const uint8_t* ptr = static_cast<const uint8_t*>(memory_getPointerFromVirtualOffsetAllowNull(vaddr));
				if (!ptr)
				{
					errOut = "unmapped address";
					return false;
				}
				unsigned char digest[SHA256_DIGEST_LENGTH]{};
				SHA256(ptr, n, digest);
				std::string hex;
				hex.reserve(SHA256_DIGEST_LENGTH * 2);
				for (unsigned char b : digest)
					hex += fmt::format("{:02x}", b);
				res["sha256"] = picojson::value(hex);
				res["len"] = picojson::value(static_cast<double>(n));
				return true;
			}

			if (cmd == "pad_set")
			{
				const int port = std::clamp(static_cast<int>(GetNumArg(args, "port", 0.0)), 0, kMaxVirtualPorts - 1);
				const std::string kindStr = GetStrArg(args, "device_kind");
				const VirtualDeviceKind explicitKind = kindStr.empty() ? VirtualDeviceKind::None : ParseVirtualDeviceKind(kindStr);
				const bool gcMode = GetGcModeArg(args, IsVirtualGcDeviceKind(explicitKind));
				const uint8_t explicitDevType = FindArg(args, "dev_type")
					? GetWpadDevTypeArg(args, kVctrlWpadUrcc)
					: 0xFFu;
				const VirtualPadSpec spec = ParsePadSpecFromObject(args, gcMode);
				auto& vhub = GetVirtualControllerHub();
				vhub.SetPad(port, spec, explicitKind, explicitDevType);
				if (vhub.HasRawWup028Slot(port))
				{
					Rollback::PadInput tmpPad{};
					GameCube::PadStatus rawGc{};
					BuildPadFromSpec(spec, tmpPad, rawGc);
					nsyshid::GameCubeAdapterDevice::OnHardwareGCReport(
						static_cast<uint32>(port / 4),
						static_cast<uint32>(port % 4),
						rawGc,
						GameCube::Clock::now());
				}
				res["port"] = picojson::value(static_cast<double>(port));
				res["gc_mode"] = picojson::value(gcMode);
				res["vctrl_active"] = picojson::value(vhub.IsActive());
				return true;
			}

			if (cmd == "pad_clear" || cmd == "vctrl_clear")
			{
				auto& vhub = GetVirtualControllerHub();
				if (FindArg(args, "port"))
				{
					const int port = std::clamp(static_cast<int>(GetNumArg(args, "port", 0.0)), 0, kMaxVirtualPorts - 1);
					vhub.ClearSlot(port);
				}
				else
				{
					vhub.Reset();
				}
				res["cleared"] = picojson::value(true);
				res["vctrl_active"] = picojson::value(vhub.IsActive());
				return true;
			}

			if (cmd == "vctrl_configure")
			{
				const int port = std::clamp(static_cast<int>(GetNumArg(args, "port", 0.0)), 0, kMaxVirtualPorts - 1);
				const std::string kindStr = GetStrArg(args, "device_kind", "hpad_direct");
				const VirtualDeviceKind kind = ParseVirtualDeviceKind(kindStr);
				if (kind == VirtualDeviceKind::None)
				{
					errOut = fmt::format("unknown device_kind '{}'", kindStr);
					return false;
				}
				const bool connected = GetBoolArg(args, "connected", true);
				const uint8_t devType = GetWpadDevTypeArg(args, DefaultWpadDevTypeForKind(kind));
				const uint8_t bootZeroFrames = static_cast<uint8_t>(std::clamp(
					static_cast<int>(GetNumArg(args, "boot_zero_frames", 0.0)), 0, 255));
				const int8_t kpadCh = FindArg(args, "kpad_channel")
					? static_cast<int8_t>(std::clamp(static_cast<int>(GetNumArg(args, "kpad_channel", 0.0)), 0, kMaxVirtualKpadChannels - 1))
					: -1;
				const int8_t vpadCh = FindArg(args, "vpad_channel")
					? static_cast<int8_t>(std::clamp(static_cast<int>(GetNumArg(args, "vpad_channel", 0.0)), 0, kMaxVirtualVpadChannels - 1))
					: -1;
				const int8_t ctrlSlot = FindArg(args, "controller_slot")
					? static_cast<int8_t>(std::clamp(static_cast<int>(GetNumArg(args, "controller_slot", 0.0)), 0, kMaxVirtualPorts - 1))
					: -1;

				GameCube::PadStatus customOrigin = GameCube::PadStatus::Neutral();
				bool hasCustomOrigin = false;
				if (const auto* origVal = FindArg(args, "origin"); origVal && origVal->is<picojson::object>())
				{
					const auto& oo = origVal->get<picojson::object>();
					customOrigin.stickX = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(oo, "sx", 128.0)), 0, 255));
					customOrigin.stickY = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(oo, "sy", 128.0)), 0, 255));
					customOrigin.cStickX = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(oo, "cx", 128.0)), 0, 255));
					customOrigin.cStickY = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(oo, "cy", 128.0)), 0, 255));
					customOrigin.triggerL = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(oo, "tl", 0.0)), 0, 255));
					customOrigin.triggerR = static_cast<uint8_t>(std::clamp(static_cast<int>(GetNumArg(oo, "tr", 0.0)), 0, 255));
					hasCustomOrigin = true;
				}

				auto& vhub = GetVirtualControllerHub();
				vhub.ConfigureSlot(port, kind, connected, devType, bootZeroFrames,
				                   hasCustomOrigin ? &customOrigin : nullptr,
				                   kpadCh, vpadCh, ctrlSlot);
				if (FindArg(args, "buttons") || FindArg(args, "stick_x") || FindArg(args, "stick_y") ||
				    FindArg(args, "raw_sx") || FindArg(args, "raw_tl") || FindArg(args, "raw_tr"))
				{
					const VirtualPadSpec spec = ParsePadSpecFromObject(args, IsVirtualGcDeviceKind(kind));
					vhub.SetPad(port, spec, kind, devType);
					if (kind == VirtualDeviceKind::Wup028Raw)
					{
						Rollback::PadInput tmpPad{};
						GameCube::PadStatus rawGc{};
						BuildPadFromSpec(spec, tmpPad, rawGc);
						nsyshid::GameCubeAdapterDevice::OnHardwareGCReport(
							static_cast<uint32>(port / 4),
							static_cast<uint32>(port % 4),
							rawGc,
							GameCube::Clock::now());
					}
				}
				res["port"] = picojson::value(static_cast<double>(port));
				res["device_kind"] = picojson::value(VirtualDeviceKindName(kind));
				res["dev_type"] = picojson::value(static_cast<double>(devType));
				res["connected"] = picojson::value(connected);
				res["vctrl_active"] = picojson::value(vhub.IsActive());
				return true;
			}

			if (cmd == "vctrl_hotplug")
			{
				const int port = std::clamp(static_cast<int>(GetNumArg(args, "port", 0.0)), 0, kMaxVirtualPorts - 1);
				const bool connected = GetBoolArg(args, "connected", true);
				const uint8_t bootZeroFrames = static_cast<uint8_t>(std::clamp(
					static_cast<int>(GetNumArg(args, "boot_zero_frames", 0.0)), 0, 255));
				const std::string kindStr = GetStrArg(args, "device_kind");
				const VirtualDeviceKind explicitKind = kindStr.empty() ? VirtualDeviceKind::None : ParseVirtualDeviceKind(kindStr);
				const uint8_t explicitDevType = FindArg(args, "dev_type")
					? GetWpadDevTypeArg(args, kVctrlWpadUrcc)
					: 0xFFu;
				auto& vhub = GetVirtualControllerHub();
				vhub.SetHotplug(port, connected, bootZeroFrames, explicitKind, explicitDevType);
				res["port"] = picojson::value(static_cast<double>(port));
				res["connected"] = picojson::value(connected);
				res["boot_zero_frames"] = picojson::value(static_cast<double>(bootZeroFrames));
				res["vctrl_active"] = picojson::value(vhub.IsActive());
				return true;
			}

			if (cmd == "vctrl_status")
			{
				auto& vhub = GetVirtualControllerHub();
				const auto slots = vhub.SnapshotSlots();
				picojson::array slotArr;
				for (int i = 0; i < kMaxVirtualPorts; ++i)
				{
					const auto& s = slots[static_cast<size_t>(i)];
					picojson::object so;
					so["port"] = picojson::value(static_cast<double>(i));
					so["active"] = picojson::value(s.active);
					so["connected"] = picojson::value(s.connected);
					so["gc_mode"] = picojson::value(s.gcMode);
					so["device_kind"] = picojson::value(VirtualDeviceKindName(s.deviceKind));
					so["dev_type"] = picojson::value(static_cast<double>(s.wpadDevType));
					so["boot_zero_frames"] = picojson::value(static_cast<double>(s.bootZeroFramesRemaining));
					so["connect_seq"] = picojson::value(static_cast<double>(s.connectSeq));
					slotArr.push_back(picojson::value(so));
				}
				res["active"] = picojson::value(vhub.IsActive());
				res["script_steps"] = picojson::value(static_cast<double>(vhub.GetScriptStepCount()));
				res["boot_frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				res["sim_frame"] = picojson::value(static_cast<double>(Rollback::GetSimFrame()));
				res["slots"] = picojson::value(slotArr);
				return true;
			}

			if (cmd == "pad_script" || cmd == "vctrl_script")
			{
				const int defaultPort = std::clamp(static_cast<int>(GetNumArg(args, "port", 0.0)), 0, kMaxVirtualPorts - 1);
				const std::string defKindStr = GetStrArg(args, "device_kind");
				const VirtualDeviceKind defaultKind = defKindStr.empty() ? VirtualDeviceKind::None : ParseVirtualDeviceKind(defKindStr);
				const bool defaultGc = GetGcModeArg(args, IsVirtualGcDeviceKind(defaultKind));
				const uint8_t defaultDevType = GetWpadDevTypeArg(args, DefaultWpadDevTypeForKind(defaultKind));
				const VirtualScriptClock defaultClock = GetScriptClockArg(args, VirtualScriptClock::Auto);
				const auto* stepsVal = FindArg(args, "steps");
				if (!stepsVal || !stepsVal->is<picojson::array>())
				{
					errOut = "script command requires 'steps' array";
					return false;
				}
				std::vector<VirtualScriptStep> parsed;
				for (const auto& sv : stepsVal->get<picojson::array>())
				{
					if (!sv.is<picojson::object>())
						continue;
					const auto& so = sv.get<picojson::object>();
					VirtualScriptStep st{};
					st.port = std::clamp(static_cast<int>(GetNumArg(so, "port", static_cast<double>(defaultPort))), 0, kMaxVirtualPorts - 1);
					const std::string skStr = GetStrArg(so, "device_kind");
					st.deviceKind = skStr.empty() ? defaultKind : ParseVirtualDeviceKind(skStr);
					st.gcMode = GetGcModeArg(so, (st.deviceKind != VirtualDeviceKind::None) ? IsVirtualGcDeviceKind(st.deviceKind) : defaultGc);
					st.wpadDevType = GetWpadDevTypeArg(so, (st.deviceKind != VirtualDeviceKind::None) ? DefaultWpadDevTypeForKind(st.deviceKind) : defaultDevType);
					st.clock = GetScriptClockArg(so, defaultClock);
					st.connected = GetBoolArg(so, "connected", true);
					st.bootZeroInvalid = GetBoolArg(so, "boot_zero_invalid", false);
					if (FindArg(so, "kpad_channel"))
						st.kpadChannel = static_cast<int8_t>(std::clamp(static_cast<int>(GetNumArg(so, "kpad_channel", 0.0)), 0, kMaxVirtualKpadChannels - 1));
					if (FindArg(so, "vpad_channel"))
						st.vpadChannel = static_cast<int8_t>(std::clamp(static_cast<int>(GetNumArg(so, "vpad_channel", 0.0)), 0, kMaxVirtualVpadChannels - 1));
					st.startFrame = static_cast<uint64_t>(std::max(0.0, GetNumArg(so, "start", GetNumArg(so, "frame", 0.0))));
					if (FindArg(so, "end"))
						st.endFrame = static_cast<uint64_t>(std::max<double>(static_cast<double>(st.startFrame), GetNumArg(so, "end", 0.0)));
					else
					{
						const uint64_t dur = static_cast<uint64_t>(std::max(1.0, GetNumArg(so, "duration", 1.0)));
						st.endFrame = st.startFrame + dur - 1;
					}
					ParsePadObject(so, st.gcMode, st.pad, st.gc);
					parsed.push_back(st);
				}
				const size_t stepCount = parsed.size();
				auto& vhub = GetVirtualControllerHub();
				vhub.SetScript(std::move(parsed));
				res["steps"] = picojson::value(static_cast<double>(stepCount));
				res["vctrl_active"] = picojson::value(vhub.IsActive());
				return true;
			}

			if (cmd == "pad_script_status")
			{
				auto& vhub = GetVirtualControllerHub();
				const uint64_t bootF = Rollback::GetBootSwapCount();
				const uint64_t simF = Rollback::GetSimFrame();
				res["active"] = picojson::value(vhub.HasActiveScriptSteps(bootF, simF, Rollback::IsSessionRunning()));
				res["steps"] = picojson::value(static_cast<double>(vhub.GetScriptStepCount()));
				res["frame"] = picojson::value(static_cast<double>(bootF));
				res["sim_frame"] = picojson::value(static_cast<double>(simF));
				return true;
			}

			if (cmd == "vinput_key")
			{
				auto& win = WindowSystem::GetWindowInfo();
				const int wxKey = ResolveWxKeyCodeFromArg(args);
				const bool down = GetBoolArg(args, "down", true);
				const bool tap = GetBoolArg(args, "tap", false);
				const bool ctrl = GetBoolArg(args, "ctrl", false);
				const bool shift = GetBoolArg(args, "shift", false);
				const bool alt = GetBoolArg(args, "alt", false);
				const bool updateKeystate = GetBoolArg(args, "update_keystate", true);
				const std::string text = GetStrArg(args, "text");

				if (wxKey != 0)
				{
					if (tap)
					{
						win.push_imgui_key(wxKey, true, ctrl, shift, alt);
						if (wxKey >= 0x20 && wxKey < 0x7F && text.empty())
							win.push_imgui_char(static_cast<uint32_t>(wxKey));
						win.push_imgui_key(wxKey, false, ctrl, shift, alt);
						if (updateKeystate)
							win.set_keystate(static_cast<uint32>(wxKey), false);
					}
					else
					{
						win.push_imgui_key(wxKey, down, ctrl, shift, alt);
						if (updateKeystate)
							win.set_keystate(static_cast<uint32>(wxKey), down);
					}
				}
				for (unsigned char ch : text)
				{
					if (ch >= 0x20u && ch < 0x7Fu)
						win.push_imgui_char(static_cast<uint32_t>(ch));
				}
				res["key"] = picojson::value(static_cast<double>(wxKey));
				res["text_len"] = picojson::value(static_cast<double>(text.size()));
				return true;
			}

			if (cmd == "vinput_mouse")
			{
				auto& im = InputManager::instance();
				const bool padWin = GetBoolArg(args, "pad_window", false);
				auto& mouse = padWin ? im.m_pad_mouse : im.m_main_mouse;
				const int x = static_cast<int>(std::lround(GetNumArg(args, "x", 0.0)));
				const int y = static_cast<int>(std::lround(GetNumArg(args, "y", 0.0)));
				const std::string button = GetStrArg(args, "button", "none");
				const bool down = GetBoolArg(args, "down", false);
				const bool click = GetBoolArg(args, "click", false);
				{
					std::unique_lock lk(mouse.m_mutex);
					mouse.position = { x, y };
					if (button == "left")
					{
						mouse.left_down = down || click;
						if (click)
							mouse.left_down_toggle = true;
					}
					else if (button == "right")
					{
						mouse.right_down = down || click;
						if (click)
							mouse.right_down_toggle = true;
					}
				}
				if (FindArg(args, "wheel"))
				{
					const float wheel = static_cast<float>(GetNumArg(args, "wheel", 0.0));
					if (std::isfinite(wheel) && wheel != 0.0f)
						im.m_mouse_wheel.store(wheel, std::memory_order_release);
				}
				res["x"] = picojson::value(static_cast<double>(x));
				res["y"] = picojson::value(static_cast<double>(y));
				res["button"] = picojson::value(button);
				return true;
			}

			if (cmd == "vctrl_probe_state")
			{
				BuildVctrlProbeState(res);
				return true;
			}

			if (cmd == "wait_frame")
			{
				const auto* fv = FindArg(args, "frame");
				const auto target = fv ? ParseU64(*fv) : std::nullopt;
				if (!target)
				{
					errOut = "wait_frame requires integer 'frame'";
					return false;
				}
				const uint64_t timeoutMs = static_cast<uint64_t>(std::max(100.0, GetNumArg(args, "timeout_ms", 30000.0)));
				const bool reached = Rollback::WaitForBootFrame(*target, timeoutMs);
				res["frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				res["reached"] = picojson::value(reached);
				if (!reached)
				{
					errOut = fmt::format("timed out waiting for frame {} (at {})", *target, Rollback::GetBootSwapCount());
					return false;
				}
				return true;
			}

			if (cmd == "pause")
			{
				Rollback::SetHarnessPaused(true);
				res["paused"] = picojson::value(true);
				res["frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				return true;
			}

			if (cmd == "resume")
			{
				Rollback::SetHarnessPaused(false);
				res["paused"] = picojson::value(false);
				res["frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				return true;
			}

			if (cmd == "frame_advance")
			{
				const uint64_t n = static_cast<uint64_t>(std::max(1.0, GetNumArg(args, "frames", 1.0)));
				const uint64_t target = Rollback::GetBootSwapCount() + n;
				Rollback::SetHarnessPaused(true);
				Rollback::RequestHarnessFrameAdvance(n);
				Rollback::WaitForBootFrame(target, 15000);
				res["frame"] = picojson::value(static_cast<double>(Rollback::GetBootSwapCount()));
				return true;
			}

			if (cmd == "screenshot")
			{
				const std::string path = GetStrArg(args, "path");
				if (path.empty())
				{
					errOut = "screenshot requires 'path'";
					return false;
				}
				if (!g_renderer)
				{
					errOut = "renderer not initialized";
					return false;
				}
				const bool includeOverlay = GetBoolArg(args, "include_overlay", false);
				const uint64_t timeoutMs = static_cast<uint64_t>(std::max(1000.0, GetNumArg(args, "timeout_ms", 10000.0)));
				struct ShotSync
				{
					std::mutex mtx;
					std::condition_variable cv;
					bool done = false;
					bool ok = false;
					int width = 0;
					int height = 0;
				};
				auto sync = std::make_shared<ShotSync>();
				g_renderer->RequestScreenshot([path, sync](const std::vector<uint8>& rgb, int w, int h, bool mainWindow) -> std::optional<std::string> {
					if (!mainWindow)
						return std::nullopt;
					const bool wrote = WriteRgbImageFile(path, rgb, w, h);
					{
						std::lock_guard lk(sync->mtx);
						sync->done = true;
						sync->ok = wrote;
						sync->width = w;
						sync->height = h;
					}
					sync->cv.notify_all();
					return std::nullopt;
				}, includeOverlay);
				std::unique_lock lk(sync->mtx);
				if (!sync->cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return sync->done; }))
				{
					errOut = "screenshot timed out waiting for rendered frame";
					return false;
				}
				if (!sync->ok)
				{
					errOut = fmt::format("failed to write screenshot to '{}'", path);
					return false;
				}
				res["path"] = picojson::value(path);
				res["width"] = picojson::value(static_cast<double>(sync->width));
				res["height"] = picojson::value(static_cast<double>(sync->height));
				return true;
			}

			if (cmd == "online_status")
			{
				if (const auto pluginRes = OnlinePlugin::HandleHarnessCommand(cmd, args, res, errOut);
				    pluginRes != OnlinePlugin::HarnessResult::Unhandled)
				{
					return pluginRes == OnlinePlugin::HarnessResult::Ok;
				}
				res = BrawlOnline::GetOnlineStatusJson();
				return true;
			}

			if (cmd == "mods_status")
			{
				res = BrawlOnline::GetModsStatusJson();
				return true;
			}

			if (cmd == "mods_request")
			{
				if (auto err = BrawlOnline::HandleModsRequest(args))
				{
					errOut = *err;
					return false;
				}
				res["ok"] = picojson::value(true);
				return true;
			}

			if (cmd == "netplay_host")
			{
				const uint16_t port = static_cast<uint16_t>(GetNumArg(args, "port", 7000.0));
				const std::string peerHost = GetStrArg(args, "peer_host", "127.0.0.1");
				const uint16_t peerPort = static_cast<uint16_t>(GetNumArg(args, "peer_port", 7001.0));
				const int delay = static_cast<int>(GetNumArg(args, "delay", 2.0));
				const bool gcMode = GetGcModeArg(args, false);
				const uint64_t startFrame = static_cast<uint64_t>(std::max(0.0, GetNumArg(args, "start_frame", 0.0)));
				if (auto err = Rollback::HarnessNetplayHost(port, peerHost, peerPort, delay, gcMode, startFrame))
				{
					errOut = *err;
					return false;
				}
				Rollback::FillHarnessNetplayStatus(res);
				return true;
			}

			if (cmd == "netplay_join")
			{
				const uint16_t port = static_cast<uint16_t>(GetNumArg(args, "port", 7001.0));
				const std::string host = GetStrArg(args, "host", "127.0.0.1");
				const uint16_t peerPort = static_cast<uint16_t>(GetNumArg(args, "peer_port", 7000.0));
				const int slot = static_cast<int>(GetNumArg(args, "slot", 1.0));
				const int delay = static_cast<int>(GetNumArg(args, "delay", 2.0));
				const bool gcMode = GetGcModeArg(args, false);
				const uint64_t startFrame = static_cast<uint64_t>(std::max(0.0, GetNumArg(args, "start_frame", 0.0)));
				if (auto err = Rollback::HarnessNetplayJoin(port, host, peerPort, slot, delay, gcMode, startFrame))
				{
					errOut = *err;
					return false;
				}
				Rollback::FillHarnessNetplayStatus(res);
				return true;
			}

			if (cmd == "netplay_start")
			{
				if (auto err = Rollback::HarnessNetplayStart())
				{
					errOut = *err;
					return false;
				}
				res["started"] = picojson::value(true);
				return true;
			}

			if (cmd == "netplay_status" || cmd == "machine_status")
			{
				Rollback::FillHarnessNetplayStatus(res);
				return true;
			}

			if (cmd == "netplay_leave")
			{
				Rollback::HarnessNetplayLeave();
				res["left"] = picojson::value(true);
				return true;
			}

			if (cmd == "rollback_timings")
			{
				Rollback::FillHarnessRollbackTimings(res);
				return true;
			}

			if (const auto pluginRes = OnlinePlugin::HandleHarnessCommand(cmd, args, res, errOut);
			    pluginRes != OnlinePlugin::HarnessResult::Unhandled)
			{
				return pluginRes == OnlinePlugin::HarnessResult::Ok;
			}

			if (cmd == "log_mark")
			{
				const std::string label = GetStrArg(args, "label", "");
				cemuLog_log(LogType::Force, "[HarnessMark] {}", label);
				res["marked"] = picojson::value(label);
				return true;
			}

			if (cmd == "stop_game" || cmd == "quit")
			{
				g_quitAfterReply.store(true, std::memory_order_release);
				res["quitting"] = picojson::value(true);
				return true;
			}

			errOut = fmt::format("unknown command '{}'", cmd);
			return false;
		}

		void HandleClient(SOCKET client)
		{
			g_clientSock.store(static_cast<intptr_t>(client), std::memory_order_release);
			int one = 1;
			::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
			std::string buffer;
			char tmp[4096];

			while (g_running.load(std::memory_order_acquire))
			{
				const int n = static_cast<int>(::recv(client, tmp, sizeof(tmp), 0));
				if (n <= 0)
					break;
				buffer.append(tmp, static_cast<size_t>(n));
				size_t nl = 0;
				while ((nl = buffer.find('\n')) != std::string::npos)
				{
					std::string line = buffer.substr(0, nl);
					buffer.erase(0, nl + 1);
					if (!line.empty() && line.back() == '\r')
						line.pop_back();
					if (line.empty())
						continue;

					picojson::value reqVal;
					picojson::object reply;
					const std::string parseErr = picojson::parse(reqVal, line);
					if (!parseErr.empty() || !reqVal.is<picojson::object>())
					{
						reply["id"] = picojson::value();
						reply["ok"] = picojson::value(false);
						reply["error"] = picojson::value("invalid JSON request: " + parseErr);
					}
					else
					{
						const auto& req = reqVal.get<picojson::object>();
						auto idIt = req.find("id");
						reply["id"] = (idIt != req.end()) ? idIt->second : picojson::value();
						const std::string cmd = GetStrArg(req, "cmd");
						picojson::object args;
						if (auto ait = req.find("args"); ait != req.end() && ait->second.is<picojson::object>())
							args = ait->second.get<picojson::object>();

						picojson::object result;
						std::string err;
						if (DispatchCommand(cmd, args, result, err))
						{
							reply["ok"] = picojson::value(true);
							reply["result"] = picojson::value(result);
						}
						else
						{
							reply["ok"] = picojson::value(false);
							reply["error"] = picojson::value(err);
						}
					}

					std::string outLine = picojson::value(reply).serialize();
					outLine.push_back('\n');
					if (!SendAll(client, outLine))
						break;

					if (g_quitAfterReply.load(std::memory_order_acquire))
					{
						::closesocket(client);
						Rollback::ShutdownAll();
						std::_Exit(0);
					}
				}
			}
			g_clientSock.store(-1, std::memory_order_release);
			::closesocket(client);
		}

		void ServerThreadMain(uint16_t port)
		{
#if defined(_WIN32)
			WSADATA wsa{};
			::WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
			SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (ls == INVALID_SOCKET)
			{
				cemuLog_log(LogType::Force, "[RollbackHarness] socket() failed");
				return;
			}
			int reuse = 1;
			::setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_port = htons(port);
			::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
			if (::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
			    ::listen(ls, 4) == SOCKET_ERROR)
			{
				cemuLog_log(LogType::Force, "[RollbackHarness] bind/listen failed on 127.0.0.1:{}", port);
				::closesocket(ls);
				return;
			}
			g_listenSock = static_cast<intptr_t>(ls);
			cemuLog_log(LogType::Force, "[RollbackHarness] Listening on 127.0.0.1:{} (BrawlOnline v1 JSON protocol)", port);

			while (g_running.load(std::memory_order_acquire))
			{
				fd_set rfds;
				FD_ZERO(&rfds);
				FD_SET(ls, &rfds);
				timeval tv{};
				tv.tv_sec = 0;
				tv.tv_usec = 200'000;
				const int ready = ::select(static_cast<int>(ls) + 1, &rfds, nullptr, nullptr, &tv);
				if (ready <= 0)
					continue;
				sockaddr_in caddr{};
				socklen_t clen = sizeof(caddr);
				SOCKET client = ::accept(ls, reinterpret_cast<sockaddr*>(&caddr), &clen);
				if (client == INVALID_SOCKET)
					continue;
				HandleClient(client);
			}

			::closesocket(ls);
			g_listenSock = -1;
		}
	}

	void Start()
	{
		std::lock_guard lk(g_lifecycleMtx);
		if (g_running.load(std::memory_order_acquire))
			return;
		const auto port = LaunchSettings::GetHarnessPort();
		if (!port.has_value() || *port == 0)
			return;
		g_running.store(true, std::memory_order_release);
		g_serverThread = std::thread(ServerThreadMain, *port);
	}

	void Shutdown()
	{
		std::lock_guard lk(g_lifecycleMtx);
		GetVirtualControllerHub().Reset();
		if (!g_running.exchange(false, std::memory_order_acq_rel))
			return;
		const intptr_t cs = g_clientSock.load(std::memory_order_acquire);
		if (cs != -1)
		{
#if defined(_WIN32)
			::shutdown(static_cast<SOCKET>(cs), SD_BOTH);
#else
			::shutdown(static_cast<SOCKET>(cs), SHUT_RDWR);
#endif
		}
		if (g_listenSock != -1)
		{
			::closesocket(static_cast<SOCKET>(g_listenSock));
			g_listenSock = -1;
		}
		if (g_serverThread.joinable())
		{
			if (g_serverThread.get_id() == std::this_thread::get_id())
				g_serverThread.detach();
			else
				g_serverThread.join();
		}
	}

	bool IsRunning()
	{
		return g_running.load(std::memory_order_acquire);
	}

	bool TryGetInjectedPad(int32_t port, uint64_t frameIndex, Rollback::PadInput& out)
	{
		if (!IsVirtualControllerActive()) [[likely]]
			return false;
		const bool rbRunning = Rollback::IsSessionRunning();
		const uint64_t bootF = rbRunning ? Rollback::GetBootSwapCount() : frameIndex;
		const uint64_t simF = rbRunning ? frameIndex : Rollback::GetSimFrame();
		return GetVirtualControllerHub().TryGetInjectedPad(port, bootF, simF, rbRunning, out);
	}

	bool TryGetInjectedGCPad(int32_t port, uint64_t frameIndex, GameCube::PadStatus& out)
	{
		if (!IsVirtualControllerActive()) [[likely]]
			return false;
		const bool rbRunning = Rollback::IsSessionRunning();
		const uint64_t bootF = rbRunning ? Rollback::GetBootSwapCount() : frameIndex;
		const uint64_t simF = rbRunning ? frameIndex : Rollback::GetSimFrame();
		return GetVirtualControllerHub().TryGetInjectedGCPad(port, bootF, simF, rbRunning, out);
	}

	void NotifyFramePresented()
	{
	}
}
