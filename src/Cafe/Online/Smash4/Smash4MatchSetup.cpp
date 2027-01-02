#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/OS/libs/padscore/padscore.h"
#include "Cafe/Rollback/RollbackHarness.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "input/InputManager.h"
#include "input/emulated/WPADController.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/nametag_filter.h"
#include "wiiunet/smash4/crossplay_digest.h"
#include "wiiunet/smash4/session_seed.h"
#endif

namespace Smash4Online::Detail
{
	namespace
	{
		constexpr bool IsMiiUiFighterId(uint8_t fid) noexcept
		{
			return fid >= 1u && fid <= 3u;
		}

#if defined(ENABLE_4GLORY_PLUGIN)
		smash4_online::CustomMiiSyncRecord PlayerSetupToMiiRecord(const PlayerSetup& p) noexcept
		{
			smash4_online::CustomMiiSyncRecord rec{};
			rec.mii_class = p.miiClass;
			rec.voice = p.miiVoice;
			rec.hat_id = p.miiHatId;
			rec.outfit_id = p.miiOutfitId;
			rec.fav_color = p.miiFavColor;
			rec.flags = p.miiCustomSize ? smash4_online::kMiiSyncFlagCustomSize : 0u;
			rec.ffl_store_data = p.miiStoreData;
			return rec;
		}

		void ApplyMiiRecordToPlayerSetup(const smash4_online::CustomMiiSyncRecord& rec, PlayerSetup& p) noexcept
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

		bool ResolveEffectiveMiiForPlayer(const PlayerSetup& p,
		                                  bool allowCustomSize,
		                                  smash4_online::CustomMiiSyncRecord& out) noexcept
		{
			if (!IsMiiUiFighterId(p.fighterId))
				return false;
			const uint8_t cls = static_cast<uint8_t>(p.fighterId - 1u);
			if (p.hasMii)
			{
				out = PlayerSetupToMiiRecord(p);
				out.mii_class = cls;
				if (smash4_online::scrub_custom_mii_sync_record_name(out) &&
				    smash4_online::sanitize_custom_mii_sync_record(out, allowCustomSize))
					return true;
			}
			return smash4_online::build_default_custom_mii_sync_record(cls, out);
		}

		bool ResolveEffectiveMiiForSlot(uint32_t slot,
		                                const PlayerSetup& p,
		                                bool allowCustomSize,
		                                smash4_online::CustomMiiSyncRecord& out,
		                                bool* outFromPeerAppBlob = nullptr) noexcept
		{
			if (outFromPeerAppBlob)
				*outFromPeerAppBlob = false;
			if (!IsMiiUiFighterId(p.fighterId))
				return false;
			PlayerSetup effectivePlayer = p;
			if (!effectivePlayer.hasMii && IsForGloryMode())
			{
				std::vector<uint8_t> peerBlob;
				if (ForGloryOnline::CoreBackend::GetPeerHandshakeAppBlob(static_cast<int>(slot), peerBlob) &&
				    !peerBlob.empty())
				{
					const uint8_t* innerData = nullptr;
					size_t innerLen = 0u;
					Rollback::UnwrapHandshakeSetupKeyBlob(peerBlob.data(), peerBlob.size(), innerData, innerLen);
					smash4_online::DecodedHandshakeAppBlob dec{};
					if (innerData != nullptr && innerLen > 0u &&
					    smash4_online::decode_handshake_app_blob(
					        innerData, innerLen, dec, allowCustomSize) &&
					    dec.has_custom_mii &&
					    dec.custom_mii.mii_class == static_cast<uint8_t>(p.fighterId - 1u))
					{
						ApplyMiiRecordToPlayerSetup(dec.custom_mii, effectivePlayer);
						if (outFromPeerAppBlob)
							*outFromPeerAppBlob = true;
					}
				}
			}
			return ResolveEffectiveMiiForPlayer(effectivePlayer, allowCustomSize, out);
		}

		// Resolves the local-render Mii record written into guest RAM (CSS block, MatchPlayerSetup,
		// GuestMiiManager). When (!hasFflRes || FORGLORY_DEFAULT_MIIS_ONLY=1) and the test override
		// is not set, renders clean default Trophy Mii face + hat=0 + outfit=0 + default class color
		// locally while preserving exact deterministic (height, weight), fighterId, and specials.
		// Wire (S4M2/S4AB), replays (S4MT), and live spectate (S4SH) still use the real custom Mii.
		bool ResolveLocalRenderMiiForSlot(uint32_t slot,
		                                  const PlayerSetup& p,
		                                  bool allowCustomSize,
		                                  smash4_online::CustomMiiSyncRecord& out,
		                                  bool* outFromPeerAppBlob = nullptr) noexcept
		{
			smash4_online::CustomMiiSyncRecord realRec{};
			if (!ResolveEffectiveMiiForSlot(slot, p, allowCustomSize, realRec, outFromPeerAppBlob))
				return false;
			if (ForGloryOnline::Extensions::ShouldForceDefaultMiiAppearance())
			{
				return smash4_online::build_default_appearance_mii_override(realRec, allowCustomSize, out);
			}
			out = realRec;
			return true;
		}

		// Writes UTF-16BE Mii fighter display name into MatchPlayerSetup +0x66 (64 chars, read by
		// Battle HUD 0x02653FA8, Lumen "mii_name" 0x030ECE30, and Results 0x0237A414) and +0x10 (11 chars).
		void WriteUtf16BeMiiName(uint32_t mpBase, std::string_view asciiName) noexcept
		{
			constexpr uint32_t kLongCap = 63u;
			size_t nLong = 0u;
			for (size_t i = 0u; i < asciiName.size() && nLong < kLongCap; ++i)
			{
				const unsigned char ch = static_cast<unsigned char>(asciiName[i]);
				if (ch >= 0x20u && ch < 0x7Fu)
					WriteBE16(mpBase + smash4_online::kMpMiiDisplayNameOff + static_cast<uint32_t>(nLong++) * 2u, static_cast<uint16_t>(ch));
			}
			for (; nLong < 64u; ++nLong)
				WriteBE16(mpBase + smash4_online::kMpMiiDisplayNameOff + static_cast<uint32_t>(nLong) * 2u, 0u);

			constexpr uint32_t kShortCap = 10u;
			size_t nShort = 0u;
			for (size_t i = 0u; i < asciiName.size() && nShort < kShortCap; ++i)
			{
				const unsigned char ch = static_cast<unsigned char>(asciiName[i]);
				if (ch >= 0x20u && ch < 0x7Fu)
					WriteBE16(mpBase + smash4_online::kMpMiiShortNameOff + static_cast<uint32_t>(nShort++) * 2u, static_cast<uint16_t>(ch));
			}
			for (; nShort < 11u; ++nShort)
				WriteBE16(mpBase + smash4_online::kMpMiiShortNameOff + static_cast<uint32_t>(nShort) * 2u, 0u);
		}
#endif
	} // namespace
	uint32_t Crc32Bytes(const uint8_t* data, size_t len) noexcept
	{
		uint32_t crc = 0xFFFFFFFFu;
		for (size_t i = 0; i < len; ++i)
		{
			crc ^= data[i];
			for (int b = 0; b < 8; ++b)
				crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
		}
		return ~crc;
	}

	uint64_t Fnv1a64Bytes(const uint8_t* data, size_t len, uint64_t seed) noexcept
	{
		uint64_t h = seed;
		for (size_t i = 0; i < len; ++i)
		{
			h ^= data[i];
			h *= 1099511628211ULL;
		}
		return h;
	}

	uint32_t ComputeAction9Mask(const std::array<uint8_t, 60>& kc) noexcept
	{
		uint32_t mask = 0u;
		if (kc[14] == 9u)
		{
			mask = 0x00000C00u;
			if (kc[17] == 9u)
				mask |= 0x00000030u;
			else
			{
				if (kc[15] == 9u) mask |= 0x00000010u;
				if (kc[16] == 9u) mask |= 0x00000020u;
			}
		}
		else
		{
			if (kc[12] == 9u) mask |= 0x00000400u;
			if (kc[13] == 9u) mask |= 0x00000800u;
			if (kc[17] == 9u)
				mask |= 0x00000030u;
			else
			{
				if (kc[15] == 9u) mask |= 0x00000010u;
				if (kc[16] == 9u) mask |= 0x00000020u;
			}
		}
		if (kc[18] == 9u) mask |= 0x00000008u;
		if (kc[19] == 9u) mask |= 0x00020000u;
		return mask;
	}

	void WriteUtf16BeNametag(uint32_t slotBase, const std::string& utf8) noexcept
	{
		std::string clean = utf8;
#if defined(ENABLE_4GLORY_PLUGIN)
		clean = smash4_online::filter_synced_custom_nametag(utf8);
#endif
		if (clean.empty())
		{
			WriteU8(slotBase + 0xE6u, 0u);
			for (uint32_t i = 0; i < 11; ++i)
				WriteBE16(slotBase + 0xE8u + i * 2u, 0u);
			return;
		}
		WriteU8(slotBase + 0xE6u, 1u);
		size_t outIdx = 0u;
		for (size_t i = 0u; i < clean.size() && outIdx < 10u; )
		{
			uint32_t cp = static_cast<unsigned char>(clean[i]);
			if (cp < 0x80u)
			{
				++i;
			}
			else if ((cp & 0xE0u) == 0xC0u && i + 1u < clean.size())
			{
				cp = ((cp & 0x1Fu) << 6u) | (static_cast<unsigned char>(clean[i + 1u]) & 0x3Fu);
				i += 2u;
			}
			else if ((cp & 0xF0u) == 0xE0u && i + 2u < clean.size())
			{
				cp = ((cp & 0x0Fu) << 12u) |
				     ((static_cast<unsigned char>(clean[i + 1u]) & 0x3Fu) << 6u) |
				     (static_cast<unsigned char>(clean[i + 2u]) & 0x3Fu);
				i += 3u;
			}
			else
			{
				++i;
				continue;
			}
			if (cp >= 0x20u && cp < 0x10000u && !(cp >= 0xD800u && cp <= 0xDFFFu))
				WriteBE16(slotBase + 0xE8u + static_cast<uint32_t>(outIdx++) * 2u, static_cast<uint16_t>(cp));
		}
		if (outIdx == 0u)
			WriteU8(slotBase + 0xE6u, 0u);
		for (; outIdx < 11u; ++outIdx)
			WriteBE16(slotBase + 0xE8u + static_cast<uint32_t>(outIdx) * 2u, 0u);
	}

	uint8_t ResolveFighterCostumeCount(uint8_t fighterId) noexcept
	{
		// Query live mounted ui_character_db.bin costume count (falls back to 16 for Little Mac, 8 otherwise).
		const uint8_t dbCount = Smash4Theme::GetFighterCostumeCount(fighterId);
		return (dbCount >= 1u && dbCount <= 254u) ? dbCount : ((fighterId == kLittleMacFighterId) ? 16u : 8u);
	}

	bool ResolveRandomRosterIncludesDlc() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			const auto manifestSha256 = ForGloryOnline::CoreBackend::GetActiveManifestSha256();
			return smash4_online::manifest_allows_dlc_random_fighters(
				manifestSha256, /*default_include_dlc_when_zero=*/true);
		}
#endif
		// Standalone non-ForGlory builds default cleanly to the 48 base non-Mii fighters (4..51).
		return false;
	}

	// Deterministically resolve Random picks (0 or 200) across all peers using the shared
	// retail-parity Marsaglia Xorshift128 session no-repeat deck + anti-ditto rule
	// over the live mounted ui_character_db.bin playable non-Mii roster (falling back
	// to canonical 55 with DLC / 48 No-DLC if unprobed).
	void ResolveRandomFighters(MatchSetup& setup, std::string_view matchContext, uint32_t gameCounter) noexcept
	{
		const bool includeDlc = ResolveRandomRosterIncludesDlc();
		std::vector<uint8_t> dynamicRoster;
		Smash4Theme::GetEligibleRandomFighters(includeDlc, dynamicRoster);
		const std::span<const uint8_t> roster = !dynamicRoster.empty()
			? std::span<const uint8_t>(dynamicRoster)
			: smash4_online::eligible_random_fighter_roster(includeDlc);
		std::array<smash4_online::RandomFighterSlotState, 8> slots{};
		for (size_t s = 0u; s < setup.players.size(); ++s)
		{
			slots[s].active = setup.players[s].active;
			slots[s].fighter_id = setup.players[s].fighterId;
			slots[s].costume_id = setup.players[s].costumeId;
		}
		(void)smash4_online::resolve_random_fighters_for_match(
			matchContext, gameCounter, slots, roster, &ResolveFighterCostumeCount);
		for (size_t s = 0u; s < setup.players.size(); ++s)
		{
			if (!slots[s].was_resolved)
				continue;
			auto& p = setup.players[s];
			p.fighterId = slots[s].fighter_id;
			p.costumeId = slots[s].costume_id;
			cemuLog_log(LogType::Force, "[Smash4Online] Resolved Random slot {} -> fighter={} costume={} (game={}, roster={})",
				s, p.fighterId, p.costumeId, gameCounter, roster.size());
		}
	}

	// Retail Smash 4 Wii U Teams allows ALL 8 costumes freely (team identity uses colored HUD/outlines,
	// not Brawl/Melee 2-palette clamping, #307). Preserve the player's chosen costume index directly.
	uint8_t PickTeamColorCostume(uint8_t /*teamId*/, uint8_t baseCostume, uint8_t maxCostumes) noexcept
	{
		if (maxCostumes == 0u)
			return baseCostume;
		return static_cast<uint8_t>(baseCostume % maxCostumes);
	}

	// Preserve duplicate (fighterId, costumeId) picks online across 1v1, 2v2 Teams, FFA, and 3P-8P;
	// native Smash 4 Team-Ditto brightening (MatchPlayerSetup+0x07 sub_color) differentiates dittos.
	void ResolveColorClashes(MatchSetup& setup, bool /*enforceTeamColors*/) noexcept
	{
		ResolveMatchSetupColorClashes(setup, [](uint8_t fid) noexcept {
			return ResolveFighterCostumeCount(fid);
		});
	}

	uint32_t ReadLiveSubColorTableEntryCount(uint32_t fallbackCount) noexcept
	{
		if (!memory_isAddressRangeAccessible(kVaGlobalFighterParamPtr, 4u))
			return fallbackCount;
		const uint32_t globalParam = ReadBE32(kVaGlobalFighterParamPtr);
		if (globalParam < 0x10000000u ||
		    !memory_isAddressRangeAccessible(globalParam + kGlobalFighterParamSubColorCountOff, 8u))
			return fallbackCount;
		const uint32_t count = ReadBE32(globalParam + kGlobalFighterParamSubColorCountOff);
		const uint32_t dataPtr = ReadBE32(globalParam + kGlobalFighterParamSubColorCountOff + 4u);
		if (count == 0u || dataPtr < 0x10000000u)
			return 0u; // Fail-safe: loaded table is empty/unmapped -> clamp sub_color to 0
		if (count > 64u)
			return fallbackCount;
		if (!memory_isAddressRangeAccessible(dataPtr, count * 16u))
			return 0u;
		return count;
	}

	void ApplyOnlineSameSkinSubColorsToGuestMatchPlayers(bool onlineMatchEnabled) noexcept
	{
		if (!onlineMatchEnabled)
			return;
		std::array<SameSkinSlotInput, 8> inputs{};
		for (uint32_t slot = 0u; slot < 8u; ++slot)
		{
			const uint32_t mpBase = kVaMatchPlayerSetupBase + slot * kMatchPlayerSetupStride;
			if (!memory_isAddressRangeAccessible(mpBase, 0x66u))
				continue;
			const uint8_t uiFighterId = ReadU8(mpBase + 0x00u);
			const uint8_t internalFighterId = ReadU8(mpBase + 0x01u);
			const uint8_t playerType = ReadU8(mpBase + 0x02u);
			const uint8_t costumeId = ReadU8(mpBase + 0x08u);
			const bool isMii = (ReadU8(mpBase + 0x65u) != 0u) || IsMiiUiFighterId(uiFighterId);
			inputs[slot].active = (playerType != 2u && internalFighterId != 0xFFu);
			inputs[slot].fighterId = internalFighterId;
			inputs[slot].costumeId = costumeId;
			inputs[slot].isMii = isMii;
		}
		const uint32_t tableCount = ReadLiveSubColorTableEntryCount(kDefaultFallbackSubColorTableCount);
		const auto subColors = ComputeSameSkinSubColors(inputs, tableCount, true);
		bool anyBrightened = false;
		for (uint32_t slot = 0u; slot < 8u; ++slot)
		{
			const uint32_t mpBase = kVaMatchPlayerSetupBase + slot * kMatchPlayerSetupStride;
			if (!IsGuestWritable(mpBase + kMpSubColorOff, 1u))
				continue;
			uint8_t* ptr = memory_getPointerFromVirtualOffset(mpBase + kMpSubColorOff);
			Rollback::EnsureWritable(ptr, 1u);
			*ptr = subColors[slot];
			if (subColors[slot] > 0u)
				anyBrightened = true;
		}
		if (anyBrightened)
		{
			cemuLog_log(LogType::Force,
				"[Smash4Online] Applied native same-skin sub_color overlay tiers=[{},{},{},{},{},{},{},{}] (tableCount={})",
				static_cast<unsigned>(subColors[0]), static_cast<unsigned>(subColors[1]),
				static_cast<unsigned>(subColors[2]), static_cast<unsigned>(subColors[3]),
				static_cast<unsigned>(subColors[4]), static_cast<unsigned>(subColors[5]),
				static_cast<unsigned>(subColors[6]), static_cast<unsigned>(subColors[7]),
				tableCount);
		}
	}

	uint64_t ComputeMatchSetupKey(const MatchSetup& setup, uint8_t gcSlotMask) noexcept
	{
		// Mix full 32-byte active mod manifest SHA-256 so mismatched patch_*.asm / content mods never pass S4SK.
		std::array<uint8_t, 32> manifestSha256{};
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			manifestSha256 = ForGloryOnline::CoreBackend::GetActiveManifestSha256();
#endif
		// Mix active ruleset & handicap policy so peers with different rules/handicap never launch into Frame-0 desync.
		uint8_t style = 1u;
		uint8_t damageRatio = 10u;
		uint8_t itemFrequency = 0u;
		bool scoreDisplay = false;
		bool damageGauge = true;
		bool pauseEnabled = setup.pauseEnabled;
		(void)GetRoomRuleOverridesForMatch(style, damageRatio, itemFrequency, scoreDisplay, damageGauge, pauseEnabled);
		std::array<uint32_t, 3> roomItemMask{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		{
			std::lock_guard lk(g_mtx);
			roomItemMask = g_roomRules.itemSwitchMask;
		}
		const auto effItemMask = ResolveEffectiveOnlineItemSwitchMask(itemFrequency, roomItemMask);
		const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
		return ComputeMatchSetupKeyPure(
			setup, gcSlotMask, manifestSha256,
			style, damageRatio, itemFrequency, scoreDisplay, damageGauge, pauseEnabled, hcPol, effItemMask);
	}

#if defined(ENABLE_4GLORY_PLUGIN)
	namespace
	{
		struct LocalCrossplayDigestCache
		{
			std::mutex mtx;
			std::array<Rollback::DesyncDigestV2Summary, 16> ring{};
		};

		LocalCrossplayDigestCache& CrossplayDigestCache() noexcept
		{
			static LocalCrossplayDigestCache s_cache{};
			return s_cache;
		}

		bool ReadGuestMemSafeForDigest(uint32_t va, size_t len, uint8_t* dst) noexcept
		{
			if (!dst || len == 0u || va < 0x10000000u || !memory_isAddressRangeAccessible(va, static_cast<uint32_t>(len)))
				return false;
			std::memcpy(dst, memory_getPointerFromVirtualOffset(va), len);
			return true;
		}
	} // namespace

	bool BuildLocalHandshakeSetupKeyBlob(const MatchSetup& setup, int localSlot, uint8_t gcSlotMask, std::vector<uint8_t>& out) noexcept
	{
		const uint64_t setupKey = ComputeMatchSetupKey(setup, gcSlotMask);
		std::vector<uint8_t> innerMiiBlob;
		if (localSlot >= 0 && localSlot < 8)
		{
			const auto& lp = setup.players[static_cast<size_t>(localSlot)];
			if (IsMiiUiFighterId(lp.fighterId))
			{
				smash4_online::CustomMiiSyncRecord rec{};
				if (ResolveEffectiveMiiForPlayer(lp, setup.allowCustomMiiSize, rec))
					(void)smash4_online::encode_handshake_app_blob(nullptr, &rec, innerMiiBlob, setup.allowCustomMiiSize);
			}
		}
		return Rollback::EncodeHandshakeSetupKeyBlob(
			setupKey,
			setup.stageId,
			setup.stageForm,
			setup.matchSeed,
			innerMiiBlob.empty() ? nullptr : innerMiiBlob.data(),
			innerMiiBlob.size(),
			out);
	}

	bool StampLocalHandshakeSetupKeyBlobForLaunch(const MatchSetup& setup, int localSlot, uint8_t gcSlotMask) noexcept
	{
		if (!IsForGloryMode() || !setup.startNetSession)
			return false;
		std::vector<uint8_t> s4skBlob;
		if (!BuildLocalHandshakeSetupKeyBlob(setup, localSlot, gcSlotMask, s4skBlob))
			return false;
		ForGloryOnline::CoreBackend::SetLocalHandshakeAppBlob(s4skBlob.data(), s4skBlob.size());
		return true;
	}

	void ResetLocalCrossplayDigestCache() noexcept
	{
		auto& cache = CrossplayDigestCache();
		std::lock_guard lk(cache.mtx);
		cache.ring.fill(Rollback::DesyncDigestV2Summary{});
	}

	bool LookupLocalCrossplayDigest(int32_t frame, Rollback::DesyncDigestV2Summary& out) noexcept
	{
		out = Rollback::DesyncDigestV2Summary{};
		if (frame < 0)
			return false;
		auto& cache = CrossplayDigestCache();
		std::lock_guard lk(cache.mtx);
		for (const auto& entry : cache.ring)
		{
			if (entry.valid && entry.frame == frame)
			{
				out = entry;
				return true;
			}
		}
		return false;
	}
#endif

	void WriteCssRuleBlock(bool writeTeamBattle, bool teamBattle, uint8_t stockCount, uint8_t timeMinutes,
	                       bool teamAttack, bool pauseEnabled, uint8_t style, uint8_t damageRatio,
	                       bool scoreDisplay, bool damageGauge, uint8_t handicapMode,
	                       bool customFighters, bool sdPenalty2) noexcept
	{
		if (writeTeamBattle)
			WriteU8(kVaCssSelectionBlock + 0x458u, teamBattle ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x459u, handicapMode); // handicap_mode: 0=Off, 1=Auto, 2=On/Custom
		WriteU8(kVaCssSelectionBlock + 0x45Au, customFighters ? 1u : 0u); // custom_fighters: 0=Off, 1=On (#393)
		WriteU8(kVaCssSelectionBlock + 0x45Bu, style); // ruleMode: 0=Time, 1=Stock, 2=Coin
		WriteU8(kVaCssSelectionBlock + 0x45Cu, damageRatio); // launchRate (x10: 5..20)
		WriteBE32(kVaCssSelectionBlock + 0x460u, static_cast<uint32_t>(stockCount)); // Stock count (BE32!)
		WriteU8(kVaCssSelectionBlock + 0x467u, teamAttack ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x468u, timeMinutes); // Time minutes
		WriteU8(kVaCssSelectionBlock + 0x469u, pauseEnabled ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x46Au, scoreDisplay ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x46Bu, damageGauge ? 1u : 0u);
		WriteU8(kVaCssSelectionBlock + 0x46Cu, sdPenalty2 ? 0xFEu : 0xFFu); // sdPenalty: -1 or -2
	}


	void InjectPreBuildMatchSetup(const MatchSetup& setup) noexcept
	{
		uint8_t style = 1u;
		uint8_t damageRatio = 10u;
		uint8_t itemFreq = 0u;
		bool scoreDisplay = false;
		bool damageGauge = true;
		bool pauseEnabled = setup.pauseEnabled;
		(void)GetRoomRuleOverridesForMatch(style, damageRatio, itemFreq, scoreDisplay, damageGauge, pauseEnabled);
		const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
		const uint8_t handicapMode = hcPol.handicapMode;
		const uint16_t maxHandicapPct = hcPol.maxHandicapPct;

		// 1. Ruleset (live +0x00 and backup +0x4C pair inside appState)
		for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
		{
			const uint32_t r = kVaAppState + off;
			WriteU8(r + 0x00u, style);
			WriteU8(r + 0x01u, setup.timeMinutes);
			WriteU8(r + 0x02u, setup.stockCount);
			WriteU8(r + 0x03u, handicapMode); // Handicap mode: 0=Off (Vanilla), 2=On/Custom (4xM 1.8.2)
			WriteU8(r + 0x04u, damageRatio);
			WriteU8(r + 0x05u, 0u); // Stage choice: Choose
			WriteU8(r + 0x06u, setup.customSpecialsEnabled ? 1u : 0u); // Custom Fighters (#393)
			WriteU8(r + 0x0Au, setup.timeMinutes);
			WriteU8(r + 0x0Bu, setup.teamAttack ? 1u : 0u);
			WriteU8(r + 0x0Cu, pauseEnabled ? 1u : 0u);
			WriteU8(r + 0x0Du, scoreDisplay ? 1u : 0u);
			WriteU8(r + 0x0Fu, damageGauge ? 1u : 0u);
			WriteU8(r + 0x10u, setup.casual.sd_penalty_2 ? 0xFEu : 0xFFu); // SD penalty -1 or -2
			const size_t tailLen = 0x1Bu;
			if (IsGuestWritable(r, static_cast<uint32_t>(tailLen)))
			{
				uint8_t* rPtr = memory_getPointerFromVirtualOffset(r);
				Rollback::EnsureWritable(rPtr, tailLen);
				CanonicalizePreBuildAppStateTailBytes(rPtr, tailLen);
				if (setup.casual.special_smash.is_active())
				{
					const auto spBytes = setup.casual.special_smash.to_app_state_bytes();
					for (uint32_t i = 0u; i < 9u; ++i)
						rPtr[0x12u + i] = spBytes[i];
				}
			}
		}
		if (setup.casual.special_smash.is_active() &&
		    setup.casual.special_smash.vital == static_cast<uint8_t>(smash4_online::SpecialVital::kStamina))
		{
			const uint32_t hp = std::clamp<uint32_t>(
				setup.casual.special_smash.stamina_hp,
				smash4_online::kMinStaminaHp,
				smash4_online::kMaxStaminaHp);
			if (IsGuestWritable(kVaAppStateStaminaHpBase, 32u))
			{
				uint8_t* hpPtr = memory_getPointerFromVirtualOffset(kVaAppStateStaminaHpBase);
				Rollback::EnsureWritable(hpPtr, 32u);
				for (uint32_t slot = 0u; slot < 8u; ++slot)
					WriteBE32(kVaAppStateStaminaHpBase + slot * 4u, hp);
			}
		}
		// Items (canonical 96-bit item switch mask: fail-closed zeroed default unless room/replay enables items)
		std::array<uint32_t, 3> roomItemMask{ 0u, 0u, 0u };
		{
			std::lock_guard lk(g_mtx);
			roomItemMask = ((Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive()) &&
			                g_replayRuleOverrides.active)
				? g_replayRuleOverrides.itemSwitchMask
				: g_roomRules.itemSwitchMask;
		}
		itemFreq = ClampRetailItemFrequency(itemFreq);
		const auto effItemMask = ResolveEffectiveOnlineItemSwitchMask(itemFreq, roomItemMask);
		WriteU8(kVaAppState + 0xE4u, itemFreq);
		WriteBE32(kVaAppState + 0xE8u, effItemMask[0]);
		WriteBE32(kVaAppState + 0xECu, effItemMask[1]);
		WriteBE32(kVaAppState + 0xF0u, effItemMask[2]);
		// Global game mode: 1 (0x01) = Regular 4-Player Smash (slot 0), 50 (0x32) = 8-Player Smash (slot 3).
		uint8_t activePlayerCount = 0u;
		for (uint32_t slot = 0; slot < 8; ++slot)
		{
			if (setup.players[slot].active && setup.players[slot].fighterId != 0xFF)
				++activePlayerCount;
		}
		uint32_t globalMode = kSmash4GlobalMode4P;
		uint8_t smashSlot = kSmash4RuleSlot4P;
		ResolveSmash4GlobalModeAndSlot(activePlayerCount, globalMode, smashSlot);
		WriteU8(kVaAppState + 0x09u, smashSlot);
		WriteBE32(kVaGlobalModeId, globalMode);
		WriteCssRuleBlock(true, setup.teamBattle, setup.stockCount, setup.timeMinutes, setup.teamAttack,
			pauseEnabled, style, damageRatio, scoreDisplay, damageGauge, handicapMode,
			setup.customSpecialsEnabled, setup.casual.sd_penalty_2);
		uint32_t rememberedMiiSlot = ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
		int localMatchSlot = 0;
		{
			std::lock_guard lk(g_mtx);
			g_activeSetup.pauseEnabled = pauseEnabled;
			rememberedMiiSlot = g_rememberedMiiSlot;
			if (g_hasActiveHandover && g_activeHandover.localSlot >= 0 && g_activeHandover.localSlot < 8)
				localMatchSlot = g_activeHandover.localSlot;
			else if (g_inRoomSessionMode && g_lastRoomLocalSlot >= 0 && g_lastRoomLocalSlot < 4)
				localMatchSlot = g_lastRoomLocalSlot;
		}
		g_activeMatchPauseEnabled.store(pauseEnabled, std::memory_order_release);

		// 2. CSS selection block (0x1048BDCC): 8 x 0x80 slots + stage vote + selected_stage (+0x470)
		auto writeStage12 = [&](uint32_t addr) {
			if (!IsGuestWritable(addr, 12))
				return;
			uint8_t* dst = memory_getPointerFromVirtualOffset(addr);
			Rollback::EnsureWritable(dst, 12);
			std::memset(dst, 0, 12);
			dst[0] = setup.stageId;                          // raw/clicked UI stage ID
			dst[1] = setup.stageId;                          // resolved UI stage ID (read by sub_03019780 & sub_0301480C)
			dst[2] = (setup.stageForm == 0u) ? 1u : 0u;      // 1 = Normal, 0 = Omega (verified in sub_02245B18 & sub_030A9000)
			dst[8] = (setup.stageId == 19u)                  // Orbital Gate Assault (UI ID 19 -> internal 0x0C Assault)
				? static_cast<uint8_t>(std::clamp<int8_t>(setup.substageVariant, 0, 2))
				: 0u;
		};

#if defined(ENABLE_4GLORY_PLUGIN)
		std::array<bool, 8> miiAct{};
		std::array<uint8_t, 8> miiFids{};
		std::array<bool, 8> miiHas{};
		std::array<smash4_online::CustomMiiSyncRecord, 8> miiRecs{};
#endif

		for (uint32_t slot = 0; slot < 8; ++slot)
		{
			const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
			if (IsGuestWritable(sb, kCssSlotStride))
			{
				uint8_t* sbPtr = memory_getPointerFromVirtualOffset(sb);
				Rollback::EnsureWritable(sbPtr, kCssSlotStride);
				CanonicalizePreBuildCssSlotResidualBytes(sbPtr);
			}
			const auto& p = setup.players[slot];
			if (p.active && p.fighterId != 0xFF)
			{
				uint8_t slotHandicapIdx = 0u;
				uint16_t slotHandicapDmg = 0u;
				if (handicapMode == 2u && maxHandicapPct > 0u)
				{
					// Use synced/recorded per-slot handicapIdx for online netplay, replay, and spectate
					// (deterministic across peers); fall back to local CSS block only for offline launches.
					const uint8_t rawIdx = setup.startNetSession ? p.handicapIdx
						: ((Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive())
							? p.handicapIdx
							: ReadU8(sb + 0x18u + 0x00u));
#if defined(ENABLE_4GLORY_PLUGIN)
					slotHandicapIdx = smash4_online::guest_layout::clamp_handicap_idx(rawIdx, maxHandicapPct);
					slotHandicapDmg = smash4_online::guest_layout::handicap_damage_for_idx(slotHandicapIdx);
#else
					slotHandicapIdx = ClampRetailHandicapIdx(rawIdx, maxHandicapPct);
					slotHandicapDmg = RetailHandicapDamageForIdx(slotHandicapIdx);
#endif
				}
				WriteU8(sb + 0x18u + 0x00u, slotHandicapIdx);
				WriteBE16(kVaCssSelectionBlock + 0x448u + slot * 2u, slotHandicapDmg);
				WriteU8(sb + 0x18u + 0x01u, p.isCpu ? p.cpuLevel : 0u);
				WriteU8(sb + 0x18u + 0x02u, p.fighterId); // display fighterId
				WriteU8(sb + 0x18u + 0x03u, 0xFFu);       // coin placed (not held in hand)
				WriteU8(sb + 0x18u + 0x04u, p.costumeId); // display costumeId
				WriteU8(sb + 0x18u + 0x05u, setup.teamBattle ? p.teamId : 0u);
				WriteU8(sb + 0x18u + 0x06u, p.isCpu ? 0u : 2u); // CSS Selection Block: 0=CPU, 1=Empty, 2=HUMAN, 3=amiibo
				WriteU8(sb + 0x18u + 0x07u, p.fighterId);
				WriteU8(sb + 0x18u + 0x08u, p.costumeId);
				WriteU8(sb + 0x18u + 0x09u, static_cast<uint8_t>(slot));
				for (uint32_t i = 0u; i < 6u; ++i)
					WriteU8(sb + 0x18u + 0x10u + i, 0u); // zero equipment stat modifiers

				// Write custom specials (+0x0C..+0x0F) and Mii outfit/hat/favColor (+0x1A/+0x1C/+0x1E)
				// BEFORE BuildMatchFromCSS (0x03013228..0x0301325C) copies & preloads fighter assets.
				const bool isMii = IsMiiUiFighterId(p.fighterId);
				const bool allowSpecialsForSlot = setup.customSpecialsEnabled || isMii;
				for (uint32_t i = 0u; i < 4u; ++i)
				{
					const uint8_t sp = allowSpecialsForSlot ? std::min<uint8_t>(p.customSpecials[i], 2u) : 0u;
					WriteU8(sb + 0x18u + 0x0Cu + i, sp);
				}
#if defined(ENABLE_4GLORY_PLUGIN)
				miiAct[slot] = true;
				miiFids[slot] = p.fighterId;
				if (isMii)
				{
					uint32_t liveMiiSlot = ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
					if (memory_isAddressRangeAccessible(sb + 0x18u + smash4_online::kCssSelMiiSlotOff, 4u))
						liveMiiSlot = ReadBE32(sb + 0x18u + smash4_online::kCssSelMiiSlotOff);
					const bool isLocalSlot = (static_cast<int>(slot) == localMatchSlot);
					const bool userPickedMiiThisVisit = isLocalSlot && g_cssVisitMiiRestore.HasUserSelected();
					const uint32_t validMiiSlot = ResolvePreBuildCssMiiSaveSlot(
						p.fighterId,
						setup.startNetSession,
						isLocalSlot,
						[&]() noexcept {
							return ForGloryOnline::Hygiene::ResolvePostMatchCssMiiSaveSlot(
								p.fighterId, rememberedMiiSlot, liveMiiSlot,
								[](uint32_t candSlot, uint8_t expectedClass) noexcept {
									return ForGloryOnline::Extensions::IsSystemDataMiiSlotMatchingClass(
										candSlot, expectedClass);
								},
								userPickedMiiThisVisit);
						},
						[&]() noexcept {
							return ForGloryOnline::Hygiene::ResolveValidCssMiiSaveSlot(
								p.fighterId, liveMiiSlot, ForGloryOnline::Hygiene::kInvalidMiiSaveSlot);
						});
					smash4_online::CustomMiiSyncRecord resolved{};
					if (ResolveLocalRenderMiiForSlot(slot, p, setup.allowCustomMiiSize, resolved))
					{
						WriteBE16(sb + 0x18u + smash4_online::kCssSelMiiOutfitIdOff, resolved.outfit_id);
						WriteBE16(sb + 0x18u + smash4_online::kCssSelMiiHatIdOff, resolved.hat_id);
						// BuildMatchFromCSS 0x03013238 reads sel_base + 0x1E via lbz (single u8)!
						WriteU8(sb + 0x18u + smash4_online::kCssSelMiiFavColorOff, resolved.fav_color);
						WriteU8(sb + 0x18u + smash4_online::kCssSelMiiFavColorOff + 1u, 0u);
						// Preserve/inject a valid SaveData Mii slot (<99) BEFORE BuildMatchFromCSS /
						// kVaStageSetPractice so PracticeScene mounts the Mii body/motionpack cleanly.
						WriteBE32(sb + 0x18u + smash4_online::kCssSelMiiSlotOff, validMiiSlot);
						miiHas[slot] = true;
						miiRecs[slot] = resolved;
					}
					else
					{
						WriteBE16(sb + 0x18u + smash4_online::kCssSelMiiOutfitIdOff, 0u);
						WriteBE16(sb + 0x18u + smash4_online::kCssSelMiiHatIdOff, 0u);
						WriteU8(sb + 0x18u + smash4_online::kCssSelMiiFavColorOff, 0u);
						WriteU8(sb + 0x18u + smash4_online::kCssSelMiiFavColorOff + 1u, 0u);
						WriteBE32(sb + 0x18u + smash4_online::kCssSelMiiSlotOff, validMiiSlot);
					}
				}
				else
				{
					WriteBE16(sb + 0x18u + smash4_online::kCssSelMiiOutfitIdOff, 0u);
					WriteBE16(sb + 0x18u + smash4_online::kCssSelMiiHatIdOff, 0u);
					WriteU8(sb + 0x18u + smash4_online::kCssSelMiiFavColorOff, 0u);
					WriteU8(sb + 0x18u + smash4_online::kCssSelMiiFavColorOff + 1u, 0u);
					ClearNonMiiCssSlotCustomMoveFields(sb, static_cast<uint8_t>(p.isCpu ? 3u : 2u), p.fighterId,
						setup.customSpecialsEnabled);
				}
#else
				ClearNonMiiCssSlotCustomMoveFields(sb, static_cast<uint8_t>(p.isCpu ? 3u : 2u), p.fighterId,
					setup.customSpecialsEnabled);
#endif
				// Also bind pad slot in appState + 0xB58 (8 x 12B) and zero trailing bytes
				const uint32_t padEntry = kVaAppState + 0xB58u + slot * 12u;
				WriteU8(padEntry + 0x00u, static_cast<uint8_t>(p.isCpu ? -1 : (p.padSlot >= 0 ? p.padSlot : static_cast<int8_t>(slot))));
				WriteU8(padEntry + 0x01u, 120u); // default keyconfig idx (overridden by SetSlotKeyConfig hook)
				for (uint32_t i = 0x02u; i < 12u; ++i)
					WriteU8(padEntry + i, 0u);
			}
			else
			{
				WriteU8(sb + 0x18u + 0x00u, 0u);
				WriteBE16(kVaCssSelectionBlock + 0x448u + slot * 2u, 0u);
				WriteU8(sb + 0x18u + 0x01u, 0u);
				WriteU8(sb + 0x18u + 0x02u, 0xFFu);
				WriteU8(sb + 0x18u + 0x03u, 0xFFu);
				WriteU8(sb + 0x18u + 0x04u, 0u);
				WriteU8(sb + 0x18u + 0x05u, 0u);
				WriteU8(sb + 0x18u + 0x06u, 1u); // 1=Empty/Disabled
				WriteU8(sb + 0x18u + 0x07u, 0xFFu);
				WriteU8(sb + 0x18u + 0x08u, 0u);
				WriteU8(sb + 0x18u + 0x09u, static_cast<uint8_t>(slot));
				for (uint32_t i = 0u; i < 4u; ++i)
					WriteU8(sb + 0x18u + 0x0Cu + i, 0u);
				for (uint32_t i = 0u; i < 6u; ++i)
					WriteU8(sb + 0x18u + 0x10u + i, 0u);
#if defined(ENABLE_4GLORY_PLUGIN)
				WriteBE16(sb + 0x18u + smash4_online::kCssSelMiiOutfitIdOff, 0u);
				WriteBE16(sb + 0x18u + smash4_online::kCssSelMiiHatIdOff, 0u);
				WriteU8(sb + 0x18u + smash4_online::kCssSelMiiFavColorOff, 0u);
				WriteU8(sb + 0x18u + smash4_online::kCssSelMiiFavColorOff + 1u, 0u);
#endif
				ClearNonMiiCssSlotCustomMoveFields(sb, 1u, 0xFFu);
				const uint32_t padEntry = kVaAppState + 0xB58u + slot * 12u;
				WriteU8(padEntry + 0x00u, static_cast<uint8_t>(-1));
				WriteU8(padEntry + 0x01u, 120u);
				for (uint32_t i = 0x02u; i < 12u; ++i)
					WriteU8(padEntry + i, 0u);
			}
			writeStage12(sb + 0x74u);
		}
		writeStage12(kVaCssSelectionBlock + kCssStageBlockOff);
		if (IsGuestWritable(kVaCssSelectionBlock, 0x4B4u))
		{
			uint8_t* cssPtr = memory_getPointerFromVirtualOffset(kVaCssSelectionBlock);
			Rollback::EnsureWritable(cssPtr, 0x4B4u);
			CanonicalizePreBuildCssRulePaddingAndPadTable(cssPtr, 0x4B4u, setup);
		}

		// 3. Seed Master PRNG (0x105759C0..0x105759CF) and deterministic BattleScene::OnSimStart
		//    battleInitSeed in LocalCssBlock + 0x48C (0x1048C258) so BuildMatchFromCSS copies an
		//    identical seed into MatchRuleSetup + 0xA8 (0x10470DD8) before Stage::ShuffleSpawnPoints.
		const uint64_t seed64 = (setup.matchSeed != 0ull) ? setup.matchSeed : 0x534D345355533330ULL;
		const uint32_t sHi = static_cast<uint32_t>((seed64 >> 32) & 0xFFFFFFFFu);
		const uint32_t sLo = static_cast<uint32_t>(seed64 & 0xFFFFFFFFu);
		const uint32_t battleInitSeed = ComputeCanonicalBattleInitSeed(seed64);
		WriteBE32(kVaCssSelectionBlock + 0x48Cu, battleInitSeed);
		WriteBE32(kVaMasterPrng + 0x00u, sHi ? sHi : 0x12345678u);
		WriteBE32(kVaMasterPrng + 0x04u, sLo ? sLo : 0x9ABCDEF0u);
		WriteBE32(kVaMasterPrng + 0x08u, (sHi ^ 0xA5A55A5Au) | 1u);
		WriteBE32(kVaMasterPrng + 0x0Cu, (sLo ^ 0x5A5AA5A5u) | 1u);

		// 4. Register synchronized Mii FFLStoreData into GuestMiiManager (*(0x102F7350)) slots 1..8 & 9..11
		//    BEFORE BuildMatchFromCSS executes so native Mii construction sees every player's exact face/size.
#if defined(ENABLE_4GLORY_PLUGIN)
		(void)ForGloryOnline::Extensions::InjectGuestMiiManagerSlots(
			miiAct, miiFids, miiHas, miiRecs, setup.allowCustomMiiSize);
#endif
		// 5. Seal guest 0x10575700 KPAD warm-up/connected state, PadKpad+0x98, and padscore virtual latches
		//    identically across all peers before Frame 0 so mixed GC/Wiimote/Nunchuk matches never desync.
		CanonicalizeGuestKpadStateForMatch(setup);
	}

	uint8_t DetectActiveLocalNativeKpadPadType(uint8_t* outNormalizedWpadDevType) noexcept
	{
		if (outNormalizedWpadDevType)
			*outNormalizedWpadDevType = static_cast<uint8_t>(kWAPDevURCC);
		const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
		if (activeSrc != LocalPadSource::Kpad)
			return 0u;
		const uint32_t activeCh = std::min<uint32_t>(
			GetActiveLocalKpadChannel(),
			static_cast<uint32_t>(InputManager::kMaxWPADControllers - 1));
		uint8_t rawDevType = static_cast<uint8_t>(kWAPDevURCC);
		bool found = false;
		if (RollbackHarness::IsVirtualControllerActive())
		{
			uint8_t vDevType = static_cast<uint8_t>(kWAPDevURCC);
			bool vConn = false;
			uint32_t vSeq = 0u;
			if (RollbackHarness::GetVirtualControllerHub().TryGetVirtualKpadInfo(
			        static_cast<int32_t>(activeCh), vDevType, vConn, vSeq) && vConn)
			{
				rawDevType = vDevType;
				found = true;
			}
		}
		if (!found)
		{
			auto& im = InputManager::instance();
			if (const auto ctrl = im.get_wpad_controller(activeCh))
			{
				rawDevType = static_cast<uint8_t>(ctrl->get_device_type());
				found = true;
			}
			else
			{
				for (size_t ch = 0u; ch < InputManager::kMaxWPADControllers; ++ch)
				{
					if (const auto fallback = im.get_wpad_controller(ch))
					{
						rawDevType = static_cast<uint8_t>(fallback->get_device_type());
						found = true;
						break;
					}
				}
			}
		}
		const uint8_t norm = Rollback::NormalizeKpadDevTypeForTitle(rawDevType, false);
		if (outNormalizedWpadDevType)
			*outNormalizedWpadDevType = norm;
		if (norm == static_cast<uint8_t>(kWAPDevCore))
			return 3u; // smash4_online::PadType::kWiimote
		if (norm == static_cast<uint8_t>(kWAPDevFreestyle))
			return 4u; // smash4_online::PadType::kNunchuk
		return 0u;     // Classic / Pro run losslessly via HPAD crossplay
	}

	void CanonicalizeGuestKpadStateForMatch(const MatchSetup& setup) noexcept
	{
		PublishRollbackSlotPadTypesFromSetup(setup);
		// Skip guest KPAD state mutation on pure HPAD/GC matches so host Pro/Classic/Wiimote
		// controllers keep their existing CSS connection state untouched (0% interference).
		bool anyKpadSlot = false;
		for (size_t s = 0u; s < 8u; ++s)
		{
			const auto& p = setup.players[s];
			if (p.active && !p.isCpu && p.padSlot >= 2 && p.padSlot <= 8)
			{
				anyKpadSlot = true;
				break;
			}
		}
		if (!anyKpadSlot)
			return;

		constexpr uint32_t kVaKpadStateTable = 0x10575700u;
		constexpr uint32_t kKpadStateTableBytes = 7u * 0x24u;
		constexpr uint32_t kVaKpadLastDecodedPtrs = 0x105757FCu;
		constexpr uint32_t kKpadLastDecodedBytes = 7u * 4u;
		constexpr uint32_t kVaPadManagerKpadTable = 0x10575824u; // 0x1057581C + 2*4 (slots 2..8 = KPAD 0..6)
		constexpr uint32_t kPadKpadObjSize = 0xFA0u;

		uint8_t* stateTablePtr = nullptr;
		if (IsGuestWritable(kVaKpadStateTable, kKpadStateTableBytes))
		{
			stateTablePtr = memory_getPointerFromVirtualOffset(kVaKpadStateTable);
			Rollback::EnsureWritable(stateTablePtr, kKpadStateTableBytes);
		}
		uint8_t* lastDecodedPtr = nullptr;
		if (IsGuestWritable(kVaKpadLastDecodedPtrs, kKpadLastDecodedBytes))
		{
			lastDecodedPtr = memory_getPointerFromVirtualOffset(kVaKpadLastDecodedPtrs);
			Rollback::EnsureWritable(lastDecodedPtr, kKpadLastDecodedBytes);
		}
		std::array<uint8_t*, 7> padKpadPtrs{};
		if (memory_isAddressRangeAccessible(kVaPadManagerKpadTable, 7u * 4u))
		{
			for (uint32_t ch = 0u; ch < 7u; ++ch)
			{
				const uint32_t wrapperPtr = ReadBE32(kVaPadManagerKpadTable + ch * 4u);
				if (wrapperPtr < 0x10000000u || !memory_isAddressRangeAccessible(wrapperPtr + 0x08u, 4u))
					continue;
				const uint32_t innerPtr = ReadBE32(wrapperPtr + 0x08u);
				if (innerPtr < 0x10000000u || !IsGuestWritable(innerPtr, kPadKpadObjSize))
					continue;
				uint8_t* pk = memory_getPointerFromVirtualOffset(innerPtr);
				Rollback::EnsureWritable(pk, kPadKpadObjSize);
				padKpadPtrs[ch] = pk;
			}
		}
		const uint8_t activeVirtualChMask =
			CanonicalizeGuestKpadStateBuffers(setup, stateTablePtr, lastDecodedPtr, padKpadPtrs);
		padscore::CanonicalizeVirtualKpadStateForMatchStart(activeVirtualChMask);
	}

	// Patch post-build MatchPlayerSetup[8] nametags, resolved costumes, equipment, Special Smash, and PRNG inside LaunchMelee.
	void ApplyPostBuildMatchSetup(const MatchSetup& setup, PoyoBridge::GuestHookContext* ctx) noexcept
	{
		uint8_t style = 1u, damageRatio = 10u, itemFreq = 0u;
		bool scoreDisp = false, damageGauge = true, pauseNorm = setup.pauseEnabled;
		(void)GetRoomRuleOverridesForMatch(style, damageRatio, itemFreq, scoreDisp, damageGauge, pauseNorm);
		const bool specialActive = setup.casual.special_smash.is_active();
		const bool staminaActive =
			specialActive && setup.casual.special_smash.vital == static_cast<uint8_t>(smash4_online::SpecialVital::kStamina);
		const bool damage300Active =
			specialActive && setup.casual.special_smash.vital == static_cast<uint8_t>(smash4_online::SpecialVital::kDamage300);
		const uint16_t staminaHp = static_cast<uint16_t>(std::clamp<uint16_t>(
			setup.casual.special_smash.stamina_hp,
			smash4_online::kMinStaminaHp,
			smash4_online::kMaxStaminaHp));
		if (setup.casual.sudden_death_mode == static_cast<uint8_t>(smash4_online::SuddenDeathMode::kOff) &&
		    IsGuestWritable(0x10470D44u, 4u))
		{
			const uint32_t curBits = ReadBE32(0x10470D44u);
			WriteBE32(0x10470D44u, curBits | kMatchRuleSetupNoSuddenDeathBit);
		}
		const bool onlineSubColorEnabled =
			setup.startNetSession || Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive();
		const auto postBuildSubColors = ResolveMatchSetupSameSkinSubColors(
			setup, ReadLiveSubColorTableEntryCount(kDefaultFallbackSubColorTableCount), onlineSubColorEnabled);
		for (uint32_t slot = 0; slot < 8; ++slot)
		{
			const auto& p = setup.players[slot];
			const uint32_t mpBase = kVaMatchPlayerSetupBase + slot * kMatchPlayerSetupStride;
			const bool isActive = (p.active && p.fighterId != 0xFFu);
			if (IsGuestWritable(mpBase, kMatchPlayerSetupStride))
			{
				uint8_t* mpPtr = memory_getPointerFromVirtualOffset(mpBase);
				Rollback::EnsureWritable(mpPtr, kMatchPlayerSetupStride);
				CanonicalizePostBuildMatchPlayerSlotTeamAndInactive(
					mpPtr, kMatchPlayerSetupStride, static_cast<uint8_t>(slot),
					isActive, p.isCpu, setup.teamBattle, p.teamId);
			}
			if (!isActive)
				continue;
			if (staminaActive)
			{
				WriteU8(mpBase + 0x05u, 1u); // Stamina mode is always 1 stock with staminaHp at +0x34
				WriteBE16(mpBase + 0x34u, staminaHp);
			}
			else
			{
				WriteU8(mpBase + 0x05u, (style == 1u) ? setup.stockCount : 0u); // MatchPlayerSetup +0x05 = per-player stockCount (0=Time/Coin, >0=Stock)
			}
			WriteU8(mpBase + 0x06u, p.costumeId);
			WriteU8(mpBase + kMpSubColorOff, postBuildSubColors[slot]);
			WriteU8(mpBase + 0x08u, p.costumeId);
			if (!p.isCpu && p.padSlot >= 0)
				WriteU8(mpBase + 0x09u, static_cast<uint8_t>(p.padSlot));
			WriteU8(mpBase + 0x26u, 120u); // default keyconfig idx so sub_030195F8 never dereferences stale local SaveData before HookSetSlotKeyConfig
			if (damage300Active)
			{
				// Preserve retail Special Smash 300% starting damage against handicap canonicalizer.
				WriteBE16(mpBase + 0x32u, 300u);
				WriteBE16(mpBase + 0x36u, 300u);
			}
			else
			{
				const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
				if (IsGuestWritable(mpBase, kMatchPlayerSetupStride))
				{
					uint8_t* mpPtr = memory_getPointerFromVirtualOffset(mpBase);
					Rollback::EnsureWritable(mpPtr, kMatchPlayerSetupStride);
					(void)CanonicalizePostBuildMatchPlayerHandicapDamage(
						mpPtr, kMatchPlayerSetupStride, hcPol.handicapMode, hcPol.maxHandicapPct);
				}
				else
				{
					const uint16_t curDmg = ReadBE16(mpBase + 0x32u);
					uint16_t safeDmg = 0u;
					if (hcPol.handicapMode == 2u && hcPol.maxHandicapPct > 0u)
					{
#if defined(ENABLE_4GLORY_PLUGIN)
						safeDmg = smash4_online::guest_layout::clamp_handicap_damage(curDmg, hcPol.maxHandicapPct);
#else
						safeDmg = (curDmg > hcPol.maxHandicapPct) ? hcPol.maxHandicapPct : curDmg;
#endif
					}
					WriteBE16(mpBase + 0x32u, safeDmg);
					WriteBE16(mpBase + 0x36u, safeDmg);
				}
			}
			WriteUtf16BeNametag(mpBase, p.nametag);

			// Deterministic custom specials (+0x1D0..+0x1D3) & equipment (strictly neutral outside Rooms
			// or when equipment_mode == Off; SLHG/Smooth Lander zero-stat fast path; full retail 0x03012270 for stats).
			const bool allowSpecialsForSlot = setup.customSpecialsEnabled || IsMiiUiFighterId(p.fighterId);
			std::array<uint8_t, 4> resolvedSp{ 0u, 0u, 0u, 0u };
			for (uint32_t i = 0u; i < 4u; ++i)
			{
				resolvedSp[i] = allowSpecialsForSlot ? std::min<uint8_t>(p.customSpecials[i], 2u) : 0u;
				WriteU8(mpBase + 0x1D0u + i, resolvedSp[i]);
			}
			WriteU8(mpBase + 0x1D4u, 0xFFu);
			WriteU8(mpBase + 0x1D5u, 0xFFu);
			WriteU8(mpBase + 0x1D6u, 0xFFu);
			for (uint32_t i = 0u; i < 50u; ++i)
				WriteBE32(mpBase + 0x1D8u + i * 4u, 0x3F800000u);
			if (IsGuestWritable(mpBase, kMatchPlayerSetupStride))
			{
				uint8_t* mpPtrEq = memory_getPointerFromVirtualOffset(mpBase);
				Rollback::EnsureWritable(mpPtrEq + 0x2C6u, 6u);
				CanonicalizePostBuildMatchPlayerEquipmentStats(mpPtrEq, kMatchPlayerSetupStride);
			}
			else
			{
				WriteBE16(mpBase + 0x2C6u, 0u);
				WriteBE16(mpBase + 0x2C8u, 0u);
				WriteBE16(mpBase + 0x2CAu, 0u);
			}
			const auto resolvedEq = setup.casual.resolve_slot_equipment(
				setup.casual.equipment_mode != 0u, p.equipment);
			if (!resolvedEq.is_neutral())
			{
				if (resolvedEq.is_zero_stats())
				{
					// Zero-stat fast path (SLAJ, SLHG, Smooth Lander, Bonus-Only rooms):
					// all 50 f32 stat multipliers are identically 1.0f; write bonus IDs directly.
					WriteU8(mpBase + 0x1D4u, resolvedEq.bonus_ids[0]);
					WriteU8(mpBase + 0x1D5u, resolvedEq.bonus_ids[1]);
					WriteU8(mpBase + 0x1D6u, resolvedEq.bonus_ids[2]);
				}
				else
				{
					const uint32_t scratchVa = VaEquipSlotScratch();
					if (ctx != nullptr && g_hasApplyCustomSlotEquipment &&
					    scratchVa != 0u && IsGuestWritable(scratchVa, kEquipSlotScratchBytes))
					{
						uint8_t* sc = memory_getPointerFromVirtualOffset(scratchVa);
						Rollback::EnsureWritable(sc, kEquipSlotScratchBytes);
						std::memset(sc, 0, kEquipSlotScratchBytes);
						// Retail 0x03012270 reads r29 = r4 + 0x24:
						// +0x24..+0x27 specials[4], +0x28..+0x2D BE16 atk/def/spd, +0x2E..+0x30 bonus_ids[3].
						for (uint32_t i = 0u; i < 4u; ++i)
							sc[0x24u + i] = resolvedSp[i];
						WriteBE16(scratchVa + 0x28u, static_cast<uint16_t>(resolvedEq.attack));
						WriteBE16(scratchVa + 0x2Au, static_cast<uint16_t>(resolvedEq.defense));
						WriteBE16(scratchVa + 0x2Cu, static_cast<uint16_t>(resolvedEq.speed));
						sc[0x2Eu] = resolvedEq.bonus_ids[0];
						sc[0x2Fu] = resolvedEq.bonus_ids[1];
						sc[0x30u] = resolvedEq.bonus_ids[2];
						const uint32_t savedR3 = ctx->gpr[3];
						const uint32_t savedR4 = ctx->gpr[4];
						PoyoBridge::CallGuest(*ctx, kVaApplyCustomSlotEquipment, slot, scratchVa);
						ctx->gpr[3] = savedR3;
						ctx->gpr[4] = savedR4;
					}
					else
					{
						WriteU8(mpBase + 0x1D4u, resolvedEq.bonus_ids[0]);
						WriteU8(mpBase + 0x1D5u, resolvedEq.bonus_ids[1]);
						WriteU8(mpBase + 0x1D6u, resolvedEq.bonus_ids[2]);
						WriteBE16(mpBase + 0x2C6u, static_cast<uint16_t>(resolvedEq.attack));
						WriteBE16(mpBase + 0x2C8u, static_cast<uint16_t>(resolvedEq.defense));
						WriteBE16(mpBase + 0x2CAu, static_cast<uint16_t>(resolvedEq.speed));
					}
				}
			}

#if defined(ENABLE_4GLORY_PLUGIN)
			// Inject synchronized Mii Fighter FFLStoreData + outfit/hat/favColor into MatchPlayerSetup[slot]
			// and keep GuestMiiManager[slot + 1] synchronized (including crossplay peer_app_blob S4M2/S4AB).
			if (IsMiiUiFighterId(p.fighterId))
			{
				const uint8_t cls = static_cast<uint8_t>(p.fighterId - 1u);
				std::array<uint8_t, 4> slotSpecials{};
				for (size_t i = 0u; i < 4u; ++i)
					slotSpecials[i] = std::min<uint8_t>(p.customSpecials[i], 2u);
				const std::string hudName = smash4_online::resolve_mii_hud_display_name(
					cls, slotSpecials,
					ForGloryOnline::Extensions::IsMiiMovesetNamesEnabled());
				WriteUtf16BeMiiName(mpBase, hudName);

				bool fromPeerAppBlob = false;
				smash4_online::CustomMiiSyncRecord resolved{};
				if (ResolveLocalRenderMiiForSlot(slot, p, setup.allowCustomMiiSize, resolved, &fromPeerAppBlob))
				{
					WriteU8(mpBase + smash4_online::kMpIsMiiOff, 1u);
					const uint32_t fflVa = mpBase + smash4_online::kMpMiiStoreDataOff;
					if (IsGuestWritable(fflVa, static_cast<uint32_t>(smash4_online::kFflStoreDataSize)))
					{
						uint8_t* dst = memory_getPointerFromVirtualOffset(fflVa);
						Rollback::EnsureWritable(dst, smash4_online::kFflStoreDataSize);
						std::memcpy(dst, resolved.ffl_store_data.data(), smash4_online::kFflStoreDataSize);
					}
					WriteBE16(mpBase + smash4_online::kMpMiiManagerSlotOff, static_cast<uint16_t>(slot + 1u));
					WriteBE16(mpBase + smash4_online::kMpMiiOutfitIdOff, resolved.outfit_id);
					WriteBE16(mpBase + smash4_online::kMpMiiHatIdOff, resolved.hat_id);
					WriteBE16(mpBase + smash4_online::kMpMiiFavColorOff, static_cast<uint16_t>(resolved.fav_color));
					if (fromPeerAppBlob)
					{
						std::array<bool, 8> act{};
						std::array<uint8_t, 8> fids{};
						std::array<bool, 8> hasMii{};
						std::array<smash4_online::CustomMiiSyncRecord, 8> miis{};
						act[slot] = true;
						fids[slot] = p.fighterId;
						hasMii[slot] = true;
						miis[slot] = resolved;
						(void)ForGloryOnline::Extensions::InjectGuestMiiManagerSlots(
							act, fids, hasMii, miis, setup.allowCustomMiiSize);
					}
				}
			}
#endif
		}
		// Stamp shared canonical battleInitSeed into MatchRuleSetup + 0xA8 (0x10470DD8) and
		// clear +0xAC (0x10470DDC = 0) so BattleScene::OnSimStart -> 0x02D87E00 -> Stage::ShuffleSpawnPoints
		// produces bit-identical spawn positions across Cemu-Poyo <-> Cemu-Poyo and Cemu-Poyo <-> 4glory-jit.
		{
			const uint64_t seed64 = (setup.matchSeed != 0ull) ? setup.matchSeed : 0x534D345355533330ULL;
#if defined(ENABLE_4GLORY_PLUGIN)
			const uint32_t battleInitSeed = wiiunet::smash4::seed::seed_low32_nonzero(
				wiiunet::smash4::seed::derive_subseed(seed64, wiiunet::smash4::seed::kDomainGuestMatch));
#else
			const uint32_t sLo = static_cast<uint32_t>(seed64 & 0xFFFFFFFFu);
			const uint32_t battleInitSeed = sLo ? sLo : 0x9ABCDEF0u;
#endif
			WriteBE32(0x10470DD8u, battleInitSeed);
			WriteU8(0x10470DDCu, 0u);
		}
		// Re-seed Master PRNG right before MeleeScene consumes it in BattleScene::InitMatchAndSeed
		Smash4Online::ReseedMatchPrngNow();
		// Re-seal guest 0x10575700 KPAD state right before BattleScene Frame 0 in case BuildMatchFromCSS ran ticks.
		CanonicalizeGuestKpadStateForMatch(setup);
		// MatchSetup base is 0x10470D30 (sub_02FFFF4C): +0x60=timeFrames, +0x64=stocks
		cemuLog_log(LogType::Force, "[Smash4Online] MatchSetup post-build: stocks={} timeFrames={} teamBattle={} ruleMode={} mode={} bits0=0x{:08x} bits1=0x{:08x} teamW={} teams=[{},{},{},{}]",
			ReadBE32(0x10470D94u), ReadBE32(0x10470D90u), setup.teamBattle ? 1 : 0,
			static_cast<unsigned>(ReadU8(kVaCssSelectionBlock + 0x45Bu)),
			ReadBE32(0x10470D30u), ReadBE32(0x10470D44u), ReadBE32(0x10470D48u), ReadBE32(0x10470D88u),
			ReadBE32(kVaMatchPlayerSetupBase + 0u * kMatchPlayerSetupStride + 0x0Cu),
			ReadBE32(kVaMatchPlayerSetupBase + 1u * kMatchPlayerSetupStride + 0x0Cu),
			ReadBE32(kVaMatchPlayerSetupBase + 2u * kMatchPlayerSetupStride + 0x0Cu),
			ReadBE32(kVaMatchPlayerSetupBase + 3u * kMatchPlayerSetupStride + 0x0Cu));
	}

	namespace
	{
		void DecodeSaveDataNameTagUtf16Be(uint32_t entryVa, std::string& tagUtf8Out) noexcept
		{
			tagUtf8Out.clear();
			for (uint32_t i = 0u; i < 10u; ++i)
			{
				const uint16_t ch = ReadBE16(entryVa + i * 2u);
				if (ch == 0u)
					break;
				if (ch >= 0x20u && ch < 0x7Fu)
				{
					tagUtf8Out.push_back(static_cast<char>(ch));
				}
				else if (ch < 0x800u)
				{
					tagUtf8Out.push_back(static_cast<char>(0xC0u | (ch >> 6u)));
					tagUtf8Out.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
				}
				else if (!(ch >= 0xD800u && ch <= 0xDFFFu))
				{
					tagUtf8Out.push_back(static_cast<char>(0xE0u | (ch >> 12u)));
					tagUtf8Out.push_back(static_cast<char>(0x80u | ((ch >> 6u) & 0x3Fu)));
					tagUtf8Out.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
				}
			}
		}

		bool ReadSaveDataNameTagAtIndex(uint32_t tableVa, uint8_t idx,
		                                std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out,
		                                uint32_t* rumbleMaskOut = nullptr) noexcept
		{
			if (idx >= ForGloryOnline::Hygiene::kNoNameTagIdx || tableVa < 0x10000000u)
				return false;
			const uint32_t entryVa = tableVa + static_cast<uint32_t>(idx) * kNameTagEntryStride;
			if (!memory_isAddressRangeAccessible(entryVa, kNameTagRumbleMaskOff + 4u))
				return false;
			DecodeSaveDataNameTagUtf16Be(entryVa, tagUtf8Out);
			// Empty/deleted SaveData profile slot has first UTF-16BE unit == 0x0000:
			// never treat an empty slot as a valid nametag/KeyConfig entry.
			if (tagUtf8Out.empty())
				return false;
			std::memcpy(kcOut.data(), memory_getPointerFromVirtualOffset(entryVa + kNameTagKeyConfigOff), 60u);
			if (rumbleMaskOut)
				*rumbleMaskOut = ReadBE32(entryVa + kNameTagRumbleMaskOff) & kNameTagValidRumbleMask;
			return true;
		}
	} // namespace

	bool IsSaveDataNameTagTableLoaded() noexcept
	{
		if (!memory_isAddressRangeAccessible(kVaNameTagTablePtr, 4u))
			return false;
		const uint32_t table = ReadBE32(kVaNameTagTablePtr);
		if (table < 0x10000000u + kNameTagProfilesOff)
			return false;
		const uint32_t sysBuf = table - kNameTagProfilesOff;
		if (!memory_isAddressRangeAccessible(sysBuf, 8u))
			return false;
		return ForGloryOnline::Hygiene::IsSaveDataSystemHeaderValid(
			ReadBE32(sysBuf + 0x00u), ReadBE32(sysBuf + 0x04u));
	}

	bool LookupSaveDataNameTagEntry(uint8_t preferredIdx, const std::string& expectedTagUtf8,
	                                uint8_t& resolvedIdxOut, std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out,
	                                uint32_t* rumbleMaskOut) noexcept
	{
		resolvedIdxOut = ForGloryOnline::Hygiene::kNoNameTagIdx;
		kcOut.fill(0);
		tagUtf8Out.clear();
		if (rumbleMaskOut)
			*rumbleMaskOut = kNameTagDefaultRumbleMask;
		if (!IsSaveDataNameTagTableLoaded())
			return false;
		const uint32_t table = ReadBE32(kVaNameTagTablePtr);
		if (table < 0x10000000u)
			return false;

		if (preferredIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
		{
			std::array<uint8_t, 60> prefKc{};
			std::string prefTag;
			uint32_t prefRumble = kNameTagDefaultRumbleMask;
			if (ReadSaveDataNameTagAtIndex(table, preferredIdx, prefKc, prefTag, &prefRumble))
			{
				if (expectedTagUtf8.empty() || prefTag == expectedTagUtf8)
				{
					resolvedIdxOut = preferredIdx;
					kcOut = prefKc;
					tagUtf8Out = std::move(prefTag);
					if (rumbleMaskOut)
						*rumbleMaskOut = prefRumble;
					return true;
				}
			}
		}

		// If SaveData shifted after editing/deleting tags, re-find by exact tag name first.
		if (!expectedTagUtf8.empty())
		{
			for (uint8_t idx = 0u; idx < ForGloryOnline::Hygiene::kNoNameTagIdx; ++idx)
			{
				if (idx == preferredIdx)
					continue;
				std::array<uint8_t, 60> candKc{};
				std::string candTag;
				uint32_t candRumble = kNameTagDefaultRumbleMask;
				if (ReadSaveDataNameTagAtIndex(table, idx, candKc, candTag, &candRumble) && candTag == expectedTagUtf8)
				{
					resolvedIdxOut = idx;
					kcOut = candKc;
					tagUtf8Out = std::move(candTag);
					if (rumbleMaskOut)
						*rumbleMaskOut = candRumble;
					return true;
				}
			}

			// Fallback: trimmed-sanitized match handles rare retail SaveData tags with
			// leading/trailing spaces without breaking exact-match precedence.
			const std::string expectedClean = Smash4Persistence::SanitizeTagUtf8(expectedTagUtf8);
			if (!expectedClean.empty())
			{
				for (uint8_t idx = 0u; idx < ForGloryOnline::Hygiene::kNoNameTagIdx; ++idx)
				{
					std::array<uint8_t, 60> candKc{};
					std::string candTag;
					uint32_t candRumble = kNameTagDefaultRumbleMask;
					if (ReadSaveDataNameTagAtIndex(table, idx, candKc, candTag, &candRumble) &&
					    Smash4Persistence::SanitizeTagUtf8(candTag) == expectedClean)
					{
						resolvedIdxOut = idx;
						kcOut = candKc;
						tagUtf8Out = std::move(candTag);
						if (rumbleMaskOut)
							*rumbleMaskOut = candRumble;
						return true;
					}
				}
			}
		}
		return false;
	}

	bool SeedCloudTagsIntoGuestSaveDataRam(const Smash4Persistence::CloudTagsSeedFile& seed,
	                                       Smash4Persistence::CloudTagSeedApplyResult* resultOut) noexcept
	{
		if (resultOut)
			*resultOut = {};
		if (seed.tags.empty() || !IsSaveDataNameTagTableLoaded())
			return false;
		const uint32_t tableVa = ReadBE32(kVaNameTagTablePtr);
		if (tableVa < 0x10000000u ||
		    !memory_isAddressRangeAccessible(tableVa, Smash4Persistence::kNameTagProfilesSize))
			return false;
		uint8_t* profilesPtr = memory_getPointerFromVirtualOffset(tableVa);
		if (!profilesPtr)
			return false;
		Rollback::EnsureWritable(profilesPtr, Smash4Persistence::kNameTagProfilesSize);
		const auto apply = Smash4Persistence::SeedCloudTagsIntoProfileTable(
			profilesPtr, Smash4Persistence::kNameTagProfilesSize, seed, seed.overwriteExisting);
		if (resultOut)
			*resultOut = apply;
		return (apply.inserted > 0u || apply.updated > 0u);
	}

	void WriteLocalCssSlotNameTagUtf16Be(int slotIdx, const std::string& utf8) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 8)
			return;
		const uint32_t tagVa = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride + 0x5Cu;
		if (!memory_isAddressRangeAccessible(tagVa, 22u))
			return;
		std::memset(memory_getPointerFromVirtualOffset(tagVa), 0, 22u);
		if (!utf8.empty())
			WriteRawUtf16Be(tagVa, utf8, 10u);
	}

	bool RestoreRememberedNameTagToCssSlot(int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 8)
			return false;
		uint8_t prefIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		std::string prefTag;
		bool testOverride = false;
		{
			std::lock_guard lk(g_mtx);
			testOverride = g_testKeyConfigOverride;
			prefIdx = g_rememberedNameTagIdx;
			prefTag = g_rememberedNameTag;
		}
		if (testOverride || (prefIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx && prefTag.empty()))
			return false;

		uint8_t resolvedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		std::array<uint8_t, 60> liveKc{};
		std::string liveTag;
		uint32_t liveRumbleMask = kNameTagDefaultRumbleMask;
		if (!LookupSaveDataNameTagEntry(prefIdx, prefTag, resolvedIdx, liveKc, liveTag, &liveRumbleMask) ||
		    resolvedIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
			return false;

		const uint32_t padEntry = kVaAppState + 0xB58u + static_cast<uint32_t>(slotIdx) * 12u;
		if (!memory_isAddressRangeAccessible(padEntry, 2u))
			return false;
		WriteU8(padEntry + 1u, resolvedIdx);
		// Restore retail ResetAppB58 (0x02FFB118) slot metadata (+0x02=1 active, +0x08=-1 unset sentinel)
		// and update Smash 4's secondary per-slot tag table (0x03021370 -> appState + 0xDBC + slot*4).
		if (IsGuestWritable(padEntry, 12u))
		{
			WriteU8(padEntry + 2u, 1u);
			WriteBE32(padEntry + 8u, 0xFFFFFFFFu);
		}
		if (IsGuestWritable(kVaAppSecondarySlotTagTable, 8u * 4u))
		{
			for (uint32_t s = 0u; s < 8u; ++s)
			{
				const uint32_t entryVa = kVaAppSecondarySlotTagTable + s * 4u;
				if (s == static_cast<uint32_t>(slotIdx))
					WriteBE32(entryVa, resolvedIdx);
				else if (ReadBE32(entryVa) == resolvedIdx)
					WriteBE32(entryVa, ForGloryOnline::Hygiene::kNoNameTagIdx);
			}
		}
		WriteLocalCssSlotNameTagUtf16Be(slotIdx, liveTag);
		{
			std::lock_guard lk(g_mtx);
			g_rememberedNameTagIdx = resolvedIdx;
			g_hasRememberedKeyConfig = true;
			g_rememberedKeyConfig = liveKc;
			g_rememberedNameTag = liveTag;
		}
		g_activeTagRumbleMask.store(liveRumbleMask, std::memory_order_release);
		return true;
	}

	bool ReadLocalCssKeyConfigForSlot(int localSlot, uint8_t& idxOut, std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out) noexcept
	{
		idxOut = ForGloryOnline::Hygiene::kNoNameTagIdx;
		kcOut.fill(0);
		tagUtf8Out.clear();
		if (localSlot < 0 || localSlot >= 8)
			return false;
		const uint32_t padEntry = kVaAppState + 0xB58u + static_cast<uint32_t>(localSlot) * 12u;
		if (!memory_isAddressRangeAccessible(padEntry, 2u))
			return false;
		const uint8_t kcIdx = ReadU8(padEntry + 1u);
		idxOut = kcIdx;
		if (kcIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
			return true; // Guest RAM readable: explicit "No Name"
		uint8_t resolvedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		if (!LookupSaveDataNameTagEntry(kcIdx, std::string{}, resolvedIdx, kcOut, tagUtf8Out) || resolvedIdx != kcIdx)
			return false; // SaveData table unreadable/uninitialized yet
		return true;
	}

	bool ReadLocalCssKeyConfig(std::array<uint8_t, 60>& kcOut, std::string& tagUtf8Out) noexcept
	{
		kcOut.fill(0);
		tagUtf8Out.clear();
		int localSlot = 0;
		{
			std::lock_guard lk(g_mtx);
			if (g_inRoomSessionMode)
			{
				const auto rm = g_mockRoomActive ? g_mockRoomSnapshot
					: ((BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetRoomSnapshot() : BrawlOnlineCore::RoomSnapshot{});
				if (rm.localSlot >= 0 && rm.localSlot < 4)
					localSlot = rm.localSlot;
			}
		}
		uint8_t idx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		return ReadLocalCssKeyConfigForSlot(localSlot, idx, kcOut, tagUtf8Out) &&
		       idx < ForGloryOnline::Hygiene::kNoNameTagIdx;
	}

	bool IsCssNameTagTransitionPendingLocked() noexcept
	{
		return ForGloryOnline::Hygiene::IsCssNameTagTransitionPendingFlags(
			g_pendingForceLaunchGuest.load(std::memory_order_acquire),
			g_awaitingEnterState3.load(std::memory_order_acquire),
			g_awaitingPracticeLaunch.load(std::memory_order_acquire),
			g_inOnlineStageStrike.load(std::memory_order_acquire),
			g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u,
			g_pendingLaunch,
			g_pendingSaltyRunback,
			g_pendingReenterStageSelectAfterCss,
			(g_pairedRematchState == PairedRematchState::PendingCssEntry),
			g_postStrikeCharPick.active,
			g_postStrikeCharPick.popSssToCss.load(std::memory_order_acquire));
	}

	bool CanPollLiveCssNameTagLocked(bool includeTestOverride) noexcept
	{
		const State curState = g_state.load(std::memory_order_acquire);
		const bool isActiveCssState = IsInteractiveCssNameTagState(curState);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool restoredTag = g_restoredNameTagThisCssVisit.load(std::memory_order_acquire);
		const bool transitionPending = IsCssNameTagTransitionPendingLocked();
		const bool testOverride = includeTestOverride && g_testKeyConfigOverride;
		return ForGloryOnline::Hygiene::CanPollLiveCssNameTag(
			g_onCssLive, isActiveCssState, inPractice, restoredTag, transitionPending, testOverride);
	}

	void SnapshotLocalKeyConfigAndNameTagForMatch(int localCssSlot, bool projectForNetplay,
	                                              bool& hasKcOut, std::array<uint8_t, 60>& kcOut, std::string& tagOut) noexcept
	{
		bool onCssLive = false;
		bool isActiveCssState = false;
		bool transitionPending = false;
		bool testOverride = false;
		std::array<uint8_t, 60> testKc{};
		ForGloryOnline::Hygiene::RememberedNameTagState rem{};
		{
			std::lock_guard lk(g_mtx);
			onCssLive = g_onCssLive;
			isActiveCssState = IsInteractiveCssNameTagState(g_state.load(std::memory_order_acquire));
			transitionPending = IsCssNameTagTransitionPendingLocked();
			testOverride = g_testKeyConfigOverride;
			testKc = g_testKeyConfig;
			rem.idx = g_rememberedNameTagIdx;
			rem.hasKeyConfig = g_hasRememberedKeyConfig;
			rem.keyConfig = g_rememberedKeyConfig;
			rem.nameTag = g_rememberedNameTag;
		}
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		rem.restoredThisCssVisit = g_restoredNameTagThisCssVisit.load(std::memory_order_acquire);

		ForGloryOnline::Hygiene::SnapshotNameTagAndKeyConfigForMatch(
			onCssLive,
			isActiveCssState,
			inPractice,
			transitionPending,
			testOverride,
			testKc,
			rem,
			hasKcOut,
			kcOut,
			tagOut,
			[localCssSlot](uint8_t& idxOut, std::array<uint8_t, 60>& liveKcOut, std::string& liveTagOut) noexcept {
				return ReadLocalCssKeyConfigForSlot(localCssSlot, idxOut, liveKcOut, liveTagOut);
			},
			/*allowPassiveNoNameClear=*/!g_hasCssSetNameTagIdxHook.load(std::memory_order_acquire));

		if (!testOverride &&
		    ForGloryOnline::Hygiene::CanPollLiveCssNameTag(
		        onCssLive, isActiveCssState, inPractice, rem.restoredThisCssVisit, transitionPending, false))
		{
			std::lock_guard lk(g_mtx);
			if (CanPollLiveCssNameTagLocked())
			{
				g_rememberedNameTagIdx = rem.idx;
				g_hasRememberedKeyConfig = rem.hasKeyConfig;
				if (rem.hasKeyConfig)
					g_rememberedKeyConfig = rem.keyConfig;
				else
					g_rememberedKeyConfig.fill(0);
				g_rememberedNameTag = rem.nameTag;
			}
		}

		if (!testOverride && !hasKcOut)
		{
			// Ranked Game 1 / fast-lock guard: if boot cloud-tag RAM seed or tag-selection
			// resolution has not yet hydrated g_rememberedKeyConfig, resolve just-in-time from
			// live SaveData RAM before locking S4CP / MatchPlayerSetup so Game 1 never launches
			// on default controls when a Default Name Tag is configured.
			bool shouldTryBootSeed = false;
			uint8_t jitIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
			std::string jitTag;
			{
				std::lock_guard lk(g_mtx);
				shouldTryBootSeed = !g_tagPersistenceSync.userExplicitlyPickedTagThisBoot &&
				                    g_rememberedNameTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx &&
				                    (g_rememberedNameTag.empty() || g_tagPersistenceSync.bootInitialTag.has_value());
				jitIdx = g_rememberedNameTagIdx;
				jitTag = g_rememberedNameTag;
			}
			if (shouldTryBootSeed)
			{
				TrySeedBootInitialNameTagFromPersistence();
				std::lock_guard lk(g_mtx);
				jitIdx = g_rememberedNameTagIdx;
				jitTag = g_rememberedNameTag;
				if (g_hasRememberedKeyConfig)
				{
					hasKcOut = true;
					kcOut = g_rememberedKeyConfig;
					tagOut = g_rememberedNameTag;
				}
			}
			if (!hasKcOut && (jitIdx < ForGloryOnline::Hygiene::kNoNameTagIdx || !jitTag.empty()))
			{
				uint8_t resolvedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				std::array<uint8_t, 60> liveKc{};
				std::string liveTag;
				uint32_t liveRumbleMask = kNameTagDefaultRumbleMask;
				if (LookupSaveDataNameTagEntry(jitIdx, jitTag, resolvedIdx, liveKc, liveTag, &liveRumbleMask) &&
				    resolvedIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
				{
					hasKcOut = true;
					kcOut = liveKc;
					tagOut = liveTag;
					{
						std::lock_guard lk(g_mtx);
						g_rememberedNameTagIdx = resolvedIdx;
						g_hasRememberedKeyConfig = true;
						g_rememberedKeyConfig = liveKc;
						g_rememberedNameTag = liveTag;
					}
					g_activeTagRumbleMask.store(liveRumbleMask, std::memory_order_release);
				}
			}
		}

		if (projectForNetplay && hasKcOut && !testOverride)
		{
			const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
			const uint8_t localPadType = DetectActiveLocalNativeKpadPadType();
			(void)ResolveLocalKeyConfigForNetplay(kcOut, IsForGloryMode(), activeSrc, localPadType);
		}
	}

	bool GetRoomRuleOverridesForMatch(uint8_t& styleOut, uint8_t& damageRatioOut, uint8_t& itemFreqOut,
	                                  bool& scoreDispOut, bool& damageGaugeOut, bool& pauseNormOut,
	                                  bool* customFightersOut) noexcept
	{
		std::lock_guard lk(g_mtx);
		const bool isReplayPlayback = Rollback::IsReplayPlaybackActive();
		const bool isSpectatePlayback = Rollback::IsSpectatePlaybackActive();
		if ((isReplayPlayback || isSpectatePlayback) && g_replayRuleOverrides.active)
		{
			styleOut = g_replayRuleOverrides.style;
			damageRatioOut = g_replayRuleOverrides.damageRatio;
			itemFreqOut = ClampRetailItemFrequency(g_replayRuleOverrides.itemFrequency);
			scoreDispOut = g_replayRuleOverrides.scoreDisplay;
			damageGaugeOut = g_replayRuleOverrides.damageGauge;
			pauseNormOut = isSpectatePlayback ? g_activeSetup.pauseEnabled : false;
			if (customFightersOut)
				*customFightersOut = g_activeSetup.customSpecialsEnabled;
			return true;
		}
		pauseNormOut = ResolveEffectiveMatchPauseEnabled(g_inRoomSessionMode, g_roomRules.pauseNormal, pauseNormOut);
		if (!g_inRoomSessionMode)
		{
			if (customFightersOut)
				*customFightersOut = false;
			return false;
		}
		styleOut = g_roomRules.style;
		damageRatioOut = g_roomRules.damageRatio;
		itemFreqOut = ClampRetailItemFrequency(g_roomRules.itemFrequency);
		scoreDispOut = g_roomRules.scoreDisplay;
		damageGaugeOut = g_roomRules.damageGauge;
		if (customFightersOut)
			*customFightersOut = g_roomRules.customFighters;
		return true;
	}

	// Retail With Friends Online Practice BattleModeInfo (0x14) on MatchRuleSetup (0x10470D30):
	// spawns PracticeScene P1 (including Mii Fighters) natively in FIGHTER_STATUS_KIND_WAIT (0x00)
	// with full motion/control initialization instead of frozen ENTRY (0xFF), disables replays/records,
	// and sets MatchRuleSetup + 0x49 |= 0x08 (endless waiting room).
	void ApplyWaitingRoomBattleModeToGuest() noexcept
	{
		constexpr uint32_t kVaMatchRuleSetup = 0x10470D30u;
		constexpr uint32_t kBattleModeOnlinePractice = 0x14u;
		if (IsGuestWritable(kVaMatchRuleSetup, 8u))
		{
			WriteBE32(kVaMatchRuleSetup + 0x00u, kBattleModeOnlinePractice);
			WriteBE32(kVaMatchRuleSetup + 0x04u, kBattleModeOnlinePractice);
		}
		if (IsGuestWritable(kVaMatchRuleSetup + 0x49u, 1u))
		{
			const uint8_t cur = ReadU8(kVaMatchRuleSetup + 0x49u);
			WriteU8(kVaMatchRuleSetup + 0x49u, static_cast<uint8_t>(cur | 0x08u));
		}
	}

	void RestoreMeleeBattleModeInGuest(bool onlyIfWaitingRoomMode) noexcept
	{
		constexpr uint32_t kVaMatchRuleSetup = 0x10470D30u;
		constexpr uint32_t kBattleModeOnlinePractice = 0x14u;
		constexpr uint32_t kBattleModeMelee = 0x00u;
		const bool modeOk = IsGuestWritable(kVaMatchRuleSetup, 8u);
		if (onlyIfWaitingRoomMode)
		{
			if (!modeOk || ReadBE32(kVaMatchRuleSetup) != kBattleModeOnlinePractice)
				return;
		}
		if (modeOk)
		{
			WriteBE32(kVaMatchRuleSetup + 0x00u, kBattleModeMelee);
			WriteBE32(kVaMatchRuleSetup + 0x04u, kBattleModeMelee);
		}
		if (IsGuestWritable(kVaMatchRuleSetup + 0x49u, 1u))
		{
			const uint8_t cur = ReadU8(kVaMatchRuleSetup + 0x49u);
			WriteU8(kVaMatchRuleSetup + 0x49u, static_cast<uint8_t>(cur & ~0x08u));
		}
	}


	void Fnv1aMixU8(uint32_t& h, uint8_t v) noexcept
	{
		h ^= static_cast<uint32_t>(v);
		h *= 0x01000193u;
	}

	void Fnv1aMixBE32(uint32_t& h, uint32_t v) noexcept
	{
		Fnv1aMixU8(h, static_cast<uint8_t>((v >> 24) & 0xFFu));
		Fnv1aMixU8(h, static_cast<uint8_t>((v >> 16) & 0xFFu));
		Fnv1aMixU8(h, static_cast<uint8_t>((v >> 8) & 0xFFu));
		Fnv1aMixU8(h, static_cast<uint8_t>(v & 0xFFu));
	}

	float BitsToFloat(uint32_t bits) noexcept
	{
		float f = 0.0f;
		std::memcpy(&f, &bits, sizeof(f));
		return f;
	}

	uint32_t SnapshotGameplayState(std::string& descOut)
	{
		// Prefer deterministic guest RAM MeleeRule singleton pointer (USA v304 0x10415684, verified in 0x02FD7CE8)
		// over non-snapshotted host atomic g_matchCtrlThis so rollback checksums stay 100% deterministic.
		constexpr uint32_t kVaMeleeRulePtr = 0x10415684u;
		uint32_t matchCtrl = memory_isAddressRangeAccessible(kVaMeleeRulePtr, 4u)
			? ReadBE32(kVaMeleeRulePtr)
			: 0u;
		if (matchCtrl < 0x10000000u)
			matchCtrl = g_matchCtrlThis.load(std::memory_order_acquire);
		uint32_t remainingFrames = 0;
		uint32_t liveMatchFrame = 0;
		if (matchCtrl >= 0x10000000u && memory_isAddressRangeAccessible(matchCtrl + 0x310u, 0x18u))
		{
			remainingFrames = ReadBE32(matchCtrl + 0x310u); // Timer+0x04: live countdown frames (verified in sub_02FCF324 & sub_02FCF688)
			liveMatchFrame = ReadBE32(matchCtrl + 0x314u);  // Timer+0x08: elapsed match frames
		}
		uint32_t prng[4]{};
		for (uint32_t i = 0; i < 4; ++i)
			prng[i] = ReadBE32(kVaMasterPrng + i * 4u);

		uint32_t h = 0x811C9DC5u;
		Fnv1aMixBE32(h, remainingFrames);
		Fnv1aMixBE32(h, liveMatchFrame);
		for (uint32_t i = 0; i < 4; ++i)
			Fnv1aMixBE32(h, prng[i]);

		uint32_t slotCount = 0;
		const uint32_t mgr = ReadBE32(kVaFighterManagerPtr);
		if (mgr >= 0x10000000u && memory_isAddressRangeAccessible(mgr, 0x48u))
			slotCount = std::min<uint32_t>(ReadBE32(mgr + 0x18u), 8u);
		Fnv1aMixBE32(h, slotCount);

		char buf[768];
		int pos = std::snprintf(buf, sizeof(buf),
			"liveF=%u tmr=%.2f prng=%08x:%08x:%08x:%08x slots=%u",
			liveMatchFrame, static_cast<float>(remainingFrames) / 60.0f, prng[0], prng[1], prng[2], prng[3], slotCount);
		if (pos < 0)
			pos = 0;

		for (uint32_t slot = 0; slot < slotCount; ++slot)
		{
			uint8_t valid = 0;
			uint8_t subIdx = 0;
			uint8_t stateByte = 0;
			uint32_t x = 0, y = 0, z = 0, lr = 0;
			const uint32_t entry = ReadBE32(mgr + 0x24u + slot * 4u);
			if (entry >= 0x10000000u && memory_isAddressRangeAccessible(entry + 0x14F0u, 1u) &&
			    memory_isAddressRangeAccessible(entry + 0xDC0u, 16u))
			{
				subIdx = ReadU8(entry + 0x14E9u);
				if (subIdx >= 4u)
					subIdx = 0u;
				stateByte = ReadU8(entry + 0x14EFu);
				const uint32_t fighter = ReadBE32(entry + 0xDC0u + subIdx * 4u);
				if (fighter >= 0x10000000u && memory_isAddressRangeAccessible(fighter + 0x0Cu, 4u))
				{
					const uint32_t modAcc = ReadBE32(fighter + 0x0Cu);
					if (modAcc >= 0x10000000u && memory_isAddressRangeAccessible(modAcc + 0x18u, 4u))
					{
						const uint32_t posture = ReadBE32(modAcc + 0x18u);
						if (posture >= 0x10000000u && memory_isAddressRangeAccessible(posture + 0x1Cu, 12u) &&
						    memory_isAddressRangeAccessible(posture + 0x60u, 4u))
						{
							valid = 1;
							x = ReadBE32(posture + 0x1Cu);
							y = ReadBE32(posture + 0x20u);
							z = ReadBE32(posture + 0x24u);
							lr = ReadBE32(posture + 0x60u);
						}
					}
				}
			}
			Fnv1aMixU8(h, valid);
			Fnv1aMixU8(h, subIdx);
			Fnv1aMixU8(h, stateByte);
			Fnv1aMixBE32(h, x);
			Fnv1aMixBE32(h, y);
			Fnv1aMixBE32(h, z);
			Fnv1aMixBE32(h, lr);
			if (pos < static_cast<int>(sizeof(buf)) - 72)
			{
				int n = 0;
				if (valid)
				{
					n = std::snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
						" [%u:st=%u x=%.2f y=%.2f z=%.2f lr=%.1f]",
						slot, static_cast<unsigned>(stateByte),
						BitsToFloat(x), BitsToFloat(y), BitsToFloat(z), BitsToFloat(lr));
				}
				else
				{
					n = std::snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
						" [%u:inv]", slot);
				}
				if (n > 0)
					pos += n;
			}
		}
		descOut.assign(buf, static_cast<size_t>(std::min<int>(pos, static_cast<int>(sizeof(buf)) - 1)));
		return h;
	}

	uint64_t Fnv1a64(const std::string& s) noexcept
	{
		uint64_t h = 14695981039346656037ULL;
		for (unsigned char c : s)
		{
			h ^= c;
			h *= 1099511628211ULL;
		}
		return h ? h : 0x534D345355533330ULL;
	}


	MatchSetup BuildSetupFromHandover(const BrawlOnlineCore::MatchHandover& ho)
	{
		RoomRulesConfig rules{};
		bool inRoom = false;
		BrawlOnlineCore::RoomSnapshot rm{};
		{
			std::lock_guard lk(g_mtx);
			rules = g_roomRules;
			inRoom = g_inRoomSessionMode;
		}
		if (inRoom)
		{
			rm = GetEffectiveRoomSnapshot();
			if (rm.rules.valid)
			{
				if (ShouldAdoptRoomSnapshotRulesInHandover(inRoom, rm.rules.valid, rm.isHost))
				{
					rules.stocks = rm.rules.stocks;
					rules.timeMinutes = rm.rules.timeMinutes;
					rules.teamAttack = rm.rules.teamAttack;
					rules.pauseNormal = rm.rules.pauseNormal;
					rules.customFighters = rm.rules.customFighters;
					std::lock_guard lk(g_mtx);
					g_roomRules.stocks = rm.rules.stocks;
					g_roomRules.timeMinutes = rm.rules.timeMinutes;
					g_roomRules.teamAttack = rm.rules.teamAttack;
					g_roomRules.pauseNormal = rm.rules.pauseNormal;
					g_roomRules.customFighters = rm.rules.customFighters;
				}
			}
			const bool rmHasExtras = rm.ruleset.hasExplicitStageExtras ||
			                         !rm.ruleset.omegaStages.empty() ||
			                         !rm.ruleset.linkedStages.empty();
			if (rm.isHost && !rules.hasExplicitStageExtras && rmHasExtras)
			{
				rules.omegaStages = rm.ruleset.omegaStages;
				rules.linkedStages = rm.ruleset.linkedStages;
				rules.hasExplicitStageExtras = true;
				std::lock_guard lk(g_mtx);
				if (!g_roomRules.hasExplicitStageExtras)
				{
					g_roomRules.omegaStages = rm.ruleset.omegaStages;
					g_roomRules.linkedStages = rm.ruleset.linkedStages;
					g_roomRules.hasExplicitStageExtras = true;
				}
			}
		}

		// Snapshot local NameTag & KeyConfig cleanly: only polls live guest CSS RAM when
		// on live CSS, NOT in Waiting Room, and AFTER 1-shot CSS re-entry restore has run;
		// otherwise preserves remembered nametag/KeyConfig across Waiting Room, StageSelect,
		// and BaseSnapshot restores, and projects VPAD/KPAD controls into the GC slice for 4Glory HPAD.
		const int localCssSlot = (inRoom && rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
		std::array<uint8_t, 60> liveKc{};
		std::string liveTag;
		bool hasLiveKc = false;
		SnapshotLocalKeyConfigAndNameTagForMatch(localCssSlot, /*projectForNetplay=*/true, hasLiveKc, liveKc, liveTag);

		const ResolvedOnlineModeRules modeRules = ResolveCurrentOnlineModeRules(ho.mode);
		const uint8_t defStocks = modeRules.stocks;
		const uint8_t defMins = modeRules.timeMinutes;
		const bool defTeamAtk = modeRules.teamAttack;
		const bool defPause = modeRules.pauseAllowed;
		MatchSetup s{};
		const uint64_t baseSeed = Fnv1a64(ho.matchId);
		uint16_t roomMatchSeq = 0u;
		if (inRoom && ho.localSlot == 0)
		{
			std::lock_guard lk(g_mtx);
			g_roomMatchSeq = (g_roomMatchSeq == 0xFFFFu) ? 1u : static_cast<uint16_t>(g_roomMatchSeq + 1u);
			roomMatchSeq = g_roomMatchSeq;
		}
		s.matchSeed = (roomMatchSeq != 0u) ? MixMatchSeedWithGameCounter(baseSeed, roomMatchSeq) : baseSeed;
		if (inRoom)
		{
			std::vector<uint16_t> effStarters = rules.starters;
			std::vector<uint16_t> effCps = rules.counterpicks;
			if (ho.localSlot == 0 && rules.stageChoice == 3u)
			{
				const uint8_t localUnownedStages = GetLocalUnownedDlcStageMask();
				if (localUnownedStages != 0u)
				{
					PrepareHostS4rmStageListsForRandomLegal(
						rules.stageChoice, localUnownedStages,
						rules.starters, rules.counterpicks,
						ho.stages, ho.starters,
						effStarters, effCps);
				}
			}
			std::vector<uint16_t> roomPool = BuildS4rmCappedRoomStagePool(effStarters, effCps);
			if (roomPool.empty())
				roomPool = !ho.stages.empty() ? ho.stages : ho.starters;
			const auto& roomLinked = ResolveRoomEffectiveLinkedStages(
				rules.hasExplicitStageExtras, rules.linkedStages,
				rm.ruleset.hasExplicitStageExtras, rm.ruleset.linkedStages,
				ho.linkedStages);
			const bool hasRoomExtras = rules.hasExplicitStageExtras || rm.ruleset.hasExplicitStageExtras;
			const auto& roomOmegas = rules.hasExplicitStageExtras
				? rules.omegaStages
				: (rm.ruleset.hasExplicitStageExtras
					? rm.ruleset.omegaStages
					: (!rules.omegaStages.empty() ? rules.omegaStages : rm.ruleset.omegaStages));
			const bool unconfiguredHostOfficialFallback =
				rm.isHost && !hasRoomExtras && roomOmegas.empty() &&
				rm.ruleset.code.empty() && rm.ruleset.starters.empty() && rm.ruleset.counterpicks.empty() &&
				ho.hasOfficialOmegaStages;
			s.stageId = (roomMatchSeq != 0u)
				? SelectRoomRandomBagStage(roomPool, roomLinked, baseSeed, roomMatchSeq)
				: SelectDeterministicWeightedStage(roomPool, roomLinked, baseSeed, 0u, 0xFFu);
			s.stageForm = unconfiguredHostOfficialFallback
				? ResolveRematchStageForm(s.stageId, ho.omegaStages)
				: ResolveInitialMatchStageForm(
					true, s.stageId, hasRoomExtras, roomOmegas, ho.hasOfficialOmegaStages, ho.omegaStages);
		}
		else
		{
			const auto& legalPool = !ho.stages.empty() ? ho.stages : ho.starters;
			std::vector<std::vector<uint8_t>> fallbackLinkedStages;
#if defined(ENABLE_4GLORY_PLUGIN)
			if (ho.linkedStages.empty() && !ho.hasOfficialOmegaStages && IsForGloryMode())
			{
				const auto officialMode = (ho.mode == BrawlOnlineCore::SearchMode::Twos)
					? smash4_online::OfficialPlayMode::kDoubles2v2
					: smash4_online::OfficialPlayMode::kUnranked1v1;
				const auto official = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(
					ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug(), officialMode);
				fallbackLinkedStages = official.ruleset.linked_stages;
			}
#endif
			const auto& effLinked = (!ho.linkedStages.empty() || ho.hasOfficialOmegaStages)
				? ho.linkedStages
				: fallbackLinkedStages;
			s.stageId = SelectUnrankedRandomBagStage(legalPool, effLinked, baseSeed, 0u);
			s.stageForm = ResolveInitialMatchStageForm(
				false, s.stageId, false, {}, ho.hasOfficialOmegaStages, ho.omegaStages);
		}
		s.bgmId = 0xFF;
		s.stockCount = inRoom ? rules.stocks : defStocks;
		s.timeMinutes = inRoom ? rules.timeMinutes : defMins;
		const bool isTwosQueue = (!inRoom && ho.mode == BrawlOnlineCore::SearchMode::Twos);
		s.teamBattle = isTwosQueue || ho.teamBattle || (inRoom && (rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa));
		s.teamAttack = inRoom ? rules.teamAttack : defTeamAtk;
		if (inRoom)
		{
			uint8_t styleTmp = 1u;
			uint8_t dmgTmp = 10u;
			uint8_t itemTmp = 0u;
			bool scoreTmp = false;
			bool gaugeTmp = true;
			bool pauseTmp = rules.pauseNormal;
			(void)GetRoomRuleOverridesForMatch(styleTmp, dmgTmp, itemTmp, scoreTmp, gaugeTmp, pauseTmp);
			s.pauseEnabled = pauseTmp;
		}
		else if (ho.mode == BrawlOnlineCore::SearchMode::Direct)
		{
			// Direct 1v1 enables rollback-synced native Start Pause + Camera.
			s.pauseEnabled = true;
		}
		else if (ho.mode == BrawlOnlineCore::SearchMode::Ranked || ho.mode == BrawlOnlineCore::SearchMode::Unranked)
		{
			// Ranked strictly blocks pause; Unranked stays continuous with LRA+Start hint.
			s.pauseEnabled = false;
		}
		else
		{
			s.pauseEnabled = defPause;
		}
		s.casual = rules.casual;
		s.casual.enforce_competitive_firewall(inRoom);
		s.autoSkipResults = inRoom ? !s.casual.show_results : ResolveDefaultAutoSkipResults();
		s.saltyRunback = false;
		s.rankedMode = (!inRoom && ho.mode == BrawlOnlineCore::SearchMode::Ranked);
		{
			uint8_t activeSlotCount = 0u;
			for (const auto& p : ho.players)
			{
				if (p.slot >= 0 && p.slot < 8)
					++activeSlotCount;
			}
			const uint8_t roomBestOf = inRoom ? NormalizeRoomBestOf(rm.ruleset.bestOf) : 0u;
			const bool isCompetitiveQueueOrDirect =
				(ho.mode == BrawlOnlineCore::SearchMode::Unranked ||
				 ho.mode == BrawlOnlineCore::SearchMode::Direct);
			s.competitiveTimeoutTiebreak = ShouldUseCompetitiveTimeoutTiebreak(
				/*isOnlineMatch=*/true,
				s.rankedMode,
				inRoom,
				isCompetitiveQueueOrDirect,
				roomBestOf,
				s.teamBattle,
				activeSlotCount,
				s.casual.sudden_death_mode);
		}
		s.startNetSession = true;
		s.allowCustomMiiSize = GetActiveOnlineCustomMiiSize();
		s.customSpecialsEnabled = ResolveEffectiveRoomCustomFighters(inRoom, rules.customFighters);

		const bool localIsGc = ResolveLocalIsGcForNetplay(
			IsForGloryMode(),
			static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)));
		uint8_t liveCssFid = 0xFFu;
		uint8_t liveCssCid = 0u;
		const bool hasLiveCssPick = ReadLocalCssPick(liveCssFid, liveCssCid);
		uint32_t rememberedMiiSlotSnap = kMiiSlotInvalid;
		bool stayPairedSnap = false;
		bool onCssLiveSnap = false;
		PrePracticeCssPickState prePracticePickSnap{};
		uint8_t rememberedFidSnap = 4u;
		uint8_t rememberedCidSnap = 0u;
		{
			std::lock_guard lk(g_mtx);
			rememberedMiiSlotSnap = g_rememberedMiiSlot;
			stayPairedSnap = (g_pairedRematchState != PairedRematchState::Idle);
			onCssLiveSnap = g_onCssLive;
			prePracticePickSnap = g_prePracticeCssPick;
			rememberedFidSnap = g_rememberedFighterId;
			rememberedCidSnap = g_rememberedCostumeId;
		}
		const bool inPracticeQueueSnap = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool awaitingPracticeLaunchSnap = g_awaitingPracticeLaunch.load(std::memory_order_acquire);
		uint8_t humanMask = 0u;
		for (const auto& p : ho.players)
		{
			if (p.slot < 0 || p.slot >= 8)
				continue;
			// #278: Map compacted match slot back to authoritative Room / CSS slot when a
			// lower-indexed room member is sitting out (e.g. P1+P3 match when P2 sits out).
			const int roomSlot = (inRoom && rm.inRoom) ? ResolveMatchPlayerRoomSlot(rm, p) : -1;
			const bool hasValidRoomSlot = (roomSlot >= 0 && roomSlot < static_cast<int>(rm.slots.size()));
			auto& dst = s.players[p.slot];
			dst.active = true;
			dst.isCpu = p.isBot;
			if (!p.isBot && p.slot < 8)
				humanMask |= static_cast<uint8_t>(1u << p.slot);
			if (s.teamBattle)
			{
				if (isTwosQueue)
				{
					// 2v2 Unranked queue strictly enforces Red (0) vs Blue (1) ONLY (zero Green team allowed).
					dst.teamId = (p.team <= 1u) ? p.team : static_cast<uint8_t>(p.slot & 1);
				}
				else if (p.team < 4u)
					dst.teamId = p.team;
				else if (inRoom && hasValidRoomSlot)
					dst.teamId = rm.slots[static_cast<size_t>(roomSlot)].team;
				else
					dst.teamId = static_cast<uint8_t>(p.slot & 1);
			}
			else
			{
				// Canonicalize unused teamId to 0 in FFA matches so stale room team bytes
				// never diverge across peers or leak into S4SK / MatchPlayerSetup.
				dst.teamId = 0u;
			}
			if (p.isLocal)
			{
				const ResolvedLocalHandoverPick resolvedLocal = ResolveLocalHandoverFighterPick(
					inPracticeQueueSnap,
					awaitingPracticeLaunchSnap,
					onCssLiveSnap,
					prePracticePickSnap,
					hasLiveCssPick,
					liveCssFid,
					liveCssCid,
					rememberedFidSnap,
					rememberedCidSnap,
					GetLocalRandomWireByte());
				dst.fighterId = resolvedLocal.fighterId;
				dst.costumeId = resolvedLocal.costumeId;
			}
			else
			{
				bool hasRoomPick = false;
				uint8_t roomFid = 0xFFu;
				uint8_t roomCid = 0u;
				if (inRoom && rm.inRoom && hasValidRoomSlot)
				{
					const auto& rsl = rm.slots[static_cast<size_t>(roomSlot)];
					if (rsl.occupied && !rsl.sittingOut && !rsl.watching && rsl.fighterId != 0xFFu)
					{
						hasRoomPick = true;
						roomFid = rsl.fighterId;
						roomCid = rsl.costumeId;
					}
				}
				uint8_t liveRemKind = 1u;
				uint8_t liveRemFid = 0xFFu;
				uint8_t liveRemCid = 0u;
				const int cssSlotForRemote = inRoom
					? (hasValidRoomSlot ? roomSlot : p.slot)
					: ((stayPairedSnap && ho.players.size() == 2u) ? 1 : -1);
				if (cssSlotForRemote >= 0 && cssSlotForRemote < 8)
				{
					const uint32_t sbRem = kVaCssSelectionBlock + static_cast<uint32_t>(cssSlotForRemote) * kCssSlotStride;
					if (memory_isAddressRangeAccessible(sbRem + 0x18u, 0x0Cu))
					{
						liveRemKind = ReadU8(sbRem + 0x18u + 0x06u);
						liveRemFid = ReadU8(sbRem + 0x18u + 0x02u);
						liveRemCid = ReadU8(sbRem + 0x18u + 0x04u);
					}
				}
				ResolveRemoteHandoffInitialFighter(
					hasRoomPick, roomFid, roomCid,
					liveRemKind, liveRemFid, liveRemCid,
					kDefaultRosterFighterIds[p.slot % 4],
					dst.fighterId, dst.costumeId);
			}
			if (p.isLocal)
			{
				const uint32_t cssSlot = (inRoom && rm.localSlot >= 0 && rm.localSlot < 4)
					? static_cast<uint32_t>(rm.localSlot)
					: 0u;
				if (IsMiiUiFighterId(dst.fighterId))
				{
					PopulateLocalPlayerMiiForSlot(
						cssSlot, s.allowCustomMiiSize, rememberedMiiSlotSnap, dst,
						g_cssVisitMiiRestore.HasUserSelected());
				}
				else
				{
					ClearPlayerMiiState(dst);
					if (s.customSpecialsEnabled)
					{
						const uint32_t spVa = kVaCssSelectionBlock + cssSlot * kCssSlotStride + 0x18u + 0x0Cu;
						std::array<uint8_t, 4> rawSp{};
						const bool hasLiveSp = memory_isAddressRangeAccessible(spVa, 4u);
						if (hasLiveSp)
						{
							for (size_t i = 0u; i < 4u; ++i)
								rawSp[i] = ReadU8(spVa + static_cast<uint32_t>(i));
						}
						dst.customSpecials = ResolveS4cpLockedNonMiiCustomSpecials(
							true, dst.fighterId, hasLiveSp, rawSp);
						dst.hasCustomSpecials = true;
					}
				}
				if (inRoom)
				{
					std::array<uint8_t, 4> loadoutSp{};
					smash4_online::EquipmentLoadout loadoutEq{};
					bool loadoutSpAuth = false;
					const bool hasLoadout = ReadLocalCssFighterLoadout(
						dst.fighterId, loadoutSp, loadoutEq, &loadoutSpAuth);
					if (hasLoadout)
					{
						if (s.customSpecialsEnabled && !IsMiiUiFighterId(dst.fighterId))
						{
							dst.customSpecials = ResolveRoomLocalNonMiiCustomSpecials(
								true, dst.fighterId, dst.customSpecials,
								true, loadoutSpAuth, loadoutSp);
							dst.hasCustomSpecials = true;
						}
						dst.equipment = s.casual.resolve_slot_equipment(true, loadoutEq);
					}
					else
					{
						dst.equipment = s.casual.resolve_slot_equipment(true, smash4_online::EquipmentLoadout{});
					}
				}
			}
			else if (inRoom && s.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal))
			{
				dst.equipment = s.casual.resolve_slot_equipment(true, smash4_online::EquipmentLoadout{});
			}
			if (p.isLocal && hasLiveKc)
			{
				dst.hasKeyConfig = true;
				dst.keyConfig = liveKc;
			}
			if (p.isBot)
			{
				dst.padSlot = -1;
				dst.padType = 0u;
			}
			else if (p.isLocal)
			{
				const uint8_t localPt = DetectActiveLocalNativeKpadPadType();
				dst.padType = localPt;
				if (IsNativeKpadPadTypeU8(localPt))
					dst.padSlot = 2;
				else if (IsForGloryMode() || localIsGc)
					dst.padSlot = static_cast<int8_t>(9 + p.slot);
				else
					dst.padSlot = (p.slot == 0) ? 0 : static_cast<int8_t>(p.slot + 1);
			}
			else if (IsForGloryMode())
			{
				dst.padType = 0u;
				dst.padSlot = static_cast<int8_t>(9 + p.slot);
			}
			else
			{
				dst.padType = 0u;
				dst.padSlot = (p.slot == 0) ? 0 : static_cast<int8_t>(p.slot + 1); // 0=VPAD0, 2..4=KPAD0..2
			}
			dst.displayName = !p.displayName.empty() ? p.displayName : p.connectCode;
			dst.connectCode = p.connectCode;
			// Leave overhead nametag empty ("") so Smash 4 natively renders P1/P2/P3/P4 unless
			// the player explicitly selected a local Smash 4 custom nametag on CSS (filtered).
			if (p.isLocal && !liveTag.empty())
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				dst.nametag = smash4_online::filter_synced_custom_nametag(liveTag);
#else
				dst.nametag = liveTag;
#endif
			}
			else
			{
				dst.nametag.clear();
			}
		}
		g_activeHumanSlotMask.store(humanMask, std::memory_order_release);
		return s;
	}

	void PopulateLocalPlayerMiiForSlot(uint32_t cssSlot,
	                                   bool allowCustomSize,
	                                   uint32_t rememberedMiiSlot,
	                                   PlayerSetup& dst,
	                                   bool userSelectedMiiThisVisit) noexcept
	{
		if (!IsMiiUiFighterId(dst.fighterId))
		{
			ClearPlayerMiiState(dst);
			return;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		smash4_online::CustomMiiSyncRecord localMii{};
		std::array<uint8_t, 4> localSpecials{ 0u, 0u, 0u, 0u };
		const smash4_online::CssMiiSpecialsOverride miiSpecialsSnap = SnapshotCssMiiSpecialsOverride();
		const smash4_online::CssMiiSpecialsOverride* miiSpecialsPtr =
			miiSpecialsSnap.active ? &miiSpecialsSnap : nullptr;
		bool ok = ForGloryOnline::Extensions::ReadLocalCssMii(
			cssSlot, dst.fighterId, allowCustomSize, localMii, localSpecials, rememberedMiiSlot,
			miiSpecialsPtr, userSelectedMiiThisVisit);
		if (!ok)
		{
			const uint8_t cls = static_cast<uint8_t>(dst.fighterId - 1u);
			ok = smash4_online::build_default_custom_mii_sync_record(cls, localMii);
			localSpecials = { 0u, 0u, 0u, 0u };
		}
		if (ok)
		{
			ApplyMiiRecordToPlayerSetup(localMii, dst);
			dst.customSpecials = localSpecials;
		}
		else
		{
			ClearPlayerMiiState(dst);
		}
#else
		(void)cssSlot;
		(void)allowCustomSize;
		(void)rememberedMiiSlot;
		ClearPlayerMiiState(dst);
#endif
	}


	void RecordMatchResultFromGuestLocked() noexcept
	{
		const uint32_t gameNum = (g_activeGameNumber == 0u) ? 1u : g_activeGameNumber;
		if (g_abortingToCss.load(std::memory_order_relaxed) || g_desyncDetectedInGame)
			return;
		if (g_recordedResultForGame == gameNum)
			return;
		if (!memory_isAddressRangeAccessible(kVaMatchResult, 0x28u))
			return;

		// Guard against premature result latching on TIME! ties entering Sudden Death:
		// retail MeleeRule::SuddenDeathCheck (0x02FD59FC) writes MatchResult+0x127D4 = 7 on tie
		// (normal/SD finish writes 8 at 0x02FD5D44 before MatchResult::FinalizeWinner 0x02FD5158;
		// LRAS / No Contest writes 9). Once MeleeScene::onEnterResult has already entered Results
		// or endReason == 9 (No Contest), never defer latch on numWinners != 1 (#128).
		const uint8_t endReason = memory_isAddressRangeAccessible(kVaMatchResult + 0x127D4u, 1u)
			? ReadU8(kVaMatchResult + 0x127D4u)
			: 0u;

		MatchResultSummary mr{};
		mr.valid = true;
		mr.endReason = endReason;
		mr.gameNumber = gameNum;
		mr.isTeamBattle = (ReadU8(kVaMatchResult + 0x02u) != 0u);
		mr.numWinners = ReadU8(kVaMatchResult + 0x12u);
		const uint8_t numWinTeams = ReadU8(kVaMatchResult + kMatchResultNumWinTeamsOff);
		mr.winnerSlot = ReadU8(kVaMatchResult + 0x22u);
		mr.winnerTeam = ReadU8(kVaMatchResult + 0x23u);
		mr.displayWinnerSlot = ReadU8(kVaMatchResult + 0x24u);
		mr.lastPlaceSlot = ReadU8(kVaMatchResult + 0x25u);

		const bool resultEntered = IsMatchEndResultEnteredLocked();
		const bool inSuddenDeathAtEnd = IsMatchEndInSuddenDeathLocked();
		NotifyMatchEndResultOutcomeLocked(endReason, mr.numWinners, mr.isTeamBattle);
		if (ShouldDeferMatchResultLatch(
		        endReason, mr.numWinners, mr.isTeamBattle,
		        g_inMeleeScene.load(std::memory_order_acquire), resultEntered,
		        false, numWinTeams, inSuddenDeathAtEnd))
		{
			cemuLog_log(LogType::Force,
				"[Smash4Online] MatchResult game={} deferring latch (endReason={} numWinners={} numWinTeams={} teams={} resultEntered={})",
				gameNum, static_cast<unsigned>(endReason), static_cast<unsigned>(mr.numWinners),
				static_cast<unsigned>(numWinTeams), mr.isTeamBattle ? 1 : 0, resultEntered ? 1 : 0);
			return;
		}

		for (uint32_t s = 0; s < 8u; ++s)
		{
			const uint32_t base = kVaMatchResultPlayers + s * kMatchResultPlayerStride;
			if (!memory_isAddressRangeAccessible(base, 0x2474u))
				break;
			auto& pr = mr.players[s];
			pr.kind = static_cast<int8_t>(ReadU8(base + 0x03u));
			pr.elimFrame = ReadBE32(base + 0x2470u);
			const int8_t mrStocksAt0x10 = static_cast<int8_t>(ReadU8(base + wiiunet::smash4::kMatchResultStocksOff));
			pr.rank = ReadU8(base + 0x15u);
			pr.kos = ReadBE32(base + 0x18u);
			pr.falls = ReadBE32(base + 0x1Cu);
			pr.sds = ReadBE16(base + 0x20u);
			uint32_t entryStocksAt0xC4 = 0u;
			bool hasEntryStocks = false;
			// Latch live fighter stocks (+0xC4) & damage % (+0xB4) from FighterManager before Results clears fighters.
			if (memory_isAddressRangeAccessible(wiiunet::smash4::kFighterManagerPtrAddr, 4u))
			{
				const uint32_t fmPtr = ReadBE32(wiiunet::smash4::kFighterManagerPtrAddr);
				const uint32_t entryOff = wiiunet::smash4::kFmEntriesOff + s * 4u;
				if (wiiunet::smash4::valid_mem2_ptr(fmPtr) &&
				    memory_isAddressRangeAccessible(fmPtr + entryOff, 4u))
				{
					const uint32_t entryPtr = ReadBE32(fmPtr + entryOff);
					if (wiiunet::smash4::valid_mem2_ptr(entryPtr))
					{
						if (memory_isAddressRangeAccessible(entryPtr + 0xC4u, 4u))
						{
							entryStocksAt0xC4 = ReadBE32(entryPtr + 0xC4u);
							hasEntryStocks = true;
						}
						if (memory_isAddressRangeAccessible(entryPtr + wiiunet::smash4::kEntryDamageOff, 4u))
						{
							const uint32_t dmgBits = ReadBE32(entryPtr + wiiunet::smash4::kEntryDamageOff);
							float dmg = 0.0f;
							std::memcpy(&dmg, &dmgBits, sizeof(dmg));
							if (std::isfinite(dmg) && dmg >= 0.0f && dmg <= 999.9f)
								pr.damagePercent = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(std::lround(dmg)), 0, 999));
						}
					}
				}
			}
			pr.stocks = ResolveLatchedMatchResultStocks(
				pr.elimFrame, mrStocksAt0x10, entryStocksAt0xC4, hasEntryStocks);
		}

		g_recordedResultForGame = gameNum;
		g_lastMatchResult = mr;
		g_matchResultWallMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		g_resultUpdateTicks = 0u;
		g_gameEndSlowMoCompleted = false;
		// Clear any race-latched disconnect / LRAS timers the instant a non-Sudden-Death result latches.
		g_peerDisconnectedLatched = false;
		g_remoteLrasAbortLatched = false;
		g_disconnectCountdownFrames = 0;
		g_lrasHoldFrames = 0;

		const bool validWinner = ShouldTreatMatchWinnerValid(
			endReason, mr.numWinners, mr.isTeamBattle, mr.winnerSlot, false, numWinTeams);
		uint8_t activePlayerCount = 0u;
		uint8_t matchSide0Team = 0u;
		bool foundSide0Team = false;
		for (int s = 0; s < 4; ++s)
		{
			if (g_activeSetup.players[s].active)
			{
				++activePlayerCount;
				if (!foundSide0Team)
				{
					matchSide0Team = g_activeSetup.players[s].teamId;
					foundSide0Team = true;
				}
			}
		}
		const uint8_t matchWinnerTeam = (mr.winnerSlot < 4u) ? g_activeSetup.players[mr.winnerSlot].teamId : 0u;
		const uint8_t matchWinSide = ResolveRoomMatchResultWinSide(
			g_activeSetup.teamBattle,
			mr.winnerSlot,
			matchWinnerTeam,
			matchSide0Team,
			false,
			1u);
		if (validWinner)
		{
			if (g_activeSetup.teamBattle)
				g_setWins[matchWinSide]++;
			else
				g_setWins[mr.winnerSlot]++;
		}

		g_pendingBo3NextGame = false;
		g_pairedRematchState = PairedRematchState::Idle;
		g_pendingClearHandoverOnReturn = true;

		auto buildReportedGameResult = [&]() -> BrawlOnlineCore::ReportedGameResult {
			BrawlOnlineCore::ReportedGameResult rep{};
			rep.end = 0u;
			rep.game = gameNum;
			rep.winner = mr.winnerSlot;
			rep.numPlayers = std::max<uint8_t>(2u, activePlayerCount);
			rep.stageId = g_activeSetup.stageId;
			rep.frames = static_cast<uint32_t>(Rollback::GetSimFrame());
			for (int s = 0; s < 4; ++s)
			{
				if (g_activeSetup.players[s].active)
				{
					rep.presentMask |= static_cast<uint8_t>(1u << s);
					rep.stocks[s] = mr.players[s].stocks;
					rep.fighterId[s] = g_activeSetup.players[s].fighterId;
					rep.team[s] = g_activeSetup.players[s].teamId;
					rep.place[s] = mr.players[s].rank;
				}
			}
			return rep;
		};

		if (g_activeSetup.rankedMode && validWinner && BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::RankedOnGameResult(buildReportedGameResult());
			BrawlOnlineCore::StageSetupOnGameResult(mr.winnerSlot, g_activeSetup.stageId);
			if (!BrawlOnlineCore::StageSetupSetDone())
			{
				g_pendingBo3NextGame = true;
				g_bo3LastWinnerSlot = static_cast<int>(mr.winnerSlot);
				g_pendingClearHandoverOnReturn = false;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
				{
					(void)ForGloryOnline::Extensions::AdvanceRankedSssNextGame(
						matchWinSide, g_activeSetup.stageId, g_activeSetup.stageForm);
				}
#endif
			}
			else
			{
				g_pendingBo3NextGame = false;
				g_bo3LastWinnerSlot = -1;
				g_pendingClearHandoverOnReturn = true;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::ClearRankedSssSet();
#endif
			}
		}
		else if (g_inRoomSessionMode && validWinner && BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto rm = g_mockRoomActive ? g_mockRoomSnapshot : BrawlOnlineCore::GetRoomSnapshot();
			const auto setPlan = EvaluateRoomSetReportBeforeGame(
				g_inRoomSessionMode,
				validWinner,
				rm.set.active,
				rm.set.finished,
				rm.set.bestOf,
				rm.ruleset.bestOf,
				g_roomRules.bestOf,
				rm.set.game,
				gameNum);
			if (setPlan.shouldReport)
			{
				if (!g_mockRoomActive && rm.set.bestOf < 3u && rm.ruleset.bestOf < 3u && setPlan.effectiveBestOf >= 3u)
				{
					(void)BrawlOnlineCore::RoomSetBestOf(setPlan.effectiveBestOf);
					// Resync signature silently without re-locking g_mtx (already held by caller).
					const auto rmSync = g_mockRoomActive ? g_mockRoomSnapshot : BrawlOnlineCore::GetRoomSnapshot();
					if (rmSync.inRoom)
					{
						g_lastSyncedRulesSig = ComputeRoomRulesSignature(rmSync);
						g_rulesSigInitialized = true;
					}
				}

				uint8_t side0Team = 0u;
				for (int s = 0; s < 4; ++s)
				{
					if (g_activeSetup.players[s].active)
					{
						side0Team = g_activeSetup.players[s].teamId;
						break;
					}
				}
				const uint8_t winnerTeam = (mr.winnerSlot < 4u) ? g_activeSetup.players[mr.winnerSlot].teamId : 0u;
				const uint8_t winSide = ResolveRoomMatchResultWinSide(
					g_activeSetup.teamBattle,
					mr.winnerSlot,
					winnerTeam,
					side0Team,
					rm.set.active,
					rm.set.sideSlots[1]);
				BrawlOnlineCore::RoomReportSetGame(setPlan.reportGameNum, winSide, g_activeSetup.stageId);

				const auto rmAfter = g_mockRoomActive ? g_mockRoomSnapshot : BrawlOnlineCore::GetRoomSnapshot();
				const bool stageActiveAfter = BrawlOnlineCore::StageSetupIsActive();
				const bool stageSetDoneAfter = BrawlOnlineCore::StageSetupSetDone();
				if (ShouldContinueRoomSetToNextGame(
				        rmAfter.set.finished, stageActiveAfter, stageSetDoneAfter, setPlan.effectiveBestOf))
				{
					g_pendingBo3NextGame = true;
					g_bo3LastWinnerSlot = static_cast<int>(mr.winnerSlot);
					g_pendingClearHandoverOnReturn = false;
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode() && ForGloryOnline::Extensions::HasRankedSssSetState())
					{
						(void)ForGloryOnline::Extensions::AdvanceRankedSssNextGame(
							winSide, g_activeSetup.stageId, g_activeSetup.stageForm);
					}
#endif
				}
				else
				{
					g_pendingBo3NextGame = false;
					g_bo3LastWinnerSlot = -1;
					g_pendingClearHandoverOnReturn = true;
#if defined(ENABLE_4GLORY_PLUGIN)
					if (IsForGloryMode())
					{
						ForGloryOnline::Extensions::SetRankedSssEngaged(false);
						ForGloryOnline::Extensions::ClearRankedSssSet();
					}
#endif
				}
			}
			else
			{
				// Free-Play Room (bestOf == 0): track per-room games won per occupied Room slot for CSS Win Stars.
				auto bumpRoomSlotForMatchSlot = [&](int matchSlot) {
					if (matchSlot < 0 || matchSlot >= 4)
						return;
					const std::string& pName = g_activeSetup.players[matchSlot].displayName;
					if (!pName.empty())
					{
						for (int rs = 0; rs < 4 && rs < static_cast<int>(rm.slots.size()); ++rs)
						{
							if (rm.slots[rs].occupied && rm.slots[rs].name == pName)
							{
								++g_roomLocalSessionWins[rs];
								return;
							}
						}
					}
					++g_roomLocalSessionWins[matchSlot];
				};
				if (g_activeSetup.teamBattle)
				{
					const uint8_t winTeam = (mr.winnerSlot < 4u) ? g_activeSetup.players[mr.winnerSlot].teamId : 0u;
					for (int s = 0; s < 4; ++s)
					{
						if (g_activeSetup.players[s].active && g_activeSetup.players[s].teamId == winTeam)
							bumpRoomSlotForMatchSlot(s);
					}
				}
				else if (mr.winnerSlot < 4u)
				{
					bumpRoomSlotForMatchSlot(static_cast<int>(mr.winnerSlot));
				}
			}
		}
		else
		{
			if (ShouldReportPublicCasualGameResult(
			        g_activeSetup.startNetSession,
			        g_activeSetup.rankedMode,
			        g_inRoomSessionMode,
			        g_mockRoomActive,
			        g_hasActiveHandover,
			        g_activeHandover.mode,
			        validWinner,
			        endReason,
			        Rollback::IsReplayPlaybackActive(),
			        Rollback::IsSpectatePlaybackActive()) &&
			    BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				BrawlOnlineCore::PublicCasualOnGameResult(g_activeHandover, buildReportedGameResult());
			}
			if (ShouldStayPairedAfterMatch(g_activeSetup.rankedMode, g_inRoomSessionMode,
			                               g_activeHandover.mode, g_hasActiveHandover,
			                               g_peerDisconnectedLatched, g_desyncDetectedInGame))
			{
				g_pairedRematchState = PairedRematchState::StayAfterGameEnd;
				g_pendingClearHandoverOnReturn = false;
				g_pairedLastStageId = g_activeSetup.stageId;
			}
		}

		// Phase B Room Rotation: report authoritative outcome when a Free-Play match or completed
		// Bo3/Bo5/Bo7 Room Set ends (including draws & No Contest), never mid-set.
		if (g_inRoomSessionMode && !g_pendingBo3NextGame && !g_mockRoomActive &&
		    BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			std::array<uint8_t, 4> rawRanks{ 0xFFu, 0xFFu, 0xFFu, 0xFFu };
			for (int s = 0; s < 4; ++s)
				rawRanks[static_cast<size_t>(s)] = mr.players[s].rank;
			const bool isNoContestEnd = (endReason == 9u);
			const auto rotOut = ResolveRoomRotationMatchOutcome(
				g_activeSetup.teamBattle,
				g_activeSetup.players,
				mr.winnerSlot,
				mr.winnerTeam,
				validWinner,
				isNoContestEnd,
				false,
				0u,
				rawRanks);
			BrawlOnlineCore::RoomReportMatchOutcome(
				rotOut.outcomeKind,
				rotOut.winnerMask,
				rotOut.forfeiterMask,
				rotOut.winnerTeam,
				rotOut.placements);
		}

		// Atomically enter MatchEndedPendingExit with explicit ExitDisposition so post-game
		// disconnect banners, LRAS aborts, and stale handovers are permanently suppressed for this game.
		const bool stayPaired = (g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
		const ExitDisposition exitDisp =
			ComputeExitDisposition(g_pendingBo3NextGame, g_activeSetup.saltyRunback, false, stayPaired);
		if (GetMatchLifecyclePhase() == MatchLifecyclePhase::InMatchActive)
			TransitionPhaseLocked(MatchLifecyclePhase::MatchEndedPendingExit, exitDisp);
		Rollback::SetPostMatchStallTimeoutMs(static_cast<uint32_t>(kMatchEndHostStallDetachMs));
		Smash4AudioRollback::OnMatchResultConfirmed();

		cemuLog_log(LogType::Force,
			"[Smash4Online] MatchResult game={} winnerSlot={} teams={} numWinners={} setWins=[{},{}] ranked={} bo3Next={} stayPaired={} stage={}",
			gameNum, mr.winnerSlot, mr.isTeamBattle ? 1 : 0, mr.numWinners,
			g_setWins[0], g_setWins[1], g_activeSetup.rankedMode ? 1 : 0,
			g_pendingBo3NextGame ? 1 : 0, stayPaired ? 1 : 0, g_activeSetup.stageId);
		{
			const std::string fields =
				std::string("{\"game\":") + std::to_string(gameNum) +
				",\"winner_slot\":" + std::to_string(static_cast<unsigned>(mr.winnerSlot)) +
				",\"teams\":" + (mr.isTeamBattle ? "true" : "false") +
				",\"num_winners\":" + std::to_string(static_cast<unsigned>(mr.numWinners)) +
				",\"set_wins\":[" + std::to_string(g_setWins[0]) + "," + std::to_string(g_setWins[1]) + "]" +
				",\"ranked\":" + (g_activeSetup.rankedMode ? "true" : "false") +
				",\"bo3_next\":" + (g_pendingBo3NextGame ? "true" : "false") +
				",\"stay_paired\":" + (stayPaired ? "true" : "false") +
				",\"stage\":" + std::to_string(static_cast<unsigned>(g_activeSetup.stageId)) + "}";
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
				"match_result",
				Rollback::GetBootSwapCount(),
				g_currentScene,
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
				StateToString(g_state.load(std::memory_order_acquire)),
				fields);
		}
	}

	bool ApplyMeleeAbortFlags(uint32_t meleePausePtr) noexcept
	{
		if (g_meleeIntroAbortGate.IsDeferring())
			return false;
		if (meleePausePtr < 0x10000000u || !memory_isAddressRangeAccessible(meleePausePtr + 0x189u, 4u))
			return false;
		uint32_t curStateFn = 0u;
		if (memory_isAddressRangeAccessible(meleePausePtr + 0x1F8u, 4u))
			curStateFn = ReadBE32(meleePausePtr + 0x1F8u);
		// Clear global PauseMgr active-pause mask (USA v304 0x10496A48) ONLY before entering
		// MeleePause's quit pipeline. Once inside State_CheckLRAS (0x02FC6374), BattleFreeze::Set
		// intentionally sets bit 2 on 0x10496A48 so battle teardown finishes cleanly.
		constexpr uint32_t kVaGlobalPauseMask = 0x10496A48u;
		if (ShouldClearGlobalPauseMaskOnAbort(curStateFn) &&
		    memory_isAddressRangeAccessible(kVaGlobalPauseMask, 4u))
		{
			WriteBE32(kVaGlobalPauseMask, 0u);
		}
		// If MeleePause is currently in State_Paused (0x02FC5A80) or paused flag (+0xD0) is set,
		// clear +0xD0 so retail UpdatePaused transitions out of Pause into BeginQuit (#257).
		if (memory_isAddressRangeAccessible(meleePausePtr + 0xD0u, 1u) &&
		    (curStateFn == 0x02FC5A80u || ReadU8(meleePausePtr + 0xD0u) != 0u))
		{
			WriteU8(meleePausePtr + 0xD0u, 0u);
		}
		WriteU8(meleePausePtr + 0x189u, 1u); // forceQuit -> BeginQuit (0x02FC647C)
		WriteU8(meleePausePtr + 0x18Au, 1u);
		WriteU8(meleePausePtr + 0x18Bu, 1u);
		WriteU8(meleePausePtr + 0x18Cu, 0u); // getQuitCode() == 4 (No Contest)
		if (g_hasStateLrasDone && memory_isAddressRangeAccessible(meleePausePtr + 0x1F4u, 8))
		{
			if (!IsMeleePauseInQuitPipeline(curStateFn))
			{
				WriteBE16(meleePausePtr + 0x1F4u, 0u);
				WriteBE16(meleePausePtr + 0x1F6u, 0xFFFFu);
				WriteBE32(meleePausePtr + 0x1F8u, 0x02FC6300u);
			}
		}
		if (!Rollback::IsResimulating())
			ForceCloseStuckBattlePopupNoCtx();
		return true;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	bool GetDeterministicCalendarTicks(uint64_t& ticksOut) noexcept
	{
		return ComputeDeterministicCalendarTicks(
			g_state.load(std::memory_order_acquire),
			g_activeMatchSeedAtomic.load(std::memory_order_acquire),
			Rollback::GetSimFrame(),
			ticksOut);
	}


	void ReseedMatchPrngNow()
	{
		ReseedMatchPrngWithSalt(0ull);
	}

	void ReseedMatchPrngWithSalt(uint64_t salt)
	{
		uint64_t matchSeed = 0;
		{
			std::lock_guard lk(g_mtx);
			matchSeed = g_activeSetup.matchSeed;
		}
		const uint64_t seed64 = ComputeSaltedPreFrame0PrngSeed(matchSeed, salt);
#if defined(ENABLE_4GLORY_PLUGIN)
		// Shared deterministic USA v304 Master PRNG + nw::snd seeding (wiiunet/smash4/session_seed.h),
		// bit-identical to 4glory-jit crossplay mode so CrossplayDigestV2::rng_crc matches from Frame 0.
		for (uint32_t s = 0u; s < 3u; ++s)
		{
			const uint64_t sub = wiiunet::smash4::seed::derive_subseed(
				seed64, wiiunet::smash4::seed::kDomainGuestMatch ^ static_cast<uint64_t>(s));
			const auto st = wiiunet::smash4::seed::expand_smash_xorshift128(
				wiiunet::smash4::seed::seed_low32_nonzero(sub));
			const uint32_t base = wiiunet::smash4::seed::kGuestMasterRngAddr +
				s * wiiunet::smash4::seed::kGuestMasterSlotStride;
			WriteBE32(base + 0x00u, st.x);
			WriteBE32(base + 0x04u, st.y);
			WriteBE32(base + 0x08u, st.z);
			WriteBE32(base + 0x0Cu, st.w);
		}
		{
			const uint64_t sub3 = wiiunet::smash4::seed::derive_subseed(
				seed64, wiiunet::smash4::seed::kDomainGuestMusic ^ seed64);
			const auto st3 = wiiunet::smash4::seed::expand_smash_xorshift128(
				wiiunet::smash4::seed::seed_low32_nonzero(sub3));
			const uint32_t base3 = wiiunet::smash4::seed::kGuestMasterRngAddr +
				3u * wiiunet::smash4::seed::kGuestMasterSlotStride;
			WriteBE32(base3 + 0x00u, st3.x);
			WriteBE32(base3 + 0x04u, st3.y);
			WriteBE32(base3 + 0x08u, st3.z);
			WriteBE32(base3 + 0x0Cu, st3.w);
		}
		WriteU8(wiiunet::smash4::seed::kGuestMasterRngAddr + 0x40u, 1u);
		WriteU8(wiiunet::smash4::seed::kGuestMasterRngAddr + 0x41u, 0u);
		WriteU8(wiiunet::smash4::seed::kGuestMasterRngAddr + 0x42u, 0u);
		WriteU8(wiiunet::smash4::seed::kGuestMasterRngAddr + 0x43u, 0u);
		WriteBE32(wiiunet::smash4::seed::kGuestMasterRngAddr + 0x44u, 0u);
		const uint64_t sndSub = wiiunet::smash4::seed::derive_subseed(
			seed64, wiiunet::smash4::seed::kDomainGuestSpawn);
		WriteBE32(wiiunet::smash4::seed::kGuestNwSndRngAddr,
			wiiunet::smash4::seed::seed_low32_nonzero(sndSub));
#else
		const uint32_t sHi = static_cast<uint32_t>((seed64 >> 32) & 0xFFFFFFFFu);
		const uint32_t sLo = static_cast<uint32_t>(seed64 & 0xFFFFFFFFu);
		WriteBE32(kVaMasterPrng + 0x00u, sHi ? sHi : 0x12345678u);
		WriteBE32(kVaMasterPrng + 0x04u, sLo ? sLo : 0x9ABCDEF0u);
		WriteBE32(kVaMasterPrng + 0x08u, (sHi ^ 0xA5A55A5Au) | 1u);
		WriteBE32(kVaMasterPrng + 0x0Cu, (sLo ^ 0x5A5AA5A5u) | 1u);
#endif
		{
			std::lock_guard lk(g_gpTraceMtx);
			g_lastLoggedChkFrame = -1;
			for (auto& e : g_gpTraceRing)
				e.frame = -1;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		ClearFighterTelemetryRing();
#endif
	}

	uint32_t ComputeCanonicalBattleInitSeed(uint64_t matchSeed) noexcept
	{
		const uint64_t seed64 = (matchSeed != 0ull) ? matchSeed : 0x534D345355533330ULL;
#if defined(ENABLE_4GLORY_PLUGIN)
		return wiiunet::smash4::seed::seed_low32_nonzero(
			wiiunet::smash4::seed::derive_subseed(seed64, wiiunet::smash4::seed::kDomainGuestMatch));
#else
		const uint32_t sLo = static_cast<uint32_t>(seed64 & 0xFFFFFFFFu);
		return sLo ? sLo : 0x9ABCDEF0u;
#endif
	}

	void CanonicalizePreFrame0MatchTimers() noexcept
	{
		// Retail MeleeScene State 0x60 (0x02FF2994) zeroes GameFrameTimer (+0x14 MatchFrameCounter
		// and +0x20 TotalFrameCounter) BEFORE State 0x61 dispatches async asset loading, while
		// State 0x63 polls completion on Core 1 and increments both counters every frame.
		// Canonicalize both counters to kCanonicalMatchFrameAtUnpaused12 (17u) at tick=12,
		// matching 4glory-jit bit-exact regardless of SSD/CPU/shader-compile load speed.
		if (IsGuestWritable(0x10470D00u, 0x28u))
		{
			uint8_t* dst = memory_getPointerFromVirtualOffset(0x10470D00u);
			Rollback::EnsureWritable(dst, 0x28u);
			CanonicalizeMatchFrameTimerBuffer(dst);
		}
		else
		{
			WriteBE32(0x10470D14u, kCanonicalMatchFrameAtUnpaused12);
			WriteBE32(0x10470D20u, kCanonicalMatchFrameAtUnpaused12);
		}
		// Canonicalize Smash 4's MainLoop timing counters (0x1042B99C..0x1042B9CA) before
		// Frame-0 S0 capture so asymmetric pre-match VSync accumulation (e.g. Mii FFL bake
		// or PreMatchConnect wait) cannot leak g_vsyncCount >= 1 into Frame 0..30.
		if (IsGuestWritable(kVaMainLoopTimingBase, kMainLoopTimingSpan))
		{
			uint8_t* timingDst = memory_getPointerFromVirtualOffset(kVaMainLoopTimingBase);
			Rollback::EnsureWritable(timingDst, kMainLoopTimingSpan);
			CanonicalizeMainLoopTimingBuffer(timingDst);
		}
	}

	uint32_t CanonicalizeMiiHudBustResidualMotionsAtState6A(uint32_t battleScenePtr) noexcept
	{
		// Canonicalize BattleScene::battleAppFrameCounter (+0x0C, incremented every BattleApp::update)
		// to the retail 0-Mii value (2u) so variable state 0x69 (MiiHudBust) Core-1 polling frames
		// cannot shift battleScene+0x0C across peers.
		if (battleScenePtr >= 0x10000000u && battleScenePtr < 0x50000000u &&
		    IsGuestWritable(battleScenePtr + kBattleSceneFrameCounterOff, 4u))
		{
			uint8_t* cntDst = memory_getPointerFromVirtualOffset(battleScenePtr + kBattleSceneFrameCounterOff);
			Rollback::EnsureWritable(cntDst, 4u);
			WriteBE32(battleScenePtr + kBattleSceneFrameCounterOff, kCanonicalBattleAppFrameAtState6A);
		}

		// Walk FighterManager (0x102F7024) using the exact same pointer chain as CrossplayDigestV2
		// and zero residual MiiHudBust pose (0x25A/0x256/0x260) MotionModuleImpl frame cursors
		// (+0x3C/+0x40/+0x44/+0x4C/+0x50) left dirty by 0x029C6C9C -> 0x029C6FF8 during state 0x69.
		auto validMem2Aligned = [](uint32_t va) noexcept -> bool {
			return va >= 0x10000000u && va < 0x50000000u && (va & 3u) == 0u;
		};
		if (!memory_isAddressRangeAccessible(0x102F7024u, 4u))
			return 0u;
		const uint32_t fmPtr = ReadBE32(0x102F7024u);
		if (!validMem2Aligned(fmPtr) || !memory_isAddressRangeAccessible(fmPtr + 0x18u, 4u))
			return 0u;
		const uint32_t slotCount = std::min<uint32_t>(ReadBE32(fmPtr + 0x18u), 8u);
		uint32_t canonicalized = 0u;
		for (uint32_t slot = 0u; slot < slotCount; ++slot)
		{
			const uint32_t entrySlotVa = fmPtr + 0x24u + slot * 4u;
			if (!memory_isAddressRangeAccessible(entrySlotVa, 4u))
				continue;
			const uint32_t entryPtr = ReadBE32(entrySlotVa);
			if (!validMem2Aligned(entryPtr) || !memory_isAddressRangeAccessible(entryPtr + 0x14EFu, 1u))
				continue;
			const uint8_t entryState = ReadU8(entryPtr + 0x14EFu);
			if (entryState == 0u || entryState == 7u)
				continue;
			if (!memory_isAddressRangeAccessible(entryPtr + 0xDC0u, 4u))
				continue;
			const uint32_t fighterPtr = ReadBE32(entryPtr + 0xDC0u);
			if (!validMem2Aligned(fighterPtr) || !memory_isAddressRangeAccessible(fighterPtr + 0x28u, 4u))
				continue;
			const uint32_t accPtr = ReadBE32(fighterPtr + 0x28u);
			if (!validMem2Aligned(accPtr) || !memory_isAddressRangeAccessible(accPtr + 0x44u, 4u))
				continue;
			const uint32_t motionPtr = ReadBE32(accPtr + 0x44u);
			if (!validMem2Aligned(motionPtr) || !IsGuestWritable(motionPtr, 0x60u))
				continue;
			uint8_t* motionDst = memory_getPointerFromVirtualOffset(motionPtr);
			Rollback::EnsureWritable(motionDst, 0x60u);
			if (CanonicalizeMiiHudBustResidualMotionBuffer(motionDst))
				++canonicalized;
		}
		return canonicalized;
	}

#if defined(ENABLE_4GLORY_PLUGIN)
	namespace
	{
		struct TelemetryRingEntry
		{
			int32_t frame = -1;
			smash4_online::ReplayFighterTelemetryFrame data{};
		};

		std::mutex g_telemetryRingMtx;
		std::array<TelemetryRingEntry, 64> g_telemetryRing{};

		inline bool ReadGuestBe32Safe(uint32_t va, uint32_t& out) noexcept
		{
			uint8_t b[4]{};
			if (!ReadGuestMemSafeForDigest(va, 4u, b))
				return false;
			out = (static_cast<uint32_t>(b[0]) << 24) |
			      (static_cast<uint32_t>(b[1]) << 16) |
			      (static_cast<uint32_t>(b[2]) << 8) |
			      static_cast<uint32_t>(b[3]);
			return true;
		}

		inline bool ReadGuestBeF32Safe(uint32_t va, float& out) noexcept
		{
			uint32_t bits = 0u;
			if (!ReadGuestBe32Safe(va, bits))
				return false;
			float v = 0.0f;
			std::memcpy(&v, &bits, sizeof(v));
			out = std::isfinite(v) ? v : 0.0f;
			return true;
		}

		inline bool IsValidGuestMem2Ptr(uint32_t va) noexcept
		{
			return va >= wiiunet::smash4::kMem2ValidStart &&
			       va < wiiunet::smash4::kMem2ValidEnd &&
			       (va & 3u) == 0u;
		}

		// Strictly read-only USA v304 cross_f.rpx FighterManager -> Fighter telemetry probe.
		// Never mutates guest RAM, RNG, or rollback state.
		bool SampleFighterTelemetrySnapshot(int32_t simFrame,
		                                    smash4_online::ReplayFighterTelemetryFrame& out) noexcept
		{
			namespace gl = smash4_online::guest_layout;
			out = {};
			out.frame_index = simFrame;
			uint32_t fmPtr = 0u;
			if (!ReadGuestBe32Safe(gl::kAddrFighterManagerPtr, fmPtr) || !IsValidGuestMem2Ptr(fmPtr))
				return false;
			uint32_t rawSlots = 0u;
			if (!ReadGuestBe32Safe(fmPtr + gl::kFighterMgrSlotCountOff, rawSlots))
				return false;
			const uint32_t slotCount = std::min<uint32_t>(rawSlots, 8u);
			if (slotCount == 0u)
				return false;

			std::array<uint32_t, 8> entryPtrs{};
			std::array<uint32_t, 8> accPtrs{};
			std::array<uint32_t, 8> slotObjectIds{};
			slotObjectIds.fill(gl::kBattleObjectIdInvalid);

			for (uint32_t s = 0u; s < slotCount; ++s)
			{
				uint32_t entry = 0u;
				if (!ReadGuestBe32Safe(fmPtr + gl::kFighterMgrEntriesOff + s * 4u, entry) ||
				    !IsValidGuestMem2Ptr(entry))
					continue;
				entryPtrs[s] = entry;
				uint32_t fighterPtr = 0u;
				uint32_t accPtr = 0u;
				if (ReadGuestBe32Safe(entry + gl::kFighterEntryFighterPtrOff, fighterPtr) &&
				    IsValidGuestMem2Ptr(fighterPtr) &&
				    ReadGuestBe32Safe(fighterPtr + gl::kFighterAccessorOff, accPtr) &&
				    IsValidGuestMem2Ptr(accPtr))
				{
					accPtrs[s] = accPtr;
					uint32_t objId = gl::kBattleObjectIdInvalid;
					if (ReadGuestBe32Safe(accPtr + gl::kAccBattleObjectIdOff, objId))
						slotObjectIds[s] = objId;
				}
			}

			auto findSlotByObjectId = [&](uint32_t objId, uint32_t selfSlot) noexcept -> uint8_t {
				if (objId == 0u || objId == gl::kBattleObjectIdInvalid)
					return smash4_online::kReplayNoSlot;
				for (uint32_t i = 0u; i < slotCount; ++i)
				{
					if (i != selfSlot && slotObjectIds[i] == objId)
						return static_cast<uint8_t>(i);
				}
				return smash4_online::kReplayNoSlot;
			};

			for (uint32_t s = 0u; s < slotCount; ++s)
			{
				auto& sl = out.slots[s];
				const uint32_t entry = entryPtrs[s];
				if (entry == 0u)
					continue;

				uint8_t entryState = 0u;
				if (!ReadGuestMemSafeForDigest(entry + gl::kFighterEntryStateOff, 1u, &entryState))
					continue;
				sl.entry_state = entryState;

				uint32_t rawStocks = 0u;
				if (ReadGuestBe32Safe(entry + gl::kFighterEntryStocksOff, rawStocks))
				{
					const int32_t st = static_cast<int32_t>(rawStocks);
					sl.stocks = static_cast<int8_t>(std::clamp<int32_t>(st, -1, 99));
				}

				uint8_t useAlt = 0u;
				(void)ReadGuestMemSafeForDigest(entry + gl::kFighterEntryUseAltDamageOff, 1u, &useAlt);
				const uint32_t dmgOff = (useAlt != 0u) ? gl::kFighterEntryDamageAltOff
				                                       : gl::kFighterEntryDamageMainOff;
				float dmg = 0.0f;
				if (ReadGuestBeF32Safe(entry + dmgOff, dmg))
					sl.damage = std::clamp(dmg, 0.0f, 999.9f);

				const uint32_t acc = accPtrs[s];
				if (acc == 0u || entryState == 0u || entryState == 7u)
					continue;

				uint32_t posture = 0u;
				if (ReadGuestBe32Safe(acc + gl::kAccPostureOff, posture) && IsValidGuestMem2Ptr(posture))
				{
					(void)ReadGuestBeF32Safe(posture + gl::kPosturePosXOff, sl.pos_x);
					(void)ReadGuestBeF32Safe(posture + gl::kPosturePosYOff, sl.pos_y);
					float lr = 0.0f;
					if (ReadGuestBeF32Safe(posture + gl::kPostureLrOff, lr) && lr > 0.0f)
						sl.flags |= smash4_online::kS4ftSlotFlagFacingRight;
				}

				uint32_t status = 0u;
				if (ReadGuestBe32Safe(acc + gl::kAccStatusOff, status) && IsValidGuestMem2Ptr(status))
				{
					uint32_t sk = 0u, psk = 0u, sit = 5u;
					if (ReadGuestBe32Safe(status + gl::kStatusKindOff, sk))
						sl.status_kind = static_cast<uint16_t>(sk & 0xFFFFu);
					if (ReadGuestBe32Safe(status + gl::kStatusPrevKindOff, psk))
						sl.prev_status_kind = static_cast<uint16_t>(psk & 0xFFFFu);
					if (ReadGuestBe32Safe(status + gl::kStatusSituationKindOff, sit))
						sl.situation_kind = static_cast<uint8_t>(std::min<uint32_t>(sit, 5u));
				}

				uint32_t motion = 0u;
				if (ReadGuestBe32Safe(acc + gl::kAccMotionOff, motion) && IsValidGuestMem2Ptr(motion))
				{
					(void)ReadGuestBe32Safe(motion + gl::kMotionKindOff, sl.motion_kind);
					(void)ReadGuestBeF32Safe(motion + gl::kMotionAnimFrameOff, sl.anim_frame);
				}

				uint32_t stopMod = 0u;
				if (ReadGuestBe32Safe(acc + gl::kAccStopOff, stopMod) && IsValidGuestMem2Ptr(stopMod))
				{
					uint32_t hitStopRaw = 0u;
					if (ReadGuestBe32Safe(stopMod + gl::kStopHitStopFrameOff, hitStopRaw))
					{
						const int32_t hs = static_cast<int32_t>(hitStopRaw);
						sl.hitstop_frames = static_cast<uint8_t>(std::clamp<int32_t>(hs, 0, 255));
					}
					uint8_t isHitStop = 0u, isDmgStop = 0u;
					if (ReadGuestMemSafeForDigest(stopMod + gl::kStopIsHitStopOff, 1u, &isHitStop) && isHitStop != 0u)
						sl.flags |= smash4_online::kS4ftSlotFlagHitStop;
					if (ReadGuestMemSafeForDigest(stopMod + gl::kStopIsDamageStopOff, 1u, &isDmgStop) && isDmgStop != 0u)
						sl.flags |= smash4_online::kS4ftSlotFlagDamageStop;
				}

				uint32_t dmgMod = 0u;
				if (ReadGuestBe32Safe(acc + gl::kAccDamageOff, dmgMod) && IsValidGuestMem2Ptr(dmgMod))
				{
					uint8_t attacker = smash4_online::kReplayNoSlot;
					uint32_t indirectId = gl::kBattleObjectIdInvalid;
					uint8_t indirectCat = 0xFFu;
					if (ReadGuestBe32Safe(dmgMod + gl::kDamageIndirectAttackerIdOff, indirectId) &&
					    ReadGuestMemSafeForDigest(dmgMod + gl::kDamageIndirectAttackerCategoryOff, 1u, &indirectCat) &&
					    indirectCat == gl::kBattleObjectCategoryFighter)
					{
						attacker = findSlotByObjectId(indirectId, s);
						if (attacker == smash4_online::kReplayNoSlot)
						{
							uint32_t indirectEntry = 0xFFFFFFFFu;
							if (ReadGuestBe32Safe(dmgMod + gl::kDamageIndirectAttackerEntryIdOff, indirectEntry) &&
							    indirectEntry < slotCount && indirectEntry != s)
							{
								attacker = static_cast<uint8_t>(indirectEntry);
							}
						}
					}
					if (attacker == smash4_online::kReplayNoSlot)
					{
						uint32_t lastId = gl::kBattleObjectIdInvalid;
						if (ReadGuestBe32Safe(dmgMod + gl::kDamageLastAttackerIdOff, lastId))
							attacker = findSlotByObjectId(lastId, s);
					}
					if (attacker == smash4_online::kReplayNoSlot)
					{
						uint32_t directId = gl::kBattleObjectIdInvalid;
						if (ReadGuestBe32Safe(dmgMod + gl::kDamageDirectAttackerIdOff, directId))
							attacker = findSlotByObjectId(directId, s);
					}
					sl.last_attacker_slot = attacker;
				}
			}
			return true;
		}
	} // namespace

	namespace Detail
	{
		void ClearFighterTelemetryRing() noexcept
		{
			std::lock_guard lk(g_telemetryRingMtx);
			for (auto& e : g_telemetryRing)
				e.frame = -1;
		}

		bool LookupFighterTelemetryForFrame(int32_t simFrame,
		                                    smash4_online::ReplayFighterTelemetryFrame& out)
		{
			if (simFrame < 0)
				return false;
			std::lock_guard lk(g_telemetryRingMtx);
			const auto& slot = g_telemetryRing[static_cast<uint32_t>(simFrame) & 63u];
			if (slot.frame != simFrame)
				return false;
			out = slot.data;
			return true;
		}
	} // namespace Detail
#endif

	uint32_t ComputeGameplayChecksum(int32_t simFrame)
	{
		std::string desc;
		const uint32_t chk = SnapshotGameplayState(desc);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (simFrame >= 0 && IsForGloryMode() && !Rollback::IsReplayPlaybackActive())
		{
			smash4_online::ReplayFighterTelemetryFrame tf{};
			if (SampleFighterTelemetrySnapshot(simFrame, tf))
			{
				std::lock_guard lk(g_telemetryRingMtx);
				auto& slot = g_telemetryRing[static_cast<uint32_t>(simFrame) & 63u];
				slot.frame = simFrame;
				slot.data = tf;
			}
		}
		if (simFrame >= 0 && (simFrame % 30) == 0 && IsForGloryMode())
		{
			const auto xv2 = wiiunet::smash4::compute_crossplay_digest_v2(
				[](uint32_t va, size_t len, uint8_t* dst) noexcept -> bool {
					return ReadGuestMemSafeForDigest(va, len, dst);
				},
				0ull);
			Rollback::DesyncDigestV2Summary sum{};
			sum.frame = simFrame;
			sum.rngCrc = xv2.rng_crc;
			sum.globalCrc = xv2.global_crc;
			sum.fighterCrcs = xv2.fighters_crc;
			sum.f0Crc = xv2.fighters_crc[0];
			sum.f1Crc = xv2.fighters_crc[1];
			sum.fighterSubCrc16 = xv2.fighter_sub_crc16;
			sum.slotCount = std::clamp<uint8_t>(xv2.slot_count, 2u, 8u);
			sum.hasExtendedSlots = true;
			sum.hasSubFields = true;
			sum.valid = true;
			auto& cache = CrossplayDigestCache();
			std::lock_guard lk(cache.mtx);
			cache.ring[static_cast<size_t>((simFrame / 30) & 15)] = sum;
		}
#endif
		bool shouldLog = false;
		{
			std::lock_guard lk(g_gpTraceMtx);
			auto& slot = g_gpTraceRing[static_cast<uint32_t>(simFrame) & 63u];
			slot.frame = simFrame;
			slot.checksum = chk;
			slot.desc = desc;
			if ((simFrame == 0 || simFrame == 60 || simFrame == 180 || simFrame == 240 || simFrame == 300) &&
			    simFrame > g_lastLoggedChkFrame)
			{
				g_lastLoggedChkFrame = simFrame;
				shouldLog = true;
			}
		}
		if (shouldLog)
			cemuLog_log(LogType::Force, "[Smash4GameplayChk] simFrame={} chk=0x{:08x} {}", simFrame, chk, desc);
		return chk;
	}

	std::string DescribeGameplayState()
	{
		std::string desc;
		(void)SnapshotGameplayState(desc);
		return desc;
	}

	std::string LookupGameplayChecksumTrace(int32_t simFrame)
	{
		std::lock_guard lk(g_gpTraceMtx);
		const auto& slot = g_gpTraceRing[static_cast<uint32_t>(simFrame) & 63u];
		if (slot.frame != simFrame)
			return "<missing>";
		char hdr[32];
		std::snprintf(hdr, sizeof(hdr), "chk=0x%08x ", slot.checksum);
		return std::string(hdr) + slot.desc;
	}

	bool IsActiveTagRumbleMutedForCurrentPad() noexcept
	{
		const uint32_t mask = g_activeTagRumbleMask.load(std::memory_order_acquire);
		if (mask == 0xFFFFFFFFu)
			return false;
		const bool onlineMode =
			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode();
		const bool inStageStrike = g_inOnlineStageStrike.load(std::memory_order_acquire);
		const State curState = g_state.load(std::memory_order_acquire);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
		uint8_t normKpadDev = static_cast<uint8_t>(kWAPDevURCC);
		(void)DetectActiveLocalNativeKpadPadType(&normKpadDev);
		return ShouldApplyLocalTagHostRumbleMute(
			onlineMode,
			inStageStrike,
			curState,
			inPractice,
			/*hasActiveTag=*/true,
			mask,
			activeSrc,
			normKpadDev);
	}


} // namespace Smash4Online
