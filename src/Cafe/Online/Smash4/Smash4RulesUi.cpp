#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"

namespace Smash4Online::Detail
{
	const char* StageChoiceToWire(uint8_t sc) noexcept
	{
		switch (sc % 5u)
		{
		case 0: return "loser-picks";
		case 1: return "loser-picks-list";
		case 2: return "strike";
		case 3: return "random";
		case 4: return "anyone-picks";
		default: return "loser-picks";
		}
	}

	uint8_t StageChoiceFromWire(const std::string& s) noexcept
	{
		if (s == "loser-picks-list" || s == "list") return 1u;
		if (s == "strike" || s == "stage-strike") return 2u;
		if (s == "random" || s == "random-legal") return 3u;
		if (s == "anyone-picks" || s == "anyone") return 4u;
		return 0u;
	}

	std::vector<std::vector<uint8_t>> ValidStrikePatternsForCount(size_t starterCount)
	{
		switch (starterCount)
		{
		case 0:
		case 1: return { {} };
		case 2: return { { 1 } };
		case 3: return { { 1, 1 } };
		case 4: return { { 1, 1, 1 }, { 1, 2 } };
		case 5: return { { 1, 2, 1 }, { 1, 1, 1, 1 } };
		case 6: return { { 1, 2, 2 }, { 2, 2, 1 } };
		case 7: return { { 1, 2, 2, 1 }, { 1, 2, 1, 2 }, { 2, 2, 2 } };
		case 8: return { { 1, 2, 2, 2 }, { 2, 2, 2, 1 } };
		case 9: return { { 1, 2, 2, 2, 1 } };
		default:
		{
			std::vector<uint8_t> p;
			size_t rem = starterCount - 1;
			if (rem > 0) { p.push_back(1); --rem; }
			while (rem >= 2) { p.push_back(2); rem -= 2; }
			if (rem > 0) p.push_back(static_cast<uint8_t>(rem));
			return { p };
		}
		}
	}

	void EnsureValidStrikesForStarters(RoomRulesConfig& cfg)
	{
		const auto patterns = ValidStrikePatternsForCount(cfg.starters.size());
		for (const auto& p : patterns)
		{
			if (p == cfg.strikes)
				return;
		}
		cfg.strikes = patterns.front();
	}

	std::string ComputeRoomRulesSignature(const BrawlOnlineCore::RoomSnapshot& room)
	{
		std::string s;
		s.reserve(192);
		s += std::to_string(room.rules.valid ? 1 : 0) + ":" +
		     std::to_string(room.rules.style) + ":" +
		     std::to_string(room.rules.stocks) + ":" +
		     std::to_string(room.rules.timeMinutes) + ":" +
		     std::to_string(room.rules.damageRatio) + ":" +
		     std::to_string(room.rules.teamAttack ? 1 : 0) + ":" +
		     std::to_string(room.rules.pauseNormal ? 1 : 0) + ":" +
		     std::to_string(room.rules.itemFrequency) + ":" +
		     std::to_string(room.rules.hazards ? 1 : 0) + ":" +
		     std::to_string(room.rules.scoreDisplay ? 1 : 0) + ":" +
		     std::to_string(room.rules.damageGauge ? 1 : 0) + ":" +
		     std::to_string(room.rules.stockControl ? 1 : 0) + ":" +
		     std::to_string(room.rules.customFighters ? 1 : 0) + ":" +
		     std::to_string(room.rules.handicap ? 1 : 0) + ":" +
		     std::to_string(room.rules.handicapMaxPercent) + ":" +
		     std::to_string(room.rules.hasExplicitHandicap ? 1 : 0) + ":" +
		     std::to_string(room.rules.hasCustomMiiSizeOverride ? 1 : 0) + ":" +
		     std::to_string(room.rules.customMiiSize ? 1 : 0) + ":" +
		     std::to_string(room.rules.itemSwitchMask[0]) + "," +
		     std::to_string(room.rules.itemSwitchMask[1]) + "," +
		     std::to_string(room.rules.itemSwitchMask[2]) + "|";
		s += room.ruleset.code + ":" + std::to_string(NormalizeRoomBestOf(room.ruleset.bestOf)) + ":" +
		     room.ruleset.stageChoice + ":" + std::to_string(room.ruleset.bans) + ":" +
		     std::to_string(room.ruleset.dsr ? 1 : 0) + ":" +
		     std::to_string(room.ruleset.alternateStages ? 1 : 0) + "|";
		for (uint16_t id : room.ruleset.starters) s += std::to_string(id) + ",";
		s += "|";
		for (uint16_t id : room.ruleset.counterpicks) s += std::to_string(id) + ",";
		s += "|";
		for (uint8_t k : room.ruleset.strikes) s += std::to_string(k) + ",";
		s += "|";
		for (uint16_t id : room.ruleset.omegaStages) s += std::to_string(id) + ",";
		s += "|";
		for (const auto& grp : room.ruleset.linkedStages)
		{
			for (uint8_t id : grp) s += std::to_string(id) + ",";
			s += ";";
		}
		s += "|" + std::to_string(room.rotationPolicy) + ":" +
		     std::to_string(room.activeSeatCap) + ":" +
		     std::to_string(room.maxWinStreak) + "|" +
		     std::to_string(room.rules.showResults ? 1 : 0) + ":" +
		     std::to_string(room.rules.sdPenalty2 ? 1 : 0) + ":" +
		     std::to_string(room.rules.suddenDeathMode) + ":" +
		     std::to_string(room.rules.equipmentMode) + ":" +
		     std::to_string(room.rules.allowEquipStats ? 1 : 0) + ":" +
		     std::to_string(room.rules.equipStatCap) + ":" +
		     std::to_string(room.rules.globalEquipAttack) + "," +
		     std::to_string(room.rules.globalEquipDefense) + "," +
		     std::to_string(room.rules.globalEquipSpeed) + "," +
		     std::to_string(room.rules.globalEquipBonuses[0]) + "," +
		     std::to_string(room.rules.globalEquipBonuses[1]) + "," +
		     std::to_string(room.rules.globalEquipBonuses[2]) + "|" +
		     std::to_string(room.rules.specialSmashEnabled ? 1 : 0) + ":" +
		     std::to_string(room.rules.specialVital) + ":" +
		     std::to_string(room.rules.specialSize) + ":" +
		     std::to_string(room.rules.specialHead) + ":" +
		     std::to_string(room.rules.specialBody) + ":" +
		     std::to_string(room.rules.specialStatus) + ":" +
		     std::to_string(room.rules.specialWeight) + ":" +
		     std::to_string(room.rules.specialSpeed) + ":" +
		     std::to_string(room.rules.specialCamera) + ":" +
		     std::to_string(room.rules.specialStaminaHp);
		return s;
	}

	void RefreshSyncedRoomRulesSignatureSilently() noexcept
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (!rm.inRoom)
			return;
		const std::string syncedSig = ComputeRoomRulesSignature(rm);
		std::lock_guard lk(g_mtx);
		g_lastSyncedRulesSig = syncedSig;
		g_rulesSigInitialized = true;
	}

	void ResetRoomRulesOverridesLocked() noexcept
	{
		g_rulesSigInitialized = false;
		g_lastSyncedRulesSig.clear();
		g_receivedServerRoomRules = false;
		g_roomRules.hasHandicapPolicyOverride = false;
		g_roomRules.hasRulesetHandicapPolicy = false;
		g_roomRules.handicap = false;
		g_roomRules.handicapMaxPercent = 0u;
		g_roomRules.customFighters = false;
		g_roomRules.itemSwitchMask = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		g_roomRules.hasCustomMiiSizeOverride = false;
		g_roomRules.customMiiSize = false;
		g_roomRules.hasExplicitStageExtras = false;
		g_roomRules.omegaStages.clear();
		g_roomRules.linkedStages.clear();
		g_roomRules.casual = {};
	}

	void SyncGuestRulesFromRoomSnapshot(const BrawlOnlineCore::RoomSnapshot& room, bool allowToast)
	{
		bool mockActive = false;
		bool rulesSigInit = false;
		bool hasActiveMatch = false;
		bool charPickActive = false;
		std::string curRulesetCode;
		bool curHasExplicitStageExtras = false;
		{
			std::lock_guard lk(g_mtx);
			mockActive = g_mockRoomActive;
			rulesSigInit = g_rulesSigInitialized;
			hasActiveMatch = g_hasActiveHandover;
			charPickActive = g_charPickActive;
			curRulesetCode = g_roomRules.rulesetCode;
			curHasExplicitStageExtras = g_roomRules.hasExplicitStageExtras;
		}
		if (!room.inRoom || mockActive)
			return;
		if (!CanSyncGuestRulesFromRoomSnapshot(
				GetMatchLifecyclePhase(),
				hasActiveMatch,
				charPickActive,
				g_inOnlineStageStrike.load(std::memory_order_acquire)))
			return;
		const bool roomHasStageExtras =
			room.ruleset.hasExplicitStageExtras ||
			!room.ruleset.omegaStages.empty() ||
			!room.ruleset.linkedStages.empty();
		const bool hostInitialOrRulesetSync = room.isHost &&
			(!rulesSigInit ||
			 (!room.ruleset.code.empty() && room.ruleset.code != curRulesetCode) ||
			 (!curHasExplicitStageExtras && roomHasStageExtras));
		if (room.isHost && !hostInitialOrRulesetSync)
			return;
		const bool hasAnyRuleset = !room.ruleset.code.empty() || !room.ruleset.starters.empty() ||
		                           room.ruleset.bestOf > 0 || !room.ruleset.stageChoice.empty() ||
		                           roomHasStageExtras || room.rotationPolicy != 0u;
		if (!room.rules.valid && !hasAnyRuleset)
			return;
		const std::string sig = ComputeRoomRulesSignature(room);
		bool fireToast = false;
		bool rulesChanged = false;
		{
			std::lock_guard lk(g_mtx);
			if (room.rules.valid)
			{
				g_roomRules.style = room.rules.style;
				g_roomRules.stocks = room.rules.stocks;
				g_roomRules.timeMinutes = room.rules.timeMinutes;
				g_roomRules.damageRatio = room.rules.damageRatio;
				g_roomRules.teamAttack = room.rules.teamAttack;
				g_roomRules.pauseNormal = room.rules.pauseNormal;
				g_roomRules.itemFrequency = ClampRetailItemFrequency(room.rules.itemFrequency);
				g_roomRules.itemSwitchMask = room.rules.itemSwitchMask;
				g_roomRules.hazards = room.rules.hazards;
				g_roomRules.scoreDisplay = room.rules.scoreDisplay;
				g_roomRules.damageGauge = room.rules.damageGauge;
				g_roomRules.stockControl = room.rules.stockControl;
				g_roomRules.customFighters = room.rules.customFighters;
				g_roomRules.hasCustomMiiSizeOverride = room.rules.hasCustomMiiSizeOverride;
				g_roomRules.customMiiSize = room.rules.customMiiSize;
				g_roomRules.casual.show_results = room.rules.showResults;
				g_roomRules.casual.sd_penalty_2 = room.rules.sdPenalty2;
				g_roomRules.casual.sudden_death_mode = room.rules.suddenDeathMode;
				g_roomRules.casual.equipment_mode = room.rules.equipmentMode;
				g_roomRules.casual.allow_equip_stats = room.rules.allowEquipStats;
				g_roomRules.casual.equip_stat_cap = room.rules.equipStatCap;
				g_roomRules.casual.global_equipment.attack = room.rules.globalEquipAttack;
				g_roomRules.casual.global_equipment.defense = room.rules.globalEquipDefense;
				g_roomRules.casual.global_equipment.speed = room.rules.globalEquipSpeed;
				g_roomRules.casual.global_equipment.bonus_ids = room.rules.globalEquipBonuses;
				g_roomRules.casual.special_smash.enabled = room.rules.specialSmashEnabled;
				g_roomRules.casual.special_smash.vital = room.rules.specialVital;
				g_roomRules.casual.special_smash.size = room.rules.specialSize;
				g_roomRules.casual.special_smash.head = room.rules.specialHead;
				g_roomRules.casual.special_smash.body = room.rules.specialBody;
				g_roomRules.casual.special_smash.status = room.rules.specialStatus;
				g_roomRules.casual.special_smash.weight = room.rules.specialWeight;
				g_roomRules.casual.special_smash.speed = room.rules.specialSpeed;
				g_roomRules.casual.special_smash.camera = room.rules.specialCamera;
				g_roomRules.casual.special_smash.stamina_hp = room.rules.specialStaminaHp;
				g_roomRules.casual.canonicalize();
				g_roomRules.hasRulesetHandicapPolicy = room.rules.hasExplicitHandicap;
				ResolveGuestRoomHandicapSync(
					room.isHost,
					room.rules.hasExplicitHandicap,
					room.rules.handicap,
					room.rules.handicapMaxPercent,
					g_roomRules.hasHandicapPolicyOverride,
					g_roomRules.handicap,
					g_roomRules.handicapMaxPercent);
			}
			if (hasAnyRuleset)
			{
				g_roomRules.bestOf = NormalizeRoomBestOf(room.ruleset.bestOf);
				if (!room.ruleset.stageChoice.empty())
					g_roomRules.stageChoice = StageChoiceFromWire(room.ruleset.stageChoice);
				g_roomRules.bans = room.ruleset.bans;
				g_roomRules.dsr = room.ruleset.dsr;
				g_roomRules.alternateStages = room.ruleset.alternateStages;
				if (!room.ruleset.strikes.empty())
					g_roomRules.strikes = room.ruleset.strikes;
				if (!room.ruleset.starters.empty())
					g_roomRules.starters = room.ruleset.starters;
				if (!room.ruleset.counterpicks.empty() || !room.ruleset.starters.empty())
					g_roomRules.counterpicks = room.ruleset.counterpicks;
				if (roomHasStageExtras)
				{
					g_roomRules.omegaStages = room.ruleset.omegaStages;
					g_roomRules.linkedStages = room.ruleset.linkedStages;
					g_roomRules.hasExplicitStageExtras = true;
				}
				if (!room.ruleset.code.empty())
					g_roomRules.rulesetCode = room.ruleset.code;
				if (!room.ruleset.name.empty())
					g_roomRules.rulesetName = room.ruleset.name;
			}
			g_roomRules.rotationPolicy = room.rotationPolicy;
			g_roomRules.activeSeatCap = room.activeSeatCap;
			g_roomRules.maxWinStreak = room.maxWinStreak;
			if (!g_rulesSigInitialized || sig != g_lastSyncedRulesSig)
				rulesChanged = true;
			const bool prevReceivedServer = g_receivedServerRoomRules;
			if (room.rulesServerSeq > 0u)
				g_receivedServerRoomRules = true;
			if (ShouldFireGuestRulesChangedToastForServerSync(
			        room.isHost, g_onCssLive, g_cssUpdateFrame,
			        g_rulesSigInitialized, allowToast, prevReceivedServer, room.rulesServerSeq,
			        g_lastSyncedRulesSig, sig))
			{
				g_roomRulesToast = "Host changed the rules";
				g_roomRulesToastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				fireToast = true;
			}
			g_lastSyncedRulesSig = sig;
			g_rulesSigInitialized = true;
		}
		if (rulesChanged)
		{
			ApplyOnlineCssRulesAndAutoJoin(false);
			UpdateOnlineCssMsbtOverrides();
			g_cssNativeRulesDirty.store(true, std::memory_order_release);
		}
		if (fireToast)
			g_pendingCssSfx.store(1u, std::memory_order_release);
	}

	void RefreshAvailableRulesets()
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return;
		const auto list = BrawlOnlineCore::RoomGetRulesetList();
		const auto rm = GetEffectiveRoomSnapshot();
		std::lock_guard lk(g_mtx);
		g_availableRulesets = list;
		if (!rm.ruleset.code.empty())
		{
			for (int i = 0; i < static_cast<int>(g_availableRulesets.size()); ++i)
			{
				if (g_availableRulesets[i].code == rm.ruleset.code)
				{
					g_selectedRulesetIdx = i;
					break;
				}
			}
		}
		else if (!g_availableRulesets.empty())
		{
			g_selectedRulesetIdx = std::clamp(g_selectedRulesetIdx, 0, static_cast<int>(g_availableRulesets.size()) - 1);
		}
		else
		{
			g_selectedRulesetIdx = 0;
		}
	}

	void PushRoomRulesToWire(const RoomRulesConfig& cfg, bool pushStages, bool pushFormat)
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return;
		const auto rm = BrawlOnlineCore::GetRoomSnapshot();
		bool inRoomSession = false;
		bool mockActive = false;
		{
			std::lock_guard lk(g_mtx);
			inRoomSession = g_inRoomSessionMode;
			mockActive = g_mockRoomActive;
		}
		if (!ShouldPushRoomRulesToWire(inRoomSession, rm.inRoom, rm.isHost, mockActive))
			return;
		BrawlOnlineCore::RoomRulesSnapshot wr{};
		wr.valid = true;
		wr.style = cfg.style;
		wr.stocks = cfg.stocks;
		wr.timeMinutes = cfg.timeMinutes;
		wr.damageRatio = cfg.damageRatio;
		wr.teamAttack = cfg.teamAttack;
		wr.pauseNormal = cfg.pauseNormal;
		wr.itemFrequency = ClampRetailItemFrequency(cfg.itemFrequency);
		wr.itemSwitchMask = cfg.itemSwitchMask;
		wr.hazards = cfg.hazards;
		wr.scoreDisplay = cfg.scoreDisplay;
		wr.damageGauge = cfg.damageGauge;
		wr.stockControl = cfg.stockControl;
		wr.customFighters = cfg.customFighters;
		wr.handicap = cfg.handicap;
		wr.handicapMaxPercent = cfg.handicapMaxPercent;
		wr.hasExplicitHandicap = cfg.hasHandicapPolicyOverride || cfg.hasRulesetHandicapPolicy || cfg.handicap;
		wr.hasCustomMiiSizeOverride = cfg.hasCustomMiiSizeOverride;
		wr.customMiiSize = cfg.customMiiSize;
		smash4_online::RoomCasualRules cleanCasual = cfg.casual;
		cleanCasual.canonicalize();
		wr.showResults = cleanCasual.show_results;
		wr.sdPenalty2 = cleanCasual.sd_penalty_2;
		wr.suddenDeathMode = cleanCasual.sudden_death_mode;
		wr.equipmentMode = cleanCasual.equipment_mode;
		wr.allowEquipStats = cleanCasual.allow_equip_stats;
		wr.equipStatCap = cleanCasual.equip_stat_cap;
		wr.globalEquipAttack = cleanCasual.global_equipment.attack;
		wr.globalEquipDefense = cleanCasual.global_equipment.defense;
		wr.globalEquipSpeed = cleanCasual.global_equipment.speed;
		wr.globalEquipBonuses = cleanCasual.global_equipment.bonus_ids;
		wr.specialSmashEnabled = cleanCasual.special_smash.enabled;
		wr.specialVital = cleanCasual.special_smash.vital;
		wr.specialSize = cleanCasual.special_smash.size;
		wr.specialHead = cleanCasual.special_smash.head;
		wr.specialBody = cleanCasual.special_smash.body;
		wr.specialStatus = cleanCasual.special_smash.status;
		wr.specialWeight = cleanCasual.special_smash.weight;
		wr.specialSpeed = cleanCasual.special_smash.speed;
		wr.specialCamera = cleanCasual.special_smash.camera;
		wr.specialStaminaHp = cleanCasual.special_smash.stamina_hp;
		// Update stage list, format, and bestOf BEFORE RoomSetRules so the atomic SM4M RoomRules (0x28)
		// publish, S4RR broadcast, and any concurrent RoomSnapshot poll see ALL updated fields together.
		if (pushStages)
		{
			BrawlOnlineCore::RoomSetStages(cfg.starters, cfg.counterpicks, StageChoiceToWire(cfg.stageChoice));
			if (cfg.hasExplicitStageExtras || !cfg.omegaStages.empty() || !cfg.linkedStages.empty())
				BrawlOnlineCore::RoomSetStageExtras(cfg.omegaStages, cfg.linkedStages, true);
		}
		if (pushFormat)
		{
			RoomRulesConfig fixed = cfg;
			EnsureValidStrikesForStarters(fixed);
			BrawlOnlineCore::RoomSetFormat(StageChoiceToWire(fixed.stageChoice), fixed.strikes,
				fixed.bans, fixed.dsr, fixed.alternateStages);
		}
		BrawlOnlineCore::RoomSetBestOf(cfg.bestOf == 1u ? 0u : cfg.bestOf);
		BrawlOnlineCore::RoomSetRules(wr);
		const auto updatedRoom = BrawlOnlineCore::GetRoomSnapshot();
		if (updatedRoom.inRoom && updatedRoom.isHost)
		{
			const std::string updatedSig = ComputeRoomRulesSignature(updatedRoom);
			std::lock_guard lk(g_mtx);
			if (!updatedRoom.ruleset.code.empty() && g_roomRules.rulesetCode.empty())
				g_roomRules.rulesetCode = updatedRoom.ruleset.code;
			g_lastSyncedRulesSig = updatedSig;
			g_rulesSigInitialized = true;
		}
	}


	void WriteStageMask16(uint32_t baseVa, const std::vector<uint16_t>& ids) noexcept
	{
		if (!IsGuestWritable(baseVa, 16u))
			return;
		uint8_t* ptr = memory_getPointerFromVirtualOffset(baseVa);
		Rollback::EnsureWritable(ptr, 16u);
		std::memset(ptr, 0, 16u);
		for (uint16_t id : ids)
		{
			if (id >= 128u)
				continue;
			const uint32_t wordOff = (static_cast<uint32_t>(id) >> 5) * 4u;
			const uint32_t cur = ReadBE32(baseVa + wordOff);
			WriteBE32(baseVa + wordOff, cur | (1u << (id & 31u)));
		}
	}

	std::vector<uint16_t> ReadStageMask16(uint32_t baseVa)
	{
		std::vector<uint16_t> out;
		if (!memory_isAddressRangeAccessible(baseVa, 16u))
			return out;
		for (const auto& entry : GetStageCatalog())
		{
			const uint16_t id = entry.stageId;
			if (id >= 128u)
				continue;
			const uint32_t wordOff = (static_cast<uint32_t>(id) >> 5) * 4u;
			const uint32_t cur = ReadBE32(baseVa + wordOff);
			if (cur & (1u << (id & 31u)))
				out.push_back(id);
		}
		return out;
	}

	uint8_t RoomStageChoiceToNative(uint8_t sc) noexcept
	{
		switch (sc)
		{
		case 2:  return 2u; // StageStrike
		case 3:  return 1u; // Random
		case 4:  return 3u; // AnyonePicks
		default: return 0u; // LoserPicks (0 or 1)
		}
	}

	uint8_t NativeStageChoiceToRoom(uint8_t n) noexcept
	{
		switch (n)
		{
		case 1:  return 3u; // Random
		case 2:  return 2u; // StageStrike
		case 3:  return 4u; // AnyonePicks
		default: return 0u; // LoserPicks
		}
	}

	void WriteRoomRulesToAppState(const RoomRulesConfig& cfg) noexcept
	{
		// +0x03 is kRuleDataHandicapOff (0=Off, 1=Auto, 2=On/Custom = 4xM Input Buffer row).
		// Reflect the effective active handicap policy (including mod default inheritance) so
		// native Room Rules displays On when 4xM inherits {2, 30} and never overwrites Best-Of.
		const EffectiveHandicapPolicy effHc = GetActiveOnlineHandicapPolicy();
		const uint8_t handicapRow = (effHc.handicapMode == 2u && effHc.maxHandicapPct > 0u)
			? 2u
			: ((cfg.handicap || cfg.handicapMaxPercent > 0u) ? 2u : 0u);
		const uint8_t scRow = RoomStageChoiceToNative(cfg.stageChoice);
		const uint8_t customRow = cfg.customFighters ? 1u : 0u;
		for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
		{
			const uint32_t r = kVaAppState + off;
			WriteU8(r + 0x00u, static_cast<uint8_t>(cfg.style % 3u));
			WriteU8(r + 0x01u, cfg.timeMinutes);
			WriteU8(r + 0x02u, cfg.stocks);
			WriteU8(r + 0x03u, handicapRow);
			WriteU8(r + 0x04u, cfg.damageRatio);
			WriteU8(r + 0x05u, scRow); // Stage Choice: 0=LoserPicks, 1=Random, 2=StageStrike, 3=AnyonePicks
			WriteU8(r + 0x06u, customRow); // Native Custom Fighters row: 0=Off, 1=On (#393)
			WriteU8(r + 0x0Au, cfg.timeMinutes);
			WriteU8(r + 0x0Bu, cfg.teamAttack ? 1u : 0u);
			WriteU8(r + 0x0Cu, cfg.pauseNormal ? 1u : 0u);
			WriteU8(r + 0x0Du, cfg.scoreDisplay ? 1u : 0u);
			WriteU8(r + 0x0Fu, cfg.damageGauge ? 1u : 0u);
			WriteU8(r + 0x10u, cfg.casual.sd_penalty_2 ? 0xFEu : 0xFFu);
		}
		WriteU8(kVaAppState + 0xE4u, std::min<uint8_t>(cfg.itemFrequency, 3u));
		WriteStageMask16(kVaAppState + 0xF4u, cfg.starters);
		WriteStageMask16(kVaAppState + 0x104u, cfg.counterpicks);
	}

	void SetNativeRuleMsbtOverrides()
	{
		ClearMsbtOverride("MmelRule_2");
		ClearMsbtOverride("MmelRule_3");
		ClearMsbtOverride("MmelRule_36");
		ClearMsbtOverride("MmelChara_9");
		ClearMsbtOverride("MmelChara_10");
	}

	void ClearNativeRuleMsbtOverrides()
	{
	}

	void PrepareAndEnterNativeRules()
	{
		if (ForGloryOnline::Hygiene::ShouldClearRoomBarFocusForNativeRules(/*enteringNativeRules=*/true, /*exitingToCss=*/false))
			SetRoomBarFocus(false);
		RoomRulesConfig cfg{};
		{
			std::lock_guard lk(g_mtx);
			cfg = g_roomRules;
			g_onCssLive = false;
			g_cssSceneThis = 0u;
			g_nativeRuleModalEdits.Reset();
			ClearCssLumenWidgetCachesAndPickerLocked();
		}
		WriteRoomRulesToAppState(cfg);
		g_inNativeRuleFlow.store(true, std::memory_order_release);
		SetNativeRuleMsbtOverrides();
	}


	// ---- Native Smash 4 Rules, Stage Switch & Item Switch hooks (RuleSequenceScene) ----
	bool IsRoomModeActive() noexcept
	{
		std::lock_guard lk(g_mtx);
		return g_inRoomSessionMode && g_onlineCssSession;
	}

	PoyoBridge::GuestHookAction HookRuleGuestNoWrite(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleGuestBlockEdit(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleViewIsRowEditable(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Always unlock More Rules (page 0, row 9) and Random Stage Switch (page 1, row 8) in Online Room Rules,
		// even on fresh save files that haven't unlocked all single-player stages!
		if (IsRoomModeActive())
		{
			const uint32_t page = ctx.gpr[5];
			const uint32_t row = ctx.gpr[6];
			if ((page == 0u && row == 9u) || (page == 1u && row == 8u))
			{
				ctx.gpr[3] = 1u;
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleViewSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		PrepareAndEnterNativeRules();
		const uint32_t ruleThis = ctx.gpr[3];
		if (ruleThis >= 0x10000000u && memory_isAddressRangeAccessible(ruleThis + 0x142u, 2u))
		{
			WriteU8(ruleThis + 0x140u, 1u); // Unlock More Rules
			WriteU8(ruleThis + 0x141u, 1u); // Unlock Random Stage Switch
		}
		{
			std::lock_guard lk(g_mtx);
			g_currentScene = "RuleViewRuleScene";
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewRuleScene::onSetupLayout entered (More Rules + Stage Switch unlocked)");
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleViewExitScene(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t ruleThis = ctx.gpr[3];
		const uint32_t exitMode = (ruleThis >= 0x10000000u && memory_isAddressRangeAccessible(ruleThis + 0x138u, 4u))
			? ReadBE32(ruleThis + 0x138u) : 1u;
		const bool stayingInRuleSubmenu = (exitMode == 2u || exitMode == 3u);
		const auto rm = GetEffectiveRoomSnapshot();
		if (!rm.inRoom || rm.isHost)
		{
			RoomRulesConfig cfg{};
			uint8_t keepHandicapRow = 0u;
			uint8_t keepCustomRow = 0u;
			{
				std::lock_guard lk(g_mtx);
				cfg = g_roomRules;
				if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x11u))
				{
					const uint32_t r = kVaAppState + kAppRuleLiveOff;
					cfg.style = static_cast<uint8_t>(ReadU8(r + 0x00u) % 3u);
					cfg.timeMinutes = ForGloryOnline::Hygiene::ResolveTimeMinutesFromNativeRuleBytes(
						cfg.style, ReadU8(r + 0x01u), ReadU8(r + 0x0Au));
					cfg.stocks = std::clamp<uint8_t>(ReadU8(r + 0x02u), 1u, 99u);
					// Preserve +0x03 as Handicap / 4xM Input Buffer row (never overwrite Best-Of!).
					const uint8_t hcRow = ReadU8(r + 0x03u);
					ForGloryOnline::Hygiene::ResolveHandicapFromNativeRuleRow(
						hcRow, cfg.handicapMaxPercent, kMaxRoomCustomHandicapPct,
						cfg.handicap, cfg.handicapMaxPercent, keepHandicapRow);
					cfg.hasHandicapPolicyOverride = true;
					cfg.damageRatio = std::clamp<uint8_t>(ReadU8(r + 0x04u), 5u, 20u);
					cfg.stageChoice = NativeStageChoiceToRoom(ReadU8(r + 0x05u));
					cfg.teamAttack = (ReadU8(r + 0x0Bu) != 0u);
					cfg.pauseNormal = (ReadU8(r + 0x0Cu) != 0u);
					g_nativeRuleModalEdits.ResolveExitValues(
						ReadU8(r + 0x06u),
						ReadU8(r + 0x10u),
						ReadU8(r + 0x0Du),
						ReadU8(r + 0x0Fu),
						cfg.customFighters,
						cfg.casual.sd_penalty_2,
						cfg.scoreDisplay,
						cfg.damageGauge);
					keepCustomRow = cfg.customFighters ? 1u : 0u;
				}
				EnsureValidStrikesForStarters(cfg);
				g_roomRules = cfg;
				if (!stayingInRuleSubmenu)
					g_nativeRuleModalEdits.Reset();
				g_cssMsbtRefreshPending = true;
				g_cssNativeRulesDirty.store(true, std::memory_order_release);
			}
			// Mirror resolved timeMinutes back to both Time (+0x01) and Stock More Rules (+0x0A),
			// keep +0x03 (Handicap / 4xM Input Buffer), +0x06 (Custom Fighters), +0x0D (Score Display),
			// +0x0F (Damage Gauge), and +0x10 (SD Penalty) intact, and clear StageChoice (+0x05).
			for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
			{
				WriteU8(kVaAppState + off + 0x01u, cfg.timeMinutes);
				WriteU8(kVaAppState + off + 0x03u, keepHandicapRow);
				WriteU8(kVaAppState + off + 0x05u, 0u);
				WriteU8(kVaAppState + off + 0x06u, keepCustomRow);
				WriteU8(kVaAppState + off + 0x0Au, cfg.timeMinutes);
				WriteU8(kVaAppState + off + 0x0Du, cfg.scoreDisplay ? 1u : 0u);
				WriteU8(kVaAppState + off + 0x0Fu, cfg.damageGauge ? 1u : 0u);
				WriteU8(kVaAppState + off + 0x10u, cfg.casual.sd_penalty_2 ? 0xFEu : 0xFFu);
			}
			PushRoomRulesToWire(cfg, false, true);
		}
		else
		{
			uint8_t keepHandicapRow = 0u;
			uint8_t keepCustomRow = 0u;
			uint8_t keepTimeMinutes = 0u;
			{
				std::lock_guard lk(g_mtx);
				keepHandicapRow = (g_roomRules.handicap || g_roomRules.handicapMaxPercent > 0u) ? 2u : 0u;
				keepCustomRow = g_roomRules.customFighters ? 1u : 0u;
				keepTimeMinutes = g_roomRules.timeMinutes;
				g_cssMsbtRefreshPending = true;
			}
			for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
			{
				WriteU8(kVaAppState + off + 0x01u, keepTimeMinutes);
				WriteU8(kVaAppState + off + 0x03u, keepHandicapRow);
				WriteU8(kVaAppState + off + 0x05u, 0u);
				WriteU8(kVaAppState + off + 0x06u, keepCustomRow);
				WriteU8(kVaAppState + off + 0x0Au, keepTimeMinutes);
			}
		}
		if (!stayingInRuleSubmenu)
		{
			if (ForGloryOnline::Hygiene::ShouldClearRoomBarFocusForNativeRules(/*enteringNativeRules=*/false, /*exitingToCss=*/true))
				SetRoomBarFocus(false);
			g_inNativeRuleFlow.store(false, std::memory_order_release);
			ClearNativeRuleMsbtOverrides();
			ApplyOnlineCssRulesAndAutoJoin(false);
			UpdateOnlineCssMsbtOverrides();
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewRuleScene::exit_scene synced room rules (isHost={}, exitMode={})",
			rm.isHost ? 1 : 0, exitMode);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleStageSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		g_inNativeRuleFlow.store(true, std::memory_order_release);
		std::vector<uint16_t> starters, counterpicks;
		{
			std::lock_guard lk(g_mtx);
			g_currentScene = "RuleViewStageSwitchScene";
			starters = g_roomRules.starters;
			counterpicks = g_roomRules.counterpicks;
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewStageSwitchScene::onSetupLayout entered ({} starters, {} counterpicks)",
			starters.size(), counterpicks.size());
		WriteStageMask16(kVaAppState + 0xF4u, starters);
		WriteStageMask16(kVaAppState + 0x104u, counterpicks);
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
			WriteU8(ctx.gpr[3] + 0x1DCu, 1u);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleStageSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		if (!rm.inRoom || rm.isHost)
		{
			auto starters = ReadStageMask16(kVaAppState + 0xF4u);
			auto counterpicks = ReadStageMask16(kVaAppState + 0x104u);
			if (starters.empty())
				starters.push_back(1u); // Battlefield fallback
			RoomRulesConfig cfg{};
			{
				std::lock_guard lk(g_mtx);
				g_roomRules.starters = std::move(starters);
				g_roomRules.counterpicks = std::move(counterpicks);
				EnsureValidStrikesForStarters(g_roomRules);
				cfg = g_roomRules;
			}
			PushRoomRulesToWire(cfg, true, true);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewStageSwitchScene::onExit synced ({} starters, {} counterpicks)",
				cfg.starters.size(), cfg.counterpicks.size());
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleItemSwitchSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		g_inNativeRuleFlow.store(true, std::memory_order_release);
		uint8_t itemFreq = 0u;
		std::array<uint32_t, 3> itemMask{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		{
			std::lock_guard lk(g_mtx);
			g_currentScene = "RuleViewItemSwitchScene";
			itemFreq = std::min<uint8_t>(g_roomRules.itemFrequency, 3u);
			itemMask = g_roomRules.itemSwitchMask;
		}
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewItemSwitchScene::onSetupLayout entered");
		WriteU8(kVaAppState + 0xE4u, itemFreq);
		WriteBE32(kVaAppState + 0xE8u, itemMask[0]);
		WriteBE32(kVaAppState + 0xECu, itemMask[1]);
		WriteBE32(kVaAppState + 0xF0u, itemMask[2]);
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
			WriteU8(ctx.gpr[3] + 0x1A8u, 1u);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookRuleItemSwitchExit(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!IsRoomModeActive())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		if (!rm.inRoom || rm.isHost)
		{
			const uint8_t itemFreq = std::min<uint8_t>(ReadU8(kVaAppState + 0xE4u), 3u);
			const std::array<uint32_t, 3> itemMask = {
				ReadBE32(kVaAppState + 0xE8u),
				ReadBE32(kVaAppState + 0xECu),
				ReadBE32(kVaAppState + 0xF0u),
			};
			RoomRulesConfig cfg{};
			{
				std::lock_guard lk(g_mtx);
				g_roomRules.itemFrequency = itemFreq;
				g_roomRules.itemSwitchMask = itemMask;
				cfg = g_roomRules;
			}
			PushRoomRulesToWire(cfg, false, false);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] RuleViewItemSwitchScene::onExit synced itemFreq={} mask={:08x}:{:08x}:{:08x}",
				static_cast<unsigned>(itemFreq), itemMask[0], itemMask[1], itemMask[2]);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	void SetRoomRulesTab(int tab)
	{
		std::lock_guard lk(g_mtx);
		g_roomRulesTab = (tab % 3 + 3) % 3;
		g_roomRulesCursor = 0;
	}

	void RequestOpenRoomCasualRulesModal() noexcept
	{
		bool canOpen = false;
		{
			std::lock_guard lk(g_mtx);
			canOpen = g_inRoomSessionMode && (g_currentScene == "RuleViewRuleScene");
		}
		if (canOpen)
			OpenCodePrompt(CodePromptKind::RoomRulesModal);
	}

	void SetRoomRulesCasualButtonHovered(bool hovered) noexcept
	{
		g_roomRulesCasualBtnHovered.store(hovered, std::memory_order_release);
	}

	void SetRoomRulesModalCursor(int row) noexcept
	{
		std::lock_guard lk(g_mtx);
		const int maxRows = (g_roomRulesTab == 0) ? 6 : 10;
		g_roomRulesCursor = std::clamp(row, 0, maxRows - 1);
	}

	void SetStageSwitchCursor(int idx)
	{
		const int count = static_cast<int>(GetStageCatalog().size());
		if (count <= 0)
			return;
		std::lock_guard lk(g_mtx);
		g_roomStageSwitchCursor = std::clamp(idx, 0, count - 1);
	}

	void ToggleStageSwitchEntry(uint16_t stageId)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		RoomRulesConfig cfg{};
		bool refused = false;
		{
			std::lock_guard lk(g_mtx);
			cfg = g_roomRules;
			auto stIt = std::find(cfg.starters.begin(), cfg.starters.end(), stageId);
			auto cpIt = std::find(cfg.counterpicks.begin(), cfg.counterpicks.end(), stageId);
			// Cycle: OFF -> ON (counterpick) -> STR (starter) -> OFF
			if (stIt != cfg.starters.end())
			{
				if (cfg.starters.size() <= 1u)
				{
					g_roomRulesToast = "At least 1 starter required";
					g_roomRulesToastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
					refused = true;
				}
				else
				{
					cfg.starters.erase(stIt);
				}
			}
			else if (cpIt != cfg.counterpicks.end())
			{
				cfg.counterpicks.erase(cpIt);
				cfg.starters.push_back(stageId);
			}
			else
			{
				cfg.counterpicks.push_back(stageId);
			}
			if (!refused)
			{
				EnsureValidStrikesForStarters(cfg);
				g_roomRules = cfg;
			}
		}
		if (refused)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		g_pendingCssSfx.store(1u, std::memory_order_release);
		PushRoomRulesToWire(cfg, true, true);
	}

	void SelectRulesetByIndex(int idx)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		std::string code;
		{
			std::lock_guard lk(g_mtx);
			if (g_availableRulesets.empty())
				return;
			const int n = static_cast<int>(g_availableRulesets.size());
			g_selectedRulesetIdx = (idx % n + n) % n;
			code = g_availableRulesets[g_selectedRulesetIdx].code;
		}
		g_pendingCssSfx.store(1u, std::memory_order_release);
		bool mockActive = false;
		{
			std::lock_guard lk(g_mtx);
			mockActive = g_mockRoomActive;
		}
		if (!mockActive && !code.empty() && BrawlOnlineCore::IsAvailable() && g_coreInited)
			(void)BrawlOnlineCore::RoomSetRuleset(code);
	}

	void TriggerRoomSetAction(bool resume)
	{
		bool mockActive = false;
		{
			std::lock_guard lk(g_mtx);
			mockActive = g_mockRoomActive;
		}
		if (!mockActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
			(void)BrawlOnlineCore::RoomSetAction(resume);
		g_pendingCssSfx.store(1u, std::memory_order_release);
	}

	void TriggerRoomBarButton(int idx)
	{
		const auto rm = GetEffectiveRoomSnapshot();
		if (idx == 0)
		{
			bool enterNative = false;
			{
				std::lock_guard lk(g_mtx);
				enterNative = g_inRoomSessionMode && g_onCssLive && g_onlineCssSession;
			}
			if (enterNative)
			{
				if (ForGloryOnline::Hygiene::ShouldClearRoomBarFocusForNativeRules(/*enteringNativeRules=*/true, /*exitingToCss=*/false))
					SetRoomBarFocus(false);
				g_pendingOpenNativeRules.store(true, std::memory_order_release);
			}
			g_pendingCssSfx.store(1u, std::memory_order_release);
		}
		else if (idx == 1)
		{
			if ((!rm.inRoom || rm.isHost) && rm.roomStatus == 0)
			{
				RoomCycleTeamsMode();
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
		else if (idx == 2)
		{
			if (!rm.inRoom || rm.isHost)
			{
				RoomCycleVisibility();
				g_pendingCssSfx.store(1u, std::memory_order_release);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
		else if (idx == 3)
		{
			const int ls = (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size())) ? rm.localSlot : 0;
			if (ls >= 0 && ls < static_cast<int>(rm.slots.size()))
			{
				const bool nextSitOut = !rm.slots[ls].sittingOut;
				if (!nextSitOut && ls >= 4 && rm.rotationPolicy == 0u)
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
				}
				else
				{
					RoomSetSitOut(ls, nextSitOut);
					g_pendingCssSfx.store(1u, std::memory_order_release);
				}
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
	}

	void SetRoomRules(const RoomRulesConfig& rules)
	{
		RoomRulesConfig fixed = rules;
		EnsureValidStrikesForStarters(fixed);
		{
			std::lock_guard lk(g_mtx);
			if (fixed.rulesetCode.empty() && !g_roomRules.rulesetCode.empty())
				fixed.rulesetCode = g_roomRules.rulesetCode;
			if (fixed.rulesetName.empty() && !g_roomRules.rulesetName.empty())
				fixed.rulesetName = g_roomRules.rulesetName;
			g_roomRules = fixed;
			g_rulesSigInitialized = true;
		}
		ApplyOnlineCssRulesAndAutoJoin(false);
		PushRoomRulesToWire(fixed, true, true);
	}

	void CycleRoomRuleRow(int row, int delta)
	{
		int tab = 0;
		RoomRulesConfig cfg{};
		{
			std::lock_guard lk(g_mtx);
			tab = g_roomRulesTab;
			cfg = g_roomRules;
		}
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && !rm.isHost)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return;
		}
		const int dir = (delta >= 0) ? 1 : -1;
		auto cycleBonusSlot = [&](uint8_t slotIdx) {
			if (slotIdx >= 3u)
				return;
			const auto& order = smash4_online::curated_equipment_bonus_order();
			if (order.empty())
				return;
			// curated_equipment_bonus_order() already has kEquipBonusNone (0xFF) at index 0.
			const size_t total = order.size();
			size_t curIdx = 0u;
			const uint8_t curId = cfg.casual.global_equipment.bonus_ids[slotIdx];
			for (size_t i = 0u; i < total; ++i)
			{
				if (order[i] == curId)
				{
					curIdx = i;
					break;
				}
			}
			for (size_t step = 0u; step < total; ++step)
			{
				curIdx = (curIdx + static_cast<size_t>((dir > 0) ? 1 : (total - 1u))) % total;
				const uint8_t cand = order[curIdx];
				bool dup = false;
				if (cand != smash4_online::kEquipBonusNone)
				{
					for (uint8_t j = 0u; j < 3u; ++j)
					{
						if (j != slotIdx && cfg.casual.global_equipment.bonus_ids[j] == cand)
						{
							dup = true;
							break;
						}
					}
				}
				if (!dup)
				{
					cfg.casual.global_equipment.bonus_ids[slotIdx] = cand;
					break;
				}
			}
			if (cfg.casual.equipment_mode != static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal) &&
			    cfg.casual.global_equipment.has_any_bonus())
			{
				cfg.casual.equipment_mode = static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal);
			}
		};

		bool editedCustomFighters = false;
		bool editedSdPenalty = false;
		bool editedScoreDisplay = false;
		bool editedDamageGauge = false;
		if (tab == 0) // CASUAL tab
		{
			if (row == 0) // Show Results Screen
				cfg.casual.show_results = !cfg.casual.show_results;
			else if (row == 1) // SD Penalty: -1 vs -2
			{
				cfg.casual.sd_penalty_2 = !cfg.casual.sd_penalty_2;
				editedSdPenalty = true;
			}
			else if (row == 2) // Sudden Death: 0=Competitive %, 1=Classic 300%, 2=Off
				cfg.casual.sudden_death_mode = static_cast<uint8_t>((static_cast<int>(cfg.casual.sudden_death_mode) + dir + 3) % 3);
			else if (row == 3) // Custom Fighters (Quick Toggle)
			{
				cfg.customFighters = !cfg.customFighters;
				editedCustomFighters = true;
			}
			else if (row == 4) // Score Display
			{
				cfg.scoreDisplay = !cfg.scoreDisplay;
				editedScoreDisplay = true;
			}
			else if (row == 5) // Damage Gauge
			{
				cfg.damageGauge = !cfg.damageGauge;
				editedDamageGauge = true;
			}
		}
		else if (tab == 1) // EQUIPMENT tab
		{
			if (row == 0) // Equipment Mode: 0=Off, 1=Player Custom, 2=Host Global
			{
				cfg.casual.equipment_mode = static_cast<uint8_t>((static_cast<int>(cfg.casual.equipment_mode) + dir + 3) % 3);
				if (cfg.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kOff))
				{
					cfg.casual.allow_equip_stats = false;
					cfg.casual.equip_stat_cap = 0u;
				}
				else if (cfg.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom))
				{
					cfg.casual.equip_stat_cap = cfg.casual.allow_equip_stats
						? (cfg.casual.equip_stat_cap > 0u ? cfg.casual.equip_stat_cap : smash4_online::kDefaultEnabledEquipStatCap)
						: 0u;
				}
			}
			else if (row == 1) // 1-Click Host Presets: None -> SLAJ -> SLHG -> Smooth Lander -> None
			{
				static constexpr smash4_online::HostEquipmentPresetKind kCycle[] = {
					smash4_online::HostEquipmentPresetKind::kNone,
					smash4_online::HostEquipmentPresetKind::kSlaj,
					smash4_online::HostEquipmentPresetKind::kSlhg,
					smash4_online::HostEquipmentPresetKind::kSmoothLander,
				};
				const auto curPreset = smash4_online::detect_host_equipment_preset(cfg.casual);
				int curIdx = 0;
				for (int i = 0; i < 4; ++i)
				{
					if (kCycle[i] == curPreset)
					{
						curIdx = i;
						break;
					}
				}
				const int nextIdx = (curIdx + dir + 4) % 4;
				smash4_online::apply_host_equipment_preset(cfg.casual, kCycle[nextIdx]);
			}
			else if (row == 2) // Allow Stat Changes: Off (default) / On
			{
				if (cfg.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kOff))
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					return;
				}
				cfg.casual.allow_equip_stats = !cfg.casual.allow_equip_stats;
				if (cfg.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom))
				{
					cfg.casual.equip_stat_cap = cfg.casual.allow_equip_stats
						? (cfg.casual.equip_stat_cap > 0u ? cfg.casual.equip_stat_cap : smash4_online::kDefaultEnabledEquipStatCap)
						: 0u;
				}
			}
			else if (row == 3) // Stat Limit (Each Player): locked unless Allow Stat Changes is On
			{
				if (cfg.casual.equipment_mode != static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom) ||
				    !cfg.casual.allow_equip_stats)
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					return;
				}
				static constexpr uint8_t kCaps[] = { 50u, 100u, 120u, 150u, 200u };
				int idx = 0;
				for (int i = 0; i < 5; ++i)
				{
					if (kCaps[i] == cfg.casual.equip_stat_cap)
					{
						idx = i;
						break;
					}
				}
				cfg.casual.equip_stat_cap = kCaps[(idx + dir + 5) % 5];
			}
			else if (row == 4) // Global Attack: locked unless Room-Wide + Allow Stat Changes is On
			{
				if (cfg.casual.equipment_mode != static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal) ||
				    !cfg.casual.allow_equip_stats)
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					return;
				}
				cfg.casual.global_equipment.attack = static_cast<int16_t>(
					std::clamp<int>(static_cast<int>(cfg.casual.global_equipment.attack) + dir * 10, -200, 200));
			}
			else if (row == 5) // Global Defense: locked unless Room-Wide + Allow Stat Changes is On
			{
				if (cfg.casual.equipment_mode != static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal) ||
				    !cfg.casual.allow_equip_stats)
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					return;
				}
				cfg.casual.global_equipment.defense = static_cast<int16_t>(
					std::clamp<int>(static_cast<int>(cfg.casual.global_equipment.defense) + dir * 10, -200, 200));
			}
			else if (row == 6) // Global Speed: locked unless Room-Wide + Allow Stat Changes is On
			{
				if (cfg.casual.equipment_mode != static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kHostGlobal) ||
				    !cfg.casual.allow_equip_stats)
				{
					g_pendingCssSfx.store(3u, std::memory_order_release);
					return;
				}
				cfg.casual.global_equipment.speed = static_cast<int16_t>(
					std::clamp<int>(static_cast<int>(cfg.casual.global_equipment.speed) + dir * 10, -200, 200));
			}
			else if (row >= 7 && row <= 9) // Global Bonus 1..3
			{
				cycleBonusSlot(static_cast<uint8_t>(row - 7));
			}
		}
		else if (tab == 2) // SPECIAL SMASH tab
		{
			auto& sp = cfg.casual.special_smash;
			if (row == 0) // Special Smash Enabled
			{
				sp.enabled = !sp.enabled;
				if (!sp.enabled)
					sp = smash4_online::SpecialSmashConfig{};
			}
			else if (row == 1) // Vital: 0=Normal, 1=300%, 2=Stamina
			{
				sp.vital = static_cast<uint8_t>((static_cast<int>(sp.vital) + dir + 3) % 3);
				if (sp.vital != 0u) sp.enabled = true;
			}
			else if (row == 2) // Stamina HP: 10..990 (step 10)
			{
				const int nextHp = std::clamp<int>(static_cast<int>(sp.stamina_hp) + dir * 10, 10, 990);
				sp.stamina_hp = static_cast<uint16_t>(nextHp);
				sp.vital = static_cast<uint8_t>(smash4_online::SpecialVital::kStamina);
				sp.enabled = true;
			}
			else if (row == 3) // Size: 0..2
			{
				sp.size = static_cast<uint8_t>((static_cast<int>(sp.size) + dir + 3) % 3);
				if (sp.size != 0u) sp.enabled = true;
			}
			else if (row == 4) // Head: 0..2
			{
				sp.head = static_cast<uint8_t>((static_cast<int>(sp.head) + dir + 3) % 3);
				if (sp.head != 0u) sp.enabled = true;
			}
			else if (row == 5) // Body: 0..6
			{
				sp.body = static_cast<uint8_t>((static_cast<int>(sp.body) + dir + 7) % 7);
				if (sp.body != 0u) sp.enabled = true;
			}
			else if (row == 6) // Status: 0..2
			{
				sp.status = static_cast<uint8_t>((static_cast<int>(sp.status) + dir + 3) % 3);
				if (sp.status != 0u) sp.enabled = true;
			}
			else if (row == 7) // Gravity / Weight: 0..2
			{
				sp.weight = static_cast<uint8_t>((static_cast<int>(sp.weight) + dir + 3) % 3);
				if (sp.weight != 0u) sp.enabled = true;
			}
			else if (row == 8) // Speed: 0..2
			{
				sp.speed = static_cast<uint8_t>((static_cast<int>(sp.speed) + dir + 3) % 3);
				if (sp.speed != 0u) sp.enabled = true;
			}
			else if (row == 9) // Camera: 0..2
			{
				sp.camera = static_cast<uint8_t>((static_cast<int>(sp.camera) + dir + 3) % 3);
				if (sp.camera != 0u) sp.enabled = true;
			}
			if (!sp.has_any_modifier() && row != 0)
				sp.enabled = false;
		}
		cfg.casual.canonicalize();
		const bool inNativeRules = g_inNativeRuleFlow.load(std::memory_order_acquire);
		const bool guestAppStateReadable = inNativeRules &&
			memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x11u);
		const uint8_t preCustomByte = guestAppStateReadable ? ReadU8(kVaAppState + kAppRuleLiveOff + 0x06u) : 0u;
		const uint8_t preScoreByte = guestAppStateReadable ? ReadU8(kVaAppState + kAppRuleLiveOff + 0x0Du) : 0u;
		const uint8_t preDamageByte = guestAppStateReadable ? ReadU8(kVaAppState + kAppRuleLiveOff + 0x0Fu) : 1u;
		const uint8_t preSdByte = guestAppStateReadable ? ReadU8(kVaAppState + kAppRuleLiveOff + 0x10u) : 0xFFu;
		{
			std::lock_guard lk(g_mtx);
			g_roomRules = cfg;
			if (inNativeRules)
			{
				if (editedCustomFighters)
					g_nativeRuleModalEdits.RecordCustomFightersEdit(preCustomByte);
				if (editedSdPenalty)
					g_nativeRuleModalEdits.RecordSdPenaltyEdit(preSdByte);
				if (editedScoreDisplay)
					g_nativeRuleModalEdits.RecordScoreDisplayEdit(preScoreByte);
				if (editedDamageGauge)
					g_nativeRuleModalEdits.RecordDamageGaugeEdit(preDamageByte);
			}
		}
		if (inNativeRules)
		{
			for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
			{
				WriteU8(kVaAppState + off + 0x06u, cfg.customFighters ? 1u : 0u);
				WriteU8(kVaAppState + off + 0x0Du, cfg.scoreDisplay ? 1u : 0u);
				WriteU8(kVaAppState + off + 0x0Fu, cfg.damageGauge ? 1u : 0u);
				WriteU8(kVaAppState + off + 0x10u, cfg.casual.sd_penalty_2 ? 0xFEu : 0xFFu);
			}
		}
		ApplyOnlineCssRulesAndAutoJoin(false);
		g_pendingCssSfx.store(1u, std::memory_order_release);
		PushRoomRulesToWire(cfg, false, false);
	}


	void SetRoomBarFocus(bool focused, int idx)
	{
		std::lock_guard lk(g_mtx);
		if (!focused && g_roomBarFocused)
			ArmModalCloseDrainAllChannels();
		g_roomBarFocused = focused;
		if (focused)
			g_roomBarFocusIdx = std::clamp(idx, 0, 7);
		g_roomKickHoldFrames = 0;
		g_roomKickHoldSlot = -1;
		g_modalCrossSourceDeduper.Reset();
		BumpFilterSnapEpoch();
	}


} // namespace Smash4Online
