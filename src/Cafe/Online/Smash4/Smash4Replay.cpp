#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include <cmath>
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/nametag_filter.h"
#include "smash4_online/replay_format.h"
#endif

namespace Smash4Online
{
	using namespace Detail;

	namespace
	{
		void PackPadSlot(uint8_t out[64], bool isGc, const Rollback::PadInput& vp, const GameCube::PadStatus& gc) noexcept
		{
			std::memset(out, 0, 64);
			out[0] = 'S';
			out[1] = isGc ? 1u : 0u;
			if (isGc)
			{
				std::memcpy(out + 2, &gc.buttons, sizeof(gc.buttons));
				out[4] = gc.stickX;
				out[5] = gc.stickY;
				out[6] = gc.cStickX;
				out[7] = gc.cStickY;
				out[8] = gc.triggerL;
				out[9] = gc.triggerR;
			}
			else
			{
				std::memcpy(out + 2, &vp.buttons, sizeof(vp.buttons));
				std::memcpy(out + 6, &vp.lx, sizeof(float));
				std::memcpy(out + 10, &vp.ly, sizeof(float));
				std::memcpy(out + 14, &vp.rx, sizeof(float));
				std::memcpy(out + 18, &vp.ry, sizeof(float));
				std::memcpy(out + 22, &vp.triggerL, sizeof(float));
				std::memcpy(out + 26, &vp.triggerR, sizeof(float));
			}
		}

		void UnpackPadSlot(const uint8_t in[64], bool& isGcOut, Rollback::PadInput& vpOut, GameCube::PadStatus& gcOut) noexcept
		{
			vpOut = {};
			gcOut = GameCube::PadStatus::Neutral();
			isGcOut = false;
			if (in[0] != 'S')
				return;
			isGcOut = (in[1] != 0u);
			if (isGcOut)
			{
				std::memcpy(&gcOut.buttons, in + 2, sizeof(gcOut.buttons));
				gcOut.stickX = in[4];
				gcOut.stickY = in[5];
				gcOut.cStickX = in[6];
				gcOut.cStickY = in[7];
				gcOut.triggerL = in[8];
				gcOut.triggerR = in[9];
			}
			else
			{
				auto sanitizeAxis = [](float v) noexcept -> float {
					return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
				};
				auto sanitizeTrigger = [](float v) noexcept -> float {
					return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
				};
				std::memcpy(&vpOut.buttons, in + 2, sizeof(vpOut.buttons));
				float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f, tl = 0.0f, tr = 0.0f;
				std::memcpy(&lx, in + 6, sizeof(float));
				std::memcpy(&ly, in + 10, sizeof(float));
				std::memcpy(&rx, in + 14, sizeof(float));
				std::memcpy(&ry, in + 18, sizeof(float));
				std::memcpy(&tl, in + 22, sizeof(float));
				std::memcpy(&tr, in + 26, sizeof(float));
				vpOut.lx = sanitizeAxis(lx);
				vpOut.ly = sanitizeAxis(ly);
				vpOut.rx = sanitizeAxis(rx);
				vpOut.ry = sanitizeAxis(ry);
				vpOut.triggerL = sanitizeTrigger(tl);
				vpOut.triggerR = sanitizeTrigger(tr);
			}
		}

		std::string BytesToHex(const uint8_t* data, size_t n)
		{
			static constexpr char kHex[] = "0123456789abcdef";
			std::string s;
			s.resize(n * 2);
			for (size_t i = 0; i < n; ++i)
			{
				s[i * 2] = kHex[(data[i] >> 4) & 0xFu];
				s[i * 2 + 1] = kHex[data[i] & 0xFu];
			}
			return s;
		}

		void HexToBytes(const std::string& hex, uint8_t* out, size_t maxBytes)
		{
			auto nib = [](char c) -> uint8_t {
				if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
				if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
				if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
				return 0;
			};
			for (size_t i = 0; i < maxBytes && i * 2 + 1 < hex.size(); ++i)
				out[i] = static_cast<uint8_t>((nib(hex[i * 2]) << 4) | nib(hex[i * 2 + 1]));
		}

	} // namespace

	namespace Detail
	{
		std::string SerializeMatchSetupJson(const MatchSetup& s, uint8_t gcMask)
		{
			picojson::object o;
			o["stageId"] = picojson::value(static_cast<double>(s.stageId));
			o["stageForm"] = picojson::value(static_cast<double>(s.stageForm));
			o["stockCount"] = picojson::value(static_cast<double>(s.stockCount));
			o["timeMinutes"] = picojson::value(static_cast<double>(s.timeMinutes));
			o["teamBattle"] = picojson::value(s.teamBattle);
			o["teamAttack"] = picojson::value(s.teamAttack);
			o["allowCustomMiiSize"] = picojson::value(s.allowCustomMiiSize);
			o["customSpecialsEnabled"] = picojson::value(s.customSpecialsEnabled);
			o["gcSlotMask"] = picojson::value(static_cast<double>(gcMask));
			o["matchSeed"] = picojson::value(std::to_string(s.matchSeed));
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
			{
				const auto manifest = ForGloryOnline::CoreBackend::GetActiveManifestSha256();
				o["manifestSha256"] = picojson::value(BytesToHex(manifest.data(), manifest.size()));
			}
#endif
			picojson::array parr;
			for (int i = 0; i < 4; ++i)
			{
				const auto& p = s.players[i];
				picojson::object po;
				po["slot"] = picojson::value(static_cast<double>(i));
				po["active"] = picojson::value(p.active);
				po["isCpu"] = picojson::value(p.isCpu);
				po["fighterId"] = picojson::value(static_cast<double>(p.fighterId));
				po["costumeId"] = picojson::value(static_cast<double>(p.costumeId));
				po["teamId"] = picojson::value(static_cast<double>(p.teamId));
				po["cpuLevel"] = picojson::value(static_cast<double>(p.cpuLevel));
				po["padSlot"] = picojson::value(static_cast<double>(p.padSlot));
				po["nametag"] = picojson::value(p.nametag);
				if (!p.displayName.empty())
					po["displayName"] = picojson::value(p.displayName);
				if (!p.connectCode.empty())
					po["connectCode"] = picojson::value(p.connectCode);
				po["hasKeyConfig"] = picojson::value(p.hasKeyConfig);
				if (p.hasKeyConfig)
					po["keyConfig"] = picojson::value(BytesToHex(p.keyConfig.data(), p.keyConfig.size()));
				if (p.active && p.fighterId >= 1u && p.fighterId <= 3u)
				{
#if defined(ENABLE_4GLORY_PLUGIN)
					smash4_online::CustomMiiSyncRecord rec{};
					const uint8_t cls = static_cast<uint8_t>(p.fighterId - 1u);
					if (p.hasMii)
					{
						rec.mii_class = cls;
						rec.voice = p.miiVoice;
						rec.hat_id = p.miiHatId;
						rec.outfit_id = p.miiOutfitId;
						rec.fav_color = p.miiFavColor;
						rec.flags = p.miiCustomSize ? smash4_online::kMiiSyncFlagCustomSize : 0u;
						rec.ffl_store_data = p.miiStoreData;
						if (!smash4_online::scrub_custom_mii_sync_record_name(rec) ||
						    !smash4_online::sanitize_custom_mii_sync_record(rec, s.allowCustomMiiSize))
							(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
					}
					else
					{
						(void)smash4_online::build_default_custom_mii_sync_record(cls, rec);
					}
					picojson::object mo;
					mo["miiClass"] = picojson::value(static_cast<double>(rec.mii_class));
					mo["voice"] = picojson::value(static_cast<double>(rec.voice));
					mo["hatId"] = picojson::value(static_cast<double>(rec.hat_id));
					mo["outfitId"] = picojson::value(static_cast<double>(rec.outfit_id));
					mo["favColor"] = picojson::value(static_cast<double>(rec.fav_color));
					mo["customSize"] = picojson::value(rec.has_custom_size());
					picojson::array spArr;
					for (uint8_t sp : p.customSpecials)
						spArr.emplace_back(static_cast<double>(sp <= 2u ? sp : 0u));
					mo["specials"] = picojson::value(std::move(spArr));
					mo["storeDataHex"] = picojson::value(
						smash4_online::bytes_to_lower_hex(rec.ffl_store_data.data(), rec.ffl_store_data.size()));
					po["mii"] = picojson::value(std::move(mo));
#endif
				}
				parr.emplace_back(po);
			}
			o["players"] = picojson::value(parr);
			return picojson::value(o).serialize();
		}
	} // namespace Detail

	namespace
	{
		bool DeserializeMatchSetupJson(const std::string& json, MatchSetup& out, uint8_t& gcMaskOut)
		{
			picojson::value v;
			if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(json) ||
			    !picojson::parse(v, json).empty() || !v.is<picojson::object>())
				return false;
			const auto& o = v.get<picojson::object>();
			auto safeInt = [](double raw, int lo, int hi, int fallback) noexcept -> int {
				if (!std::isfinite(raw))
					return fallback;
				if (raw < static_cast<double>(lo))
					return lo;
				if (raw > static_cast<double>(hi))
					return hi;
				return static_cast<int>(raw);
			};
			auto num = [&](const char* k, double d) {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<double>() && std::isfinite(it->second.get<double>()))
					? it->second.get<double>()
					: d;
			};
			auto bl = [&](const char* k, bool d) {
				auto it = o.find(k);
				return (it != o.end() && it->second.is<bool>()) ? it->second.get<bool>() : d;
			};
			out = {};
			out.stageId = static_cast<uint8_t>(safeInt(num("stageId", 1.0), 0, 255, 1));
			out.stageForm = static_cast<uint8_t>(safeInt(num("stageForm", 0.0), 0, 3, 0));
			out.bgmId = 0xFFu;
			out.stockCount = static_cast<uint8_t>(safeInt(num("stockCount", 2.0), 1, 99, 2));
			out.timeMinutes = static_cast<uint8_t>(safeInt(num("timeMinutes", 6.0), 0, 99, 6));
			out.teamBattle = bl("teamBattle", false);
			out.teamAttack = bl("teamAttack", true);
			out.allowCustomMiiSize = bl("allowCustomMiiSize", false);
			out.customSpecialsEnabled = bl("customSpecialsEnabled", false);
			out.pauseEnabled = false;
			out.autoSkipResults = true;
			out.saltyRunback = false;
			out.rankedMode = false;
			out.startNetSession = false;
			gcMaskOut = static_cast<uint8_t>(safeInt(num("gcSlotMask", 0.0), 0, 255, 0));
			if (auto it = o.find("matchSeed"); it != o.end() && it->second.is<std::string>())
				out.matchSeed = std::strtoull(it->second.get<std::string>().c_str(), nullptr, 10);
			if (auto it = o.find("players"); it != o.end() && it->second.is<picojson::array>())
			{
				for (const auto& pv : it->second.get<picojson::array>())
				{
					if (!pv.is<picojson::object>()) continue;
					const auto& po = pv.get<picojson::object>();
					auto pnum = [&](const char* k, double d) {
						auto pit = po.find(k);
						return (pit != po.end() && pit->second.is<double>() && std::isfinite(pit->second.get<double>()))
							? pit->second.get<double>()
							: d;
					};
					auto pbl = [&](const char* k, bool d) {
						auto pit = po.find(k);
						return (pit != po.end() && pit->second.is<bool>()) ? pit->second.get<bool>() : d;
					};
					const int slot = safeInt(pnum("slot", -1.0), -1, 7, -1);
					if (slot < 0 || slot >= 4) continue;
					auto& p = out.players[slot];
					p.active = pbl("active", false);
					p.isCpu = pbl("isCpu", false);
					p.fighterId = static_cast<uint8_t>(safeInt(pnum("fighterId", 255.0), 0, 255, 255));
					p.costumeId = static_cast<uint8_t>(safeInt(pnum("costumeId", 0.0), 0, 255, 0));
					p.teamId = static_cast<uint8_t>(safeInt(pnum("teamId", 0.0), 0, 3, 0));
					p.cpuLevel = static_cast<uint8_t>(safeInt(pnum("cpuLevel", 0.0), 0, 9, 0));
					p.padSlot = static_cast<int8_t>(safeInt(pnum("padSlot", -1.0), -1, 15, -1));
					if (auto pit = po.find("nametag"); pit != po.end() && pit->second.is<std::string>())
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						p.nametag = smash4_online::filter_synced_custom_nametag(
							smash4_online::sanitize_replay_display_text(pit->second.get<std::string>(), 32u));
#else
						p.nametag = pit->second.get<std::string>().substr(0, 32u);
#endif
					}
					if (auto pit = po.find("displayName"); pit != po.end() && pit->second.is<std::string>())
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						p.displayName = smash4_online::sanitize_replay_display_text(pit->second.get<std::string>(), 32u);
#else
						p.displayName = pit->second.get<std::string>().substr(0, 32u);
#endif
					}
					if (auto pit = po.find("connectCode"); pit != po.end() && pit->second.is<std::string>())
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						p.connectCode = smash4_online::sanitize_replay_display_text(pit->second.get<std::string>(), 16u);
#else
						p.connectCode = pit->second.get<std::string>().substr(0, 16u);
#endif
					}
					p.hasKeyConfig = pbl("hasKeyConfig", false);
					if (p.hasKeyConfig)
					{
						if (auto pit = po.find("keyConfig"); pit != po.end() && pit->second.is<std::string>())
							HexToBytes(pit->second.get<std::string>(), p.keyConfig.data(), p.keyConfig.size());
#if defined(ENABLE_4GLORY_PLUGIN)
						smash4_online::sanitize_key_config(p.keyConfig, false);
#endif
					}
#if defined(ENABLE_4GLORY_PLUGIN)
					if (auto mit = po.find("mii"); mit != po.end() && mit->second.is<picojson::object>())
					{
						const auto& mo = mit->second.get<picojson::object>();
						auto mnum = [&](const char* k, double d) {
							auto it2 = mo.find(k);
							return (it2 != mo.end() && it2->second.is<double>() && std::isfinite(it2->second.get<double>()))
								? it2->second.get<double>()
								: d;
						};
						auto mbl = [&](const char* k, bool d) {
							auto it2 = mo.find(k);
							return (it2 != mo.end() && it2->second.is<bool>()) ? it2->second.get<bool>() : d;
						};
						if (auto hit = mo.find("storeDataHex"); hit != mo.end() && hit->second.is<std::string>())
						{
							smash4_online::CustomMiiSyncRecord rec{};
							if (smash4_online::hex_to_bytes_exact(
							        hit->second.get<std::string>(),
							        rec.ffl_store_data.data(),
							        rec.ffl_store_data.size()))
							{
								const int defCls = (p.fighterId >= 1u && p.fighterId <= 3u) ? static_cast<int>(p.fighterId - 1u) : 0;
								rec.mii_class = static_cast<uint8_t>(safeInt(mnum("miiClass", static_cast<double>(defCls)), 0, 2, defCls));
								rec.voice = static_cast<uint8_t>(safeInt(mnum("voice", 0.0), 0, 4, 0));
								rec.hat_id = static_cast<uint16_t>(safeInt(mnum("hatId", 0.0), 0, 65535, 0));
								rec.outfit_id = static_cast<uint16_t>(safeInt(mnum("outfitId", 0.0), 0, 65535, 0));
								rec.fav_color = static_cast<uint8_t>(safeInt(mnum("favColor", 0.0), 0, 11, 0));
								rec.flags = mbl("customSize", false) ? smash4_online::kMiiSyncFlagCustomSize : 0u;
								if (smash4_online::extract_ffl_fav_color(rec.ffl_store_data.data()) == rec.fav_color &&
								    smash4_online::sanitize_custom_mii_sync_record(rec, out.allowCustomMiiSize))
								{
									p.hasMii = true;
									p.miiClass = rec.mii_class;
									p.miiVoice = rec.voice;
									p.miiHatId = rec.hat_id;
									p.miiOutfitId = rec.outfit_id;
									p.miiFavColor = rec.fav_color;
									p.miiCustomSize = rec.has_custom_size();
									p.miiStoreData = rec.ffl_store_data;
								}
							}
						}
						if (auto sit = mo.find("specials"); sit != mo.end() && sit->second.is<picojson::array>())
						{
							const auto& sarr = sit->second.get<picojson::array>();
							for (size_t si = 0u; si < 4u && si < sarr.size(); ++si)
							{
								if (sarr[si].is<double>())
								{
									const int v = safeInt(sarr[si].get<double>(), 0, 2, 0);
									p.customSpecials[si] = static_cast<uint8_t>(v);
								}
							}
						}
					}
#endif
				}
			}
			return true;
		}
	} // namespace

	void OnConfirmedReplayFrame(uint32_t frame, uint8_t activeSlotMask, uint8_t gcSlotMask,
	                            const Rollback::PadInput inputs[4], const GameCube::PadStatus gcInputs[4],
	                            uint32_t checksum)
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return;
		BrawlOnlineCore::ReplayFrameRecord rec{};
		rec.frame = frame;
		rec.portsMask = activeSlotMask;
		rec.checksum = checksum;
		for (int s = 0; s < 4; ++s)
		{
			if (activeSlotMask & (1u << s))
				PackPadSlot(rec.padSlots[s].data(), (gcSlotMask & (1u << s)) != 0u, inputs[s], gcInputs[s]);
		}
		BrawlOnlineCore::ReplayRecordFrame(rec);
	}

	bool StartReplayPlayback(const std::string& path, std::string& errOut)
	{
		if (!g_eligible.load(std::memory_order_acquire) || !Rollback::HasBaseSnapshot())
		{
			errOut = "BaseSnapshot not ready for replay playback";
			return false;
		}
		BrawlOnlineCore::LoadedReplay loaded{};
		if (!BrawlOnlineCore::ReplayLoadForPlayback(path, loaded, errOut))
			return false;
		if (loaded.frames.empty())
		{
			errOut = "Replay contains zero frames";
			return false;
		}
		MatchSetup setup{};
		uint8_t gcMask = 0;
		if (!DeserializeMatchSetupJson(loaded.setupJson, setup, gcMask))
		{
			errOut = "Failed to parse replay SETP JSON";
			return false;
		}
		std::vector<Rollback::ReplayPlaybackFrame> playFrames;
		playFrames.reserve(loaded.frames.size());
		for (const auto& r : loaded.frames)
		{
			Rollback::ReplayPlaybackFrame pf{};
			pf.frame = r.frame;
			pf.portsMask = r.portsMask;
			pf.checksum = r.checksum;
			for (int s = 0; s < 4; ++s)
			{
				bool isGc = false;
				UnpackPadSlot(r.padSlots[s].data(), isGc, pf.inputs[s], pf.gcInputs[s]);
			}
			playFrames.push_back(std::move(pf));
		}
		g_gcSlotMask.store(gcMask, std::memory_order_release);
		Rollback::SetReplayPlayback(true, loaded.portsMask, gcMask, std::move(playFrames));
		cemuLog_log(LogType::Force, "[Smash4Replay] Starting playback of '{}' (frames={}, stage={}, seed=0x{:016x}, gcMask=0x{:x})",
			path, loaded.frames.size(), setup.stageId, setup.matchSeed, gcMask);
		return RequestMatchLaunch(setup);
	}


} // namespace Smash4Online
