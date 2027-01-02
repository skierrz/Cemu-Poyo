#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/Online/Smash4/Smash4Replay.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/OS/libs/padscore/padscore.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "smash4_online/nametag_filter.h"
#endif

namespace Smash4Online::Detail
{
#if defined(ENABLE_4GLORY_PLUGIN)
	smash4_online::CssMiiSpecialsOverride SnapshotCssMiiSpecialsOverride() noexcept
	{
		std::lock_guard lk(g_mtx);
		return g_cssMiiSpecialsOverride;
	}

	bool EnsureFighterLoadoutsLoadedLocked() noexcept
	{
		return TryLoadFighterLoadoutsOnce(g_fighterLoadoutsLoaded, g_onlineDir, g_fighterLoadoutsStore);
	}

	bool IsActiveSmash4GameModded() noexcept
	{
		if (!IsForGloryMode())
			return false;
		const std::string slug = ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug();
		const std::string modName = ForGloryOnline::CoreBackend::GetActiveModName();
		return IsModdedSmash4Game(slug, modName);
	}

	void SaveFighterLoadoutsLocked() noexcept
	{
		if (g_onlineDir.empty())
			return;
		(void)smash4_online::save_fighter_loadouts_file(
			std::filesystem::path(g_onlineDir), g_fighterLoadoutsStore);
	}

	bool ReadLocalCssFighterLoadout(uint8_t fighterId,
	                                std::array<uint8_t, 4>& specialsOut,
	                                smash4_online::EquipmentLoadout& equipOut,
	                                bool* specialsAuthoritativeOut) noexcept
	{
		if (specialsAuthoritativeOut)
			*specialsAuthoritativeOut = false;
		std::lock_guard lk(g_mtx);
		EnsureFighterLoadoutsLoadedLocked();
		if (g_cssFighterLoadoutOverride.active && g_cssFighterLoadoutOverride.fighter_id == fighterId)
		{
			specialsOut = g_cssFighterLoadoutOverride.specials;
			equipOut = g_cssFighterLoadoutOverride.equipment;
			if (specialsAuthoritativeOut)
				*specialsAuthoritativeOut = g_cssFighterLoadoutOverride.specials_authoritative;
			return true;
		}
		if (const auto* entry = smash4_online::find_fighter_loadouts_entry(g_fighterLoadoutsStore, fighterId))
		{
			specialsOut = entry->last_specials;
			equipOut = entry->last_equipment;
			if (specialsAuthoritativeOut)
				*specialsAuthoritativeOut =
					smash4_online::CssFighterLoadoutOverride::has_non_default_specials(entry->last_specials);
			return true;
		}
		specialsOut = { 0u, 0u, 0u, 0u };
		equipOut = {};
		return false;
	}
#else
	bool EnsureFighterLoadoutsLoadedLocked() noexcept { return false; }
	bool IsActiveSmash4GameModded() noexcept { return false; }
	void SaveFighterLoadoutsLocked() noexcept {}
	bool ReadLocalCssFighterLoadout(uint8_t, std::array<uint8_t, 4>& specialsOut,
	                                smash4_online::EquipmentLoadout& equipOut,
	                                bool* specialsAuthoritativeOut) noexcept
	{
		if (specialsAuthoritativeOut)
			*specialsAuthoritativeOut = false;
		specialsOut = { 0u, 0u, 0u, 0u };
		equipOut = {};
		return false;
	}
#endif

	void WriteCssMiiSpecialsToGuestSlot(uint32_t cssSlotIdx, const std::array<uint8_t, 4>& specials) noexcept
	{
		if (cssSlotIdx >= 8u || Rollback::IsSessionRunning() || Rollback::IsResimulating())
			return;
		const uint32_t va = kVaCssSelectionBlock + cssSlotIdx * kCssSlotStride + 0x18u + 0x0Cu;
		if (!IsGuestWritable(va, 4u))
			return;
		uint8_t* dst = reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(va));
		Rollback::EnsureWritable(dst, 4u);
		for (size_t i = 0u; i < 4u; ++i)
			dst[i] = (specials[i] <= 2u) ? specials[i] : 0u;
	}

	namespace
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		void EnsureMiiSpecialsPrefsLoaded() noexcept
		{
			std::string onlineDirCopy;
			{
				std::lock_guard lk(g_mtx);
				if (g_miiSpecialsPrefsLoaded)
					return;
				if (g_onlineDir.empty())
					return;
				g_miiSpecialsPrefsLoaded = true;
				onlineDirCopy = g_onlineDir;
			}
			smash4_online::MiiSpecialsPrefs loaded{};
			if (smash4_online::load_mii_specials_prefs_file(std::filesystem::path(onlineDirCopy), loaded))
			{
				std::lock_guard lk(g_mtx);
				g_miiSpecialsPrefs = std::move(loaded);
			}
		}

#if defined(ENABLE_4GLORY_PLUGIN)
		void SyncCssMiiSpecialsActiveFlagLocked() noexcept
		{
			const bool active =
				g_cssMiiSpecialsPicker.open ||
				g_cssMiiSpecialsPicker.handHoveredBadge ||
				!g_pendingCssMiiSpecialsEvents.empty();
			g_cssMiiSpecialsPickerOrQueueActive.store(active, std::memory_order_release);
		}

		bool ResolveCssMiiSpecialsHasTeamFlag(bool inRoomMode) noexcept
		{
			bool hasOptTeams = false;
			BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
			bool inTwosParty = false;
			BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
			{
				std::lock_guard lk(g_mtx);
				hasOptTeams = g_roomOptHasTeams;
				optTeams = g_roomOptTeamsMode;
				inTwosParty = g_inTwosPartyMode;
				searchMode = g_activeSearchMode;
			}
			BrawlOnlineCore::RoomTeamsMode activeTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
			if (inRoomMode)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode
					: (hasOptTeams ? optTeams : rm.teamsMode);
			}
			return CssHasTopLeftTeamFlag(inRoomMode, activeTeams, inTwosParty, searchMode);
		}
#endif

		void SyncCssMiiSpecialsStateOnCss(int localSlotIdx,
		                                  bool coinPlaced,
		                                  uint8_t liveFid,
		                                  uint32_t resolvedMiiSlot) noexcept
		{
			if (!coinPlaced)
			{
				std::lock_guard lk(g_mtx);
				CloseCssMiiSpecialsPickerIfOpenLocked();
				return;
			}
			// Sync All-Fighter Room Loadout Override (Custom Fighters / Equipment) when in a Room.
			const bool isModdedGame = IsActiveSmash4GameModded();
			bool isRoomAllFighterActive = false;
			bool needLoadoutGuestWrite = false;
			std::array<uint8_t, 4> loadoutWriteSpecials{ 0u, 0u, 0u, 0u };
			{
				std::lock_guard lk(g_mtx);
				const bool inRoom = g_inRoomSessionMode;
				const bool showAllFighter = inRoom &&
					smash4_online::CssFighterLoadoutOverride::is_editor_visible(
						true, g_roomRules.customFighters, g_roomRules.casual, liveFid, isModdedGame);
				if (showAllFighter)
				{
					isRoomAllFighterActive = true;
					EnsureFighterLoadoutsLoadedLocked();
					const uint8_t effStatCap = g_roomRules.casual.allow_equip_stats
						? g_roomRules.casual.equip_stat_cap
						: 0u;
					const bool prevFidChanged = (g_cssFighterLoadoutOverride.fighter_id != liveFid);
					const bool synced = g_cssFighterLoadoutOverride.sync_selection(
						true, liveFid, &g_fighterLoadoutsStore, effStatCap);
					const bool canSp = smash4_online::CssFighterLoadoutOverride::can_edit_specials(
						true, g_roomRules.customFighters, liveFid, isModdedGame);
					const bool hasEq = smash4_online::CssFighterLoadoutOverride::has_equipment_tab(
						true, g_roomRules.casual);
					// Ensure active_tab lands on an enabled tab.
					if (g_cssFighterLoadoutOverride.active_tab == smash4_online::CssLoadoutEditorTab::kSpecials && !canSp && hasEq)
					{
						g_cssFighterLoadoutOverride.active_tab = smash4_online::CssLoadoutEditorTab::kEquipment;
						if (effStatCap == 0u && g_cssFighterLoadoutOverride.focused_row < 3u)
							g_cssFighterLoadoutOverride.focused_row = 3u;
					}
					else if (g_cssFighterLoadoutOverride.active_tab == smash4_online::CssLoadoutEditorTab::kEquipment && !hasEq && canSp)
						g_cssFighterLoadoutOverride.active_tab = smash4_online::CssLoadoutEditorTab::kSpecials;
					else if (g_cssFighterLoadoutOverride.active_tab == smash4_online::CssLoadoutEditorTab::kEquipment &&
					         effStatCap == 0u && g_cssFighterLoadoutOverride.focused_row < 3u)
						g_cssFighterLoadoutOverride.focused_row = 3u;
					if (prevFidChanged)
					{
						g_cssMiiSpecialsPicker.Reset();
						g_pendingCssMiiSpecialsEvents.clear();
						SyncCssMiiSpecialsActiveFlagLocked();
					}
					if (!IsMiiUiFighter(liveFid) && canSp)
					{
						if (g_cssFighterLoadoutOverride.specials_authoritative)
						{
							if (synced || g_cssLoadoutGuestWritePending)
							{
								g_cssLoadoutGuestWritePending = false;
								needLoadoutGuestWrite = true;
								loadoutWriteSpecials = g_cssFighterLoadoutOverride.specials;
							}
						}
						else
						{
							g_cssLoadoutGuestWritePending = false;
							if (localSlotIdx >= 0 && localSlotIdx < 8)
							{
								const uint32_t spVa = kVaCssSelectionBlock +
									static_cast<uint32_t>(localSlotIdx) * kCssSlotStride + 0x18u + 0x0Cu;
								if (memory_isAddressRangeAccessible(spVa, 4u))
								{
									std::array<uint8_t, 4> liveSp{};
									for (size_t i = 0u; i < 4u; ++i)
										liveSp[i] = ReadU8(spVa + static_cast<uint32_t>(i));
									g_cssFighterLoadoutOverride.specials = smash4_online::clamp_mii_specials(liveSp);
								}
							}
						}
					}
				}
				else if (g_cssFighterLoadoutOverride.active)
				{
					g_cssFighterLoadoutOverride.clear();
					g_cssLoadoutGuestWritePending = false;
				}
			}
			if (needLoadoutGuestWrite && localSlotIdx >= 0 && localSlotIdx < 8)
				WriteCssMiiSpecialsToGuestSlot(static_cast<uint32_t>(localSlotIdx), loadoutWriteSpecials);

			if (!IsMiiUiFighter(liveFid))
			{
				if (!isRoomAllFighterActive)
				{
					std::lock_guard lk(g_mtx);
					if (g_cssMiiSpecialsOverride.active || g_cssMiiSpecialsOverride.fighter_id != 0xFFu ||
					    g_cssMiiSpecialsBaselineLoaded || g_cssMiiSpecialsPicker.open ||
					    g_cssMiiSpecialsPicker.handHoveredBadge || !g_pendingCssMiiSpecialsEvents.empty())
					{
						g_cssMiiSpecialsOverride.clear();
						g_cssMiiSpecialsActiveCreateIdHex.clear();
						g_cssMiiSpecialsActiveBaseline = { 0u, 0u, 0u, 0u };
						g_cssMiiSpecialsPicker.Reset();
						g_cssMiiSpecialsGuestWritePending = false;
						g_cssMiiSpecialsBaselineLoaded = false;
						g_pendingCssMiiSpecialsEvents.clear();
						SyncCssMiiSpecialsActiveFlagLocked();
					}
				}
				return;
			}
			if (localSlotIdx < 0 || localSlotIdx >= 8)
				return;

			EnsureMiiSpecialsPrefsLoaded();

			const uint32_t normSlot = (resolvedMiiSlot < smash4_online::kMiiFighterSlotCount)
				? resolvedMiiSlot
				: static_cast<uint32_t>(liveFid - 1u);

			bool selectionChanged = false;
			bool needBaselineLoad = false;
			bool needGuestWrite = false;
			std::array<uint8_t, 4> guestWriteSpecials{ 0u, 0u, 0u, 0u };
			{
				std::lock_guard lk(g_mtx);
				selectionChanged =
					(g_cssMiiSpecialsOverride.fighter_id != liveFid) ||
					(g_cssMiiSpecialsOverride.mii_save_slot != normSlot);
				if (selectionChanged || !g_cssMiiSpecialsBaselineLoaded)
				{
					needBaselineLoad = true;
				}
				else if (g_cssMiiSpecialsOverride.active)
				{
					guestWriteSpecials = smash4_online::clamp_mii_specials(g_cssMiiSpecialsOverride.specials);
					if (g_cssMiiSpecialsGuestWritePending)
					{
						g_cssMiiSpecialsGuestWritePending = false;
						needGuestWrite = true;
					}
					else
					{
						const uint32_t spVa = kVaCssSelectionBlock +
							static_cast<uint32_t>(localSlotIdx) * kCssSlotStride + 0x18u + 0x0Cu;
						if (memory_isAddressRangeAccessible(spVa, 4u))
						{
							for (size_t i = 0u; i < 4u; ++i)
							{
								if (ReadU8(spVa + static_cast<uint32_t>(i)) != guestWriteSpecials[i])
								{
									needGuestWrite = true;
									break;
								}
							}
						}
					}
				}
			}

			if (needBaselineLoad)
			{
				std::array<uint8_t, 4> baselineSpecials{ 0u, 0u, 0u, 0u };
				std::string createIdHex;
				(void)ForGloryOnline::Extensions::ReadSystemDataMiiBaseline(
					liveFid, normSlot, baselineSpecials, createIdHex);
				const uint8_t cls = smash4_online::mii_class_from_ui_fighter_id(liveFid);

				std::lock_guard lk(g_mtx);
				const bool stillSelectionChanged =
					(g_cssMiiSpecialsOverride.fighter_id != liveFid) ||
					(g_cssMiiSpecialsOverride.mii_save_slot != normSlot);
				std::array<uint8_t, 4> savedPref{ 0u, 0u, 0u, 0u };
				const bool hasPref = !createIdHex.empty() &&
					smash4_online::find_mii_specials_pref(
						g_miiSpecialsPrefs, cls, createIdHex, savedPref, normSlot, &baselineSpecials);
				const bool shouldApply = g_cssMiiSpecialsOverride.sync_selection(
					true, liveFid, normSlot, baselineSpecials, hasPref ? &savedPref : nullptr);
				g_cssMiiSpecialsActiveCreateIdHex = std::move(createIdHex);
				g_cssMiiSpecialsActiveBaseline = baselineSpecials;
				g_cssMiiSpecialsBaselineLoaded = true;
				if (selectionChanged || stillSelectionChanged)
				{
					g_cssMiiSpecialsPicker.Reset();
					g_pendingCssMiiSpecialsEvents.clear();
					SyncCssMiiSpecialsActiveFlagLocked();
				}
				g_cssMiiSpecialsGuestWritePending = false;
				if (shouldApply)
				{
					needGuestWrite = true;
					guestWriteSpecials = smash4_online::clamp_mii_specials(g_cssMiiSpecialsOverride.specials);
				}
			}

			if (needGuestWrite)
			{
				WriteCssMiiSpecialsToGuestSlot(static_cast<uint32_t>(localSlotIdx), guestWriteSpecials);
			}
		}

		void EnsureCssMiiSpecialsBaselineSynced(int localSlot, uint8_t localLiveFid) noexcept
		{
			uint32_t liveMiiSlot = kMiiSlotInvalid;
			const uint32_t slotVa = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride + 0x18u + 0x40u;
			if (memory_isAddressRangeAccessible(slotVa, 4u))
				liveMiiSlot = ReadBE32(slotVa);
			uint32_t remSlotSnap = kMiiSlotInvalid;
			{
				std::lock_guard lk(g_mtx);
				remSlotSnap = g_rememberedMiiSlot;
			}
			const uint32_t resolvedSlot = ResolveEffectiveLocalMiiSlot(liveMiiSlot, remSlotSnap);
			SyncCssMiiSpecialsStateOnCss(localSlot, true, localLiveFid, resolvedSlot);
		}

		void ApplyCssMiiSpecialsStepOutcome(int localSlot,
		                                    uint8_t localLiveFid,
		                                    const CssMiiSpecialsPickerStepResult& step) noexcept
		{
			switch (step.action)
			{
			case CssMiiSpecialsPickerAction::Open:
				g_pendingCssSfx.store(1u, std::memory_order_release);
				return;
			case CssMiiSpecialsPickerAction::Close:
				g_pendingCssSfx.store(step.closedByCancelB ? 2u : 1u, std::memory_order_release);
				return;
			case CssMiiSpecialsPickerAction::HoverEnter:
				g_pendingCssSfx.store(kPracticeCancelTickSeCode, std::memory_order_release);
				return;
			case CssMiiSpecialsPickerAction::MoveRow:
			{
				{
					std::lock_guard lk(g_mtx);
					g_cssMiiSpecialsOverride.focused_slot = static_cast<uint8_t>(step.rowIdx & 3u);
				}
				g_pendingCssSfx.store(kPracticeCancelTickSeCode, std::memory_order_release);
				return;
			}
			case CssMiiSpecialsPickerAction::CycleMove:
			{
				if (localSlot < 0 || localSlot >= 8 || step.cycleDelta == 0 ||
				    Rollback::IsSessionRunning() || Rollback::IsResimulating())
				{
					return;
				}
				EnsureCssMiiSpecialsBaselineSynced(localSlot, localLiveFid);
				bool mutated = false;
				std::array<uint8_t, 4> newSpecials{ 0u, 0u, 0u, 0u };
				std::string onlineDirCopy;
				smash4_online::MiiSpecialsPrefs prefsCopy{};
				bool shouldPersist = false;
				{
					std::lock_guard lk(g_mtx);
					mutated = g_cssMiiSpecialsOverride.cycle_slot(
						static_cast<uint8_t>(step.rowIdx & 3u), step.cycleDelta, true, false);
					if (mutated)
					{
						g_cssMiiSpecialsPicker.focusedRow = static_cast<uint8_t>(g_cssMiiSpecialsOverride.focused_slot & 3u);
						newSpecials = smash4_online::clamp_mii_specials(g_cssMiiSpecialsOverride.specials);
						g_cssMiiSpecialsGuestWritePending = true;
						const uint8_t cls = smash4_online::mii_class_from_ui_fighter_id(localLiveFid);
						if (!g_cssMiiSpecialsActiveCreateIdHex.empty() &&
						    smash4_online::upsert_mii_specials_pref(
						        g_miiSpecialsPrefs, cls, g_cssMiiSpecialsActiveCreateIdHex, newSpecials,
						        g_cssMiiSpecialsOverride.mii_save_slot, &g_cssMiiSpecialsActiveBaseline) &&
						    !g_onlineDir.empty())
						{
							onlineDirCopy = g_onlineDir;
							prefsCopy = g_miiSpecialsPrefs;
							shouldPersist = true;
						}
					}
				}
				if (mutated)
				{
					WriteCssMiiSpecialsToGuestSlot(static_cast<uint32_t>(localSlot), newSpecials);
					if (shouldPersist)
					{
						(void)smash4_online::save_mii_specials_prefs_file(
							std::filesystem::path(onlineDirCopy), prefsCopy);
					}
					g_pendingCssSfx.store(kPracticeCancelTickSeCode, std::memory_order_release);
				}
				return;
			}
			case CssMiiSpecialsPickerAction::None:
			default:
				return;
			}
		}

		void ApplyAllFighterLoadoutUiEvent(int localSlot,
		                                   uint8_t localLiveFid,
		                                   const PendingCssMiiSpecialsUiEvent& ev) noexcept
		{
			if (localSlot < 0 || localSlot >= 8 || Rollback::IsSessionRunning() || Rollback::IsResimulating())
				return;
			const bool isModdedGame = IsActiveSmash4GameModded();
			bool needGuestWrite = false;
			std::array<uint8_t, 4> guestSp{ 0u, 0u, 0u, 0u };
			bool needSave = false;
			int sfx = -1;
			{
				std::lock_guard lk(g_mtx);
				EnsureFighterLoadoutsLoadedLocked();
				auto& ov = g_cssFighterLoadoutOverride;
				const uint8_t statCap = g_roomRules.casual.allow_equip_stats
					? g_roomRules.casual.equip_stat_cap
					: 0u;
				if (!ov.active || ov.fighter_id != localLiveFid)
					(void)ov.sync_selection(true, localLiveFid, &g_fighterLoadoutsStore, statCap);
				const bool canSp = smash4_online::CssFighterLoadoutOverride::can_edit_specials(
					true, g_roomRules.customFighters, localLiveFid, isModdedGame);
				const bool hasEq = smash4_online::CssFighterLoadoutOverride::has_equipment_tab(
					true, g_roomRules.casual);
				const bool canEditEq =
					(g_roomRules.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom));
				const int delta = (ev.delta >= 0) ? 1 : -1;

				switch (ev.kind)
				{
				case CssMiiSpecialsUiEventKind::ToggleOpen:
					g_cssMiiSpecialsPicker.open = !g_cssMiiSpecialsPicker.open;
					SyncCssMiiSpecialsActiveFlagLocked();
					sfx = 1;
					break;
				case CssMiiSpecialsUiEventKind::Close:
					if (g_cssMiiSpecialsPicker.open)
					{
						g_cssMiiSpecialsPicker.open = false;
						SyncCssMiiSpecialsActiveFlagLocked();
						sfx = 2;
					}
					break;
				case CssMiiSpecialsUiEventKind::HoverTick:
					sfx = static_cast<int>(kPracticeCancelTickSeCode);
					break;
				case CssMiiSpecialsUiEventKind::SelectTab:
				{
					const uint8_t tab = static_cast<uint8_t>(ev.rowIdx % 3u);
					if ((tab == 0u && canSp) || (tab == 1u && hasEq) || tab == 2u)
					{
						ov.active_tab = static_cast<smash4_online::CssLoadoutEditorTab>(tab);
						ov.focused_row = (tab == 1u && canEditEq && statCap == 0u) ? 3u : 0u;
						sfx = static_cast<int>(kPracticeCancelTickSeCode);
					}
					break;
				}
				case CssMiiSpecialsUiEventKind::SelectRow:
					ov.focused_row = ev.rowIdx;
					sfx = static_cast<int>(kPracticeCancelTickSeCode);
					break;
				case CssMiiSpecialsUiEventKind::CycleRow:
					if (ov.cycle_special(static_cast<uint8_t>(ev.rowIdx & 3u), delta, true, false, canSp))
					{
						guestSp = ov.specials;
						needGuestWrite = true;
						if (IsMiiUiFighter(localLiveFid))
							g_cssMiiSpecialsOverride.specials = ov.specials;
						smash4_online::remember_fighter_last_loadout(
							g_fighterLoadoutsStore, localLiveFid, ov.specials, ov.equipment);
						needSave = true;
						sfx = static_cast<int>(kPracticeCancelTickSeCode);
					}
					break;
				case CssMiiSpecialsUiEventKind::AdjustStat:
					if (ov.adjust_stat(ev.rowIdx, delta * 10, statCap, true, false, canEditEq))
					{
						const auto* curEntry = smash4_online::find_fighter_loadouts_entry(g_fighterLoadoutsStore, localLiveFid);
						const std::array<uint8_t, 4> persistedSp = ov.specials_authoritative
							? ov.specials
							: (curEntry ? curEntry->last_specials : std::array<uint8_t, 4>{ 0u, 0u, 0u, 0u });
						smash4_online::remember_fighter_last_loadout(
							g_fighterLoadoutsStore, localLiveFid, persistedSp, ov.equipment);
						needSave = true;
						sfx = static_cast<int>(kPracticeCancelTickSeCode);
					}
					else if (!canEditEq || statCap == 0u)
					{
						sfx = 3;
					}
					break;
				case CssMiiSpecialsUiEventKind::CycleBonus:
					if (ov.cycle_bonus(ev.rowIdx, delta, true, false, canEditEq))
					{
						const auto* curEntry = smash4_online::find_fighter_loadouts_entry(g_fighterLoadoutsStore, localLiveFid);
						const std::array<uint8_t, 4> persistedSp = ov.specials_authoritative
							? ov.specials
							: (curEntry ? curEntry->last_specials : std::array<uint8_t, 4>{ 0u, 0u, 0u, 0u });
						smash4_online::remember_fighter_last_loadout(
							g_fighterLoadoutsStore, localLiveFid, persistedSp, ov.equipment);
						needSave = true;
						sfx = static_cast<int>(kPracticeCancelTickSeCode);
					}
					else if (!canEditEq)
					{
						sfx = 3;
					}
					break;
				case CssMiiSpecialsUiEventKind::SavePreset:
				{
					const auto* curEntry = smash4_online::find_fighter_loadouts_entry(g_fighterLoadoutsStore, localLiveFid);
					const std::array<uint8_t, 4> persistedSp = ov.specials_authoritative
						? ov.specials
						: (curEntry ? curEntry->last_specials : std::array<uint8_t, 4>{ 0u, 0u, 0u, 0u });
					smash4_online::FighterSavedLoadoutPreset p{};
					p.name = curEntry
						? PickNextUnusedLoadoutPresetName(curEntry->presets)
						: std::string("Set 1");
					p.specials = ov.specials;
					p.equipment = ov.equipment;
					if (smash4_online::upsert_fighter_saved_preset(g_fighterLoadoutsStore, localLiveFid, p))
					{
						smash4_online::remember_fighter_last_loadout(
							g_fighterLoadoutsStore, localLiveFid, persistedSp, ov.equipment, p.name);
						needSave = true;
						sfx = 1;
					}
					else
					{
						sfx = 3;
					}
					break;
				}
				case CssMiiSpecialsUiEventKind::LoadPreset:
				{
					const auto* curEntry = smash4_online::find_fighter_loadouts_entry(g_fighterLoadoutsStore, localLiveFid);
					if (curEntry && ev.rowIdx < curEntry->presets.size())
					{
						const auto preset = curEntry->presets[ev.rowIdx];
						if (ov.apply_preset(preset, canSp, canEditEq, statCap, true, false))
						{
							if (canSp)
							{
								guestSp = ov.specials;
								needGuestWrite = true;
								if (IsMiiUiFighter(localLiveFid))
									g_cssMiiSpecialsOverride.specials = ov.specials;
							}
							smash4_online::remember_fighter_last_loadout(
								g_fighterLoadoutsStore, localLiveFid, ov.specials, ov.equipment, preset.name);
							needSave = true;
							sfx = 1;
						}
					}
					break;
				}
				case CssMiiSpecialsUiEventKind::DeletePreset:
					if (smash4_online::delete_fighter_saved_preset(g_fighterLoadoutsStore, localLiveFid, ev.rowIdx))
					{
						needSave = true;
						sfx = 2;
					}
					break;
				case CssMiiSpecialsUiEventKind::ResetDefault:
					if (ov.reset_to_default(canSp, canEditEq, true, false))
					{
						if (canSp)
						{
							guestSp = ov.specials;
							needGuestWrite = true;
							if (IsMiiUiFighter(localLiveFid))
								g_cssMiiSpecialsOverride.specials = ov.specials;
						}
						smash4_online::remember_fighter_last_loadout(
							g_fighterLoadoutsStore, localLiveFid, ov.specials, ov.equipment);
						needSave = true;
						sfx = 1;
					}
					break;
				}
				if (needSave)
					SaveFighterLoadoutsLocked();
			}
			if (needGuestWrite)
				WriteCssMiiSpecialsToGuestSlot(static_cast<uint32_t>(localSlot), guestSp);
			if (sfx >= 0)
				g_pendingCssSfx.store(static_cast<uint32_t>(sfx), std::memory_order_release);
		}

		// Drains mouse/hover UI events enqueued by the Latte GPU render thread and updates
		// live CSS hand-cursor badge hover strictly on the 60 Hz PPC CSS thread (zero cross-thread
		// guest RAM reads/writes or GPU disk I/O).
		void DrainPendingCssMiiSpecialsEventsOnCss(int localSlotIdx,
		                                           bool inRoomMode,
		                                           bool localSittingOut,
		                                           uint8_t kind0,
		                                           bool coinPlaced,
		                                           uint8_t liveFid,
		                                           bool lockedNow,
		                                           bool roomLocalReadyNow,
		                                           bool passThroughSssNow) noexcept
		{
			std::vector<PendingCssMiiSpecialsUiEvent> pending;
			bool onOnlineCss = false;
			bool cssSceneVisible = false;
			bool effectiveLocked = false;
			bool roomBarFocused = false;
			bool useAllFighterEditor = false;
			CodePromptKind promptNow = CodePromptKind::None;
			const bool isModdedGame = IsActiveSmash4GameModded();
			const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
			{
				std::lock_guard lk(g_mtx);
				if (!g_pendingCssMiiSpecialsEvents.empty())
				{
					pending.swap(g_pendingCssMiiSpecialsEvents);
					SyncCssMiiSpecialsActiveFlagLocked();
				}
				const bool inRuleFlow = g_inNativeRuleFlow.load(std::memory_order_acquire);
				const bool inMelee = g_inMeleeScene.load(std::memory_order_acquire);
				onOnlineCss = !inRuleFlow &&
					CanRouteOnlineCssInput(curPhase, g_onlineCssSession, g_onCssLive, inMelee);
				cssSceneVisible = g_onlineCssSession && g_onCssLive && !inRuleFlow && !inMelee;
				effectiveLocked = lockedNow || roomLocalReadyNow || passThroughSssNow ||
					g_onlineCssLock || (MatchLifecyclePhaseToState(curPhase) == State::Searching) ||
					g_pairedCssLocalReady || g_charPickMyLocked;
				roomBarFocused = g_roomBarFocused;
				promptNow = g_codePrompt;
				useAllFighterEditor = inRoomMode &&
					smash4_online::CssFighterLoadoutOverride::is_editor_visible(
						true, g_roomRules.customFighters, g_roomRules.casual, liveFid, isModdedGame) &&
					(!IsMiiUiFighter(liveFid) || g_roomRules.casual.equipment_mode != 0u);
			}

			const bool canProcess = !roomBarFocused && CanProcessCssMiiSpecialsInput(
				onOnlineCss,
				cssSceneVisible,
				g_bootJoinCurtainActive.load(std::memory_order_acquire),
				effectiveLocked,
				localSittingOut,
				kind0,
				coinPlaced,
				useAllFighterEditor ? static_cast<uint8_t>(1u) : liveFid,
				promptNow,
				g_quickChatOpen.load(std::memory_order_acquire),
				HasActiveLocalCssSubWidget(),
				Rollback::IsSessionRunning(),
				Rollback::IsResimulating());

			if (!canProcess || localSlotIdx < 0 || localSlotIdx >= 8)
			{
				std::lock_guard lk(g_mtx);
				CloseCssMiiSpecialsPickerIfOpenLocked();
				return;
			}

			// Update live CSS hand-cursor hover state over the [Wrench 2122] badge.
			const bool hasTeamFlagTopLeft = ResolveCssMiiSpecialsHasTeamFlag(inRoomMode);
			const bool cursorOverBadge = IsLocalCssCursorOverMiiSpecialsBadge(
				localSlotIdx, inRoomMode, hasTeamFlagTopLeft);
			bool hoverEntered = false;
			{
				std::lock_guard lk(g_mtx);
				hoverEntered = g_cssMiiSpecialsPicker.UpdateHandHover(true, cursorOverBadge);
				SyncCssMiiSpecialsActiveFlagLocked();
			}
			if (hoverEntered)
				g_pendingCssSfx.store(kPracticeCancelTickSeCode, std::memory_order_release);

			for (const auto& ev : pending)
			{
				if (useAllFighterEditor)
				{
					ApplyAllFighterLoadoutUiEvent(localSlotIdx, liveFid, ev);
					continue;
				}
				CssMiiSpecialsPickerStepResult step{};
				{
					std::lock_guard lk(g_mtx);
					step = g_cssMiiSpecialsPicker.StepUiEvent(
						true, ev.kind, ev.rowIdx, static_cast<int>(ev.delta), g_cssMiiSpecialsOverride.focused_slot);
					SyncCssMiiSpecialsActiveFlagLocked();
				}
				ApplyCssMiiSpecialsStepOutcome(localSlotIdx, liveFid, step);
			}
		}
#endif
	} // namespace

	bool IsCssMiiSpecialsPickerOpenLocked() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		return g_cssMiiSpecialsPicker.open;
#else
		return false;
#endif
	}

	bool IsCssMiiSpecialsPickerOpen() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		std::lock_guard lk(g_mtx);
		return g_cssMiiSpecialsPicker.open;
#else
		return false;
#endif
	}

	void CloseCssMiiSpecialsPickerIfOpenLocked() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		(void)CloseCssMiiSpecialsPickerAndClearQueue(
			g_cssMiiSpecialsPicker, g_pendingCssMiiSpecialsEvents);
		g_cssMiiSpecialsPickerOrQueueActive.store(false, std::memory_order_release);
#endif
	}

	void CloseCssMiiSpecialsPickerIfOpen() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!g_cssMiiSpecialsPickerOrQueueActive.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(g_mtx);
		CloseCssMiiSpecialsPickerIfOpenLocked();
#endif
	}

	void ClearCssLumenWidgetCachesAndPickerLocked() noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		(void)ResetCssLumenWidgetCachesAndPickerState(
			g_btn08Widget,
			g_btn08LastRepurposedWidget,
			g_btn08LastRepurposedEpoch,
			g_btn08LastRepurposedLine2,
			g_panelNothingCtrWidgets,
			g_panelNothingCtrCount,
			g_panelWinWidgets,
			g_panelWinCount,
			g_panelLastWins,
			g_panelNametagObj,
			g_panelLumenDoc,
			g_panelTexts,
			g_cssBoundLumenTexts,
			g_panelLumenBindings,
			g_cssMiiSpecialsPicker,
			g_pendingCssMiiSpecialsEvents);
		g_cssMiiSpecialsPickerOrQueueActive.store(false, std::memory_order_release);
#else
		g_btn08Widget.store(0u, std::memory_order_release);
		g_btn08LastRepurposedWidget = 0u;
		g_btn08LastRepurposedEpoch = 0u;
		g_btn08LastRepurposedLine2.clear();
		g_panelNothingCtrWidgets.fill(0u);
		g_panelNothingCtrCount = 0u;
		g_panelWinWidgets.fill(0u);
		g_panelWinCount = 0u;
		g_panelLastWins.fill(0xFFFFu);
		g_panelNametagObj.fill(0u);
		g_panelLumenDoc = 0u;
		g_panelTexts.fill({});
		g_cssBoundLumenTexts.clear();
		g_panelLumenBindings.clear();
#endif
	}

	bool IsLocalCssCursorOverMiiSpecialsBadge(
		int localSlot,
		bool inRoomMode,
		bool hasTeamFlagTopLeft) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (localSlot < 0 || localSlot >= 8)
			return false;
		float handX = 0.0f;
		float handY = 0.0f;
		const int panelSlot = inRoomMode ? std::clamp(localSlot, 0, 3) : 0;
		return TryReadLocalCssCursorPos(handX, handY) &&
			HitTestCssMiiSpecialsBadgeByLumenCursor(
				inRoomMode, panelSlot, handX, handY, hasTeamFlagTopLeft);
#else
		(void)localSlot;
		(void)inRoomMode;
		(void)hasTeamFlagTopLeft;
		return false;
#endif
	}

	CssMiiSpecialsPickerStepResult HandleCssMiiSpecialsControllerInput(
		int localSlot,
		uint8_t localLiveFid,
		bool localCoinPlaced,
		bool canEdit,
		bool cursorOverBadge,
		uint32_t edgePress,
		uint32_t dirStep) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		CssMiiSpecialsPickerStepResult step{};
		const bool isModdedGame = IsActiveSmash4GameModded();
		bool useAllFighterEditor = false;
		{
			std::lock_guard lk(g_mtx);
			useAllFighterEditor = g_inRoomSessionMode &&
				smash4_online::CssFighterLoadoutOverride::is_editor_visible(
					true, g_roomRules.customFighters, g_roomRules.casual, localLiveFid, isModdedGame) &&
				(!IsMiiUiFighter(localLiveFid) || g_roomRules.casual.equipment_mode != 0u);
		}
		if (!canEdit || !localCoinPlaced || (!IsMiiUiFighter(localLiveFid) && !useAllFighterEditor) ||
		    localSlot < 0 || localSlot >= 8 ||
		    Rollback::IsSessionRunning() || Rollback::IsResimulating())
		{
			std::lock_guard lk(g_mtx);
			CloseCssMiiSpecialsPickerIfOpenLocked();
			return step;
		}

		if (useAllFighterEditor)
		{
			constexpr uint32_t kBtnA     = 0x8000u;
			constexpr uint32_t kBtnB     = 0x4000u;
			constexpr uint32_t kBtnY     = 0x1000u;
			constexpr uint32_t kBtnZR    = kCssMiiPickerBtnZR;
			constexpr uint32_t kBtnL     = 0x0020u;
			constexpr uint32_t kBtnR     = 0x0010u;
			constexpr uint32_t kBtnPlus  = 0x0008u;
			constexpr uint32_t kBtnUp    = kCssMiiPickerBtnUp;
			constexpr uint32_t kBtnDown  = kCssMiiPickerBtnDown;
			constexpr uint32_t kBtnLeft  = kCssMiiPickerBtnLeft;
			constexpr uint32_t kBtnRight = kCssMiiPickerBtnRight;

			bool wasOpen = false;
			{
				std::lock_guard lk(g_mtx);
				wasOpen = g_cssMiiSpecialsPicker.open;
			}
			if (!wasOpen)
			{
				const bool openByBadgeA = cursorOverBadge && ((edgePress & kBtnA) != 0u);
				const bool openByZr = ((edgePress & kBtnZR) != 0u);
				if (openByBadgeA || openByZr)
				{
					ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid,
						PendingCssMiiSpecialsUiEvent{ CssMiiSpecialsUiEventKind::ToggleOpen, 0u, 0 });
					step.consumedInput = true;
					step.action = CssMiiSpecialsPickerAction::Open;
				}
				return step;
			}

			step.consumedInput = true;
			if ((edgePress & (kBtnB | kBtnPlus | kBtnZR)) != 0u)
			{
				ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid,
					PendingCssMiiSpecialsUiEvent{ CssMiiSpecialsUiEventKind::Close, 0u, 0 });
				step.action = CssMiiSpecialsPickerAction::Close;
				step.closedByCancelB = ((edgePress & kBtnB) != 0u);
				step.armCloseReleaseDrain = true;
				return step;
			}
			if ((edgePress & (kBtnL | kBtnR)) != 0u)
			{
				uint8_t nextTab = 0u;
				{
					std::lock_guard lk(g_mtx);
					const bool canSp = smash4_online::CssFighterLoadoutOverride::can_edit_specials(
						true, g_roomRules.customFighters, localLiveFid, isModdedGame);
					const bool hasEq = smash4_online::CssFighterLoadoutOverride::has_equipment_tab(
						true, g_roomRules.casual);
					uint8_t cur = static_cast<uint8_t>(g_cssFighterLoadoutOverride.active_tab);
					const int d = (edgePress & kBtnR) ? 1 : 2;
					for (int tries = 0; tries < 3; ++tries)
					{
						cur = static_cast<uint8_t>((cur + d) % 3u);
						if ((cur == 0u && canSp) || (cur == 1u && hasEq) || cur == 2u)
						{
							nextTab = cur;
							break;
						}
					}
				}
				ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid,
					PendingCssMiiSpecialsUiEvent{ CssMiiSpecialsUiEventKind::SelectTab, nextTab, 0 });
				return step;
			}

			smash4_online::CssLoadoutEditorTab tabNow = smash4_online::CssLoadoutEditorTab::kSpecials;
			uint8_t curRow = 0u;
			uint8_t minRow = 0u;
			uint8_t maxRows = 4u;
			{
				std::lock_guard lk(g_mtx);
				tabNow = g_cssFighterLoadoutOverride.active_tab;
				if (tabNow == smash4_online::CssLoadoutEditorTab::kSpecials)
					maxRows = 4u;
				else if (tabNow == smash4_online::CssLoadoutEditorTab::kEquipment)
				{
					maxRows = 6u;
					const bool customNoStats =
						(g_roomRules.casual.equipment_mode == static_cast<uint8_t>(smash4_online::EquipmentPolicyMode::kPlayerCustom)) &&
						(!g_roomRules.casual.allow_equip_stats || g_roomRules.casual.equip_stat_cap == 0u);
					if (customNoStats)
						minRow = 3u;
				}
				else
				{
					const auto* entry = smash4_online::find_fighter_loadouts_entry(g_fighterLoadoutsStore, localLiveFid);
					maxRows = static_cast<uint8_t>(2u + (entry ? entry->presets.size() : 0u));
				}
				if (maxRows == 0u) maxRows = 1u;
				if (minRow >= maxRows) minRow = 0u;
				curRow = std::clamp<uint8_t>(g_cssFighterLoadoutOverride.focused_row, minRow, static_cast<uint8_t>(maxRows - 1u));
			}

			if ((dirStep & (kBtnUp | kBtnDown)) != 0u)
			{
				const uint8_t span = static_cast<uint8_t>(maxRows - minRow);
				const uint8_t rel = static_cast<uint8_t>(curRow - minRow);
				const uint8_t nextRow = static_cast<uint8_t>(minRow + ((dirStep & kBtnDown)
					? static_cast<uint8_t>((rel + 1u) % span)
					: static_cast<uint8_t>((rel + span - 1u) % span)));
				ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid,
					PendingCssMiiSpecialsUiEvent{ CssMiiSpecialsUiEventKind::SelectRow, nextRow, 0 });
				return step;
			}

			if (tabNow == smash4_online::CssLoadoutEditorTab::kSpecials)
			{
				if ((dirStep & kBtnLeft) != 0u)
					ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid, { CssMiiSpecialsUiEventKind::CycleRow, curRow, -1 });
				else if ((dirStep & kBtnRight) != 0u || (edgePress & kBtnA) != 0u)
					ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid, { CssMiiSpecialsUiEventKind::CycleRow, curRow, +1 });
			}
			else if (tabNow == smash4_online::CssLoadoutEditorTab::kEquipment)
			{
				const int8_t d = ((dirStep & kBtnLeft) != 0u) ? int8_t{ -1 } : (((dirStep & kBtnRight) != 0u || (edgePress & kBtnA) != 0u) ? int8_t{ +1 } : int8_t{ 0 });
				if (d != 0)
				{
					if (curRow < 3u)
						ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid, { CssMiiSpecialsUiEventKind::AdjustStat, curRow, d });
					else
						ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid, { CssMiiSpecialsUiEventKind::CycleBonus, static_cast<uint8_t>(curRow - 3u), d });
				}
			}
			else // Presets tab: row 0 = Save Current, row 1 = Reset Default, row 2.. = Saved presets
			{
				if ((edgePress & kBtnA) != 0u)
				{
					if (curRow == 0u)
						ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid, { CssMiiSpecialsUiEventKind::SavePreset, 0u, 0 });
					else if (curRow == 1u)
						ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid, { CssMiiSpecialsUiEventKind::ResetDefault, 0u, 0 });
					else
						ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid, { CssMiiSpecialsUiEventKind::LoadPreset, static_cast<uint8_t>(curRow - 2u), 0 });
				}
				else if ((edgePress & kBtnY) != 0u && curRow >= 2u)
				{
					ApplyAllFighterLoadoutUiEvent(localSlot, localLiveFid, { CssMiiSpecialsUiEventKind::DeletePreset, static_cast<uint8_t>(curRow - 2u), 0 });
				}
			}
			return step;
		}

		{
			std::lock_guard lk(g_mtx);
			step = g_cssMiiSpecialsPicker.StepController(
				true, cursorOverBadge, edgePress, dirStep, g_cssMiiSpecialsOverride.focused_slot);
			SyncCssMiiSpecialsActiveFlagLocked();
		}
		ApplyCssMiiSpecialsStepOutcome(localSlot, localLiveFid, step);
		return step;
#else
		(void)localSlot;
		(void)localLiveFid;
		(void)localCoinPlaced;
		(void)canEdit;
		(void)cursorOverBadge;
		(void)edgePress;
		(void)dirStep;
		return CssMiiSpecialsPickerStepResult{};
#endif
	}

	namespace
	{

		// Leaf-safe, deadlock-free sync of the live CSS slot nametag & keyconfig from appState + 0xB58 + slot*12 + 1.
		// Never reads or clears remembered state before CSS re-entry restore runs or while off-CSS / in Waiting Room.
		// Returns the active custom tag (e.g. "TAG1") when selected, or "" when "No Name" (idx >= 120) is active.
		std::string SyncLiveLocalCssNameTag(int slotIdx)
		{
			bool canReadGuest = false;
			std::string fallbackTag;
			{
				std::lock_guard lk(g_mtx);
				canReadGuest = g_onlineCssSession && CanPollLiveCssNameTagLocked();
				fallbackTag = g_rememberedNameTag;
			}
			if (!canReadGuest || slotIdx < 0 || slotIdx >= 8)
				return fallbackTag;
			uint8_t kcIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
			std::array<uint8_t, 60> liveKc{};
			std::string liveTag;
			if (!ReadLocalCssKeyConfigForSlot(slotIdx, kcIdx, liveKc, liveTag))
				return fallbackTag;
			if (kcIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
			{
				std::lock_guard lk(g_mtx);
				if (!g_onlineCssSession || !CanPollLiveCssNameTagLocked())
					return g_rememberedNameTag;
				if (g_hasCssSetNameTagIdxHook.load(std::memory_order_acquire))
					return g_rememberedNameTag;
				g_rememberedNameTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				g_rememberedNameTag.clear();
				g_hasRememberedKeyConfig = false;
				g_rememberedKeyConfig.fill(0);
				return {};
			}
			{
				std::lock_guard lk(g_mtx);
				if (!g_onlineCssSession || !CanPollLiveCssNameTagLocked())
					return g_rememberedNameTag;
				g_rememberedNameTagIdx = kcIdx;
				g_hasRememberedKeyConfig = true;
				g_rememberedKeyConfig = liveKc;
				g_rememberedNameTag = liveTag;
			}
			return liveTag;
		}
	} // namespace

	int RoomSlotToPanelIdx(const BrawlOnlineCore::RoomSnapshot&, int roomSlot) noexcept
	{
		return (roomSlot >= 0 && roomSlot < 4) ? roomSlot : -1;
	}

	int PanelIdxToRoomSlot(const BrawlOnlineCore::RoomSnapshot&, int panelIdx) noexcept
	{
		return (panelIdx >= 0 && panelIdx < 4) ? panelIdx : -1;
	}

	bool IsRoomSlotOpen(const BrawlOnlineCore::RoomSnapshot& rm, int rslot) noexcept
	{
		if (rslot < 0 || rslot >= static_cast<int>(rm.slots.size()))
			return false;
		const auto& sl = rm.slots[rslot];
		if (sl.occupied)
			return true;
		if (rm.maxPlayers >= 2u && rslot >= static_cast<int>(rm.maxPlayers))
			return false;
		return sl.open;
	}

	std::string BuildPanelDisplayName(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady)
	{
		const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
		if (rslot < 0 || rslot >= static_cast<int>(rm.slots.size()))
			return "CLOSED";
		const auto& sl = rm.slots[rslot];
		if (!sl.occupied)
			return IsRoomSlotOpen(rm, rslot) ? "OPEN" : "CLOSED";
		std::string baseName;
		if (rslot == rm.localSlot)
		{
			const std::string localTag = SyncLiveLocalCssNameTag(rslot);
			if (!localTag.empty())
				baseName = TruncateUtf8Codepoints(localTag, 10u);
		}
		if (baseName.empty() && !sl.name.empty())
			baseName = TruncateUtf8Codepoints(sl.name, 10u);
		else if (baseName.empty() && rslot == rm.localSlot)
		{
			const auto acc = (BrawlOnlineCore::IsAvailable() && g_coreInited) ? BrawlOnlineCore::GetAccountInfo() : BrawlOnlineCore::AccountInfo{};
			if (acc.loggedIn && !acc.displayName.empty())
				baseName = TruncateUtf8Codepoints(acc.displayName, 10u);
		}
		if (baseName.empty())
			baseName = "Player " + std::to_string(rslot + 1);
		if (sl.watching)
			return baseName + " (WATCHING)";
		if (sl.sittingOut)
		{
			if (rm.rotationPolicy != 0u)
			{
				const uint8_t qPos = FindRoomSlotBenchQueuePos(rm, rslot);
				if (qPos == 1u)
					return baseName + " (UP NEXT)";
				if (qPos > 1u)
					return baseName + " (#" + std::to_string(qPos) + ")";
			}
			return baseName + " (SIT OUT)";
		}
		const bool showStreak = (rm.rotationPolicy == 1u && rm.winStreakSlot == static_cast<uint8_t>(rslot) && rm.winStreakCount >= 2u);
		const std::string streakSuffix = showStreak ? (" " + std::to_string(rm.winStreakCount) + "W") : std::string{};
		const bool isRdy = (rslot == rm.localSlot) ? (localReady && !rm.joining) : sl.ready;
		if (isRdy)
			return baseName + streakSuffix + " [RDY]";
		if (sl.host)
			return baseName + streakSuffix + " \xE2\x98\x85";
		return baseName + streakSuffix;
	}

	std::string BuildPanelStatusText(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, bool localReady, bool localCoinPlaced)
	{
		const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
		if (rslot < 0 || rslot >= static_cast<int>(rm.slots.size()))
			return "CLOSED";
		const auto& sl = rm.slots[rslot];
		if (!sl.occupied)
			return IsRoomSlotOpen(rm, rslot) ? "OPEN" : "CLOSED";
		if (sl.watching)
			return "WATCHING";
		if (sl.sittingOut)
		{
			if (rm.rotationPolicy != 0u)
			{
				const uint8_t qPos = FindRoomSlotBenchQueuePos(rm, rslot);
				if (qPos == 1u)
					return "UP NEXT";
				if (qPos > 1u)
					return "QUEUE #" + std::to_string(qPos);
			}
			return "SIT OUT";
		}
		if (sl.inGame)
			return "BRAWLING...";
		if (rslot == rm.localSlot)
			return (localReady && !rm.joining) ? "READY" : (localCoinPlaced ? "CHOOSING..." : "PICK FIGHTER");
		return sl.ready ? "READY" : "CHOOSING...";
	}


	std::string BuildNonRoomPanelDisplayName(int panelIdx)
	{
		if (panelIdx == 0)
		{
			const std::string tag = SyncLiveLocalCssNameTag(0);
			if (!tag.empty())
				return TruncateUtf8Codepoints(tag, 10u);
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				if (acc.loggedIn && !acc.displayName.empty())
					return acc.displayName;
			}
			return "Player 1";
		}
		if (panelIdx == 1)
		{
			const bool rankedBlind = IsRankedOpponentNameMasked();
			std::lock_guard lk(g_mtx);
			const CssBo3TransitionDisplay pendingTransP2 = ResolveCssPendingTransitionDisplay(
				g_pendingReenterStageSelectAfterCss,
				g_pendingBo3NextGame,
				g_postStrikeCharPick.active,
				g_pairedRematchState == PairedRematchState::PendingCssEntry ||
					g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
			if (g_pairedRematchState == PairedRematchState::ActiveOnCss && !g_pairedOpponentName.empty())
				return g_pairedOpponentName;
			if (g_charPickActive && (!g_charPickPeerName.empty() || (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked && rankedBlind)))
			{
				const bool cpRanked = (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
				return ResolveMaskedRankedPeerName(cpRanked, rankedBlind, g_charPickPeerName, "Opponent");
			}
			if (pendingTransP2 != CssBo3TransitionDisplay::None)
			{
				const bool transRanked = (g_activeSearchMode == BrawlOnlineCore::SearchMode::Ranked) ||
					(g_postStrikeCharPick.active && g_postStrikeCharPick.handover.mode == BrawlOnlineCore::SearchMode::Ranked);
				const std::string& rawOpp = !g_pairedOpponentName.empty() ? g_pairedOpponentName
					: (!g_rankedOpponentName.empty() ? g_rankedOpponentName : g_charPickPeerName);
				return ResolveMaskedRankedPeerName(transRanked, rankedBlind, rawOpp, "Opponent");
			}
			if (g_onlineCssLock)
				return "Searching...";
			if (g_inTwosPartyMode)
				return "A: Enter Code";
			if (g_activeSearchMode == BrawlOnlineCore::SearchMode::Twos)
				return "2v2 Queue";
			if (g_directPeerConnected && !g_directOpponentName.empty())
				return g_directOpponentName;
			if (!g_rankedOpponentName.empty())
				return ResolveMaskedRankedPeerName(g_activeSearchMode == BrawlOnlineCore::SearchMode::Ranked, rankedBlind, g_rankedOpponentName, "Opponent");
			return "OPEN";
		}
		return {};
	}

	void EnsurePersistedPickLoaded(const std::string& uid)
	{
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			if (g_loadedPickAttempted && g_loadedPickUid == uid)
				return;
			g_loadedPickAttempted = true;
			g_loadedPickUid = uid;
			onlineDir = g_onlineDir;
		}
		if (onlineDir.empty())
			return;
		// Load cross-boot active/default tag selection (tag-selection.json / legacy last-tag.json).
		// On async login (""/"local" -> account uid), replace any pre-login boot-seeded tag with
		// the account's selection while never overriding an explicit user CSS selection.
		Smash4Persistence::SavedTagSelection tagSel{};
		const bool loadedTagSel = Smash4Persistence::LoadTagSelection(onlineDir, uid, tagSel);
		const std::string initialTag = loadedTagSel ? tagSel.EffectiveInitialTag() : std::string{};
		uint8_t clearAppDbcIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		{
			std::lock_guard lk(g_mtx);
			const auto action = ForGloryOnline::Hygiene::EvaluateAccountTagReloadDecision(
				g_testKeyConfigOverride,
				g_tagPersistenceSync.userExplicitlyPickedTagThisBoot,
				g_tagPersistenceSync.currentTagIsBootSeeded,
				g_rememberedNameTagIdx,
				g_rememberedNameTag.empty(),
				loadedTagSel,
				!initialTag.empty());
			if (action == ForGloryOnline::Hygiene::AccountTagReloadAction::SeedNewBootTag)
			{
				if (g_tagPersistenceSync.bootSeededAppDbcIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
					clearAppDbcIdx = g_tagPersistenceSync.bootSeededAppDbcIdx;
				g_rememberedNameTag = initialTag;
				g_rememberedNameTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				g_hasRememberedKeyConfig = false;
				g_rememberedKeyConfig.fill(0);
				g_tagPersistenceSync.bootInitialTag = initialTag;
				g_tagPersistenceSync.currentTagIsBootSeeded = true;
				g_tagPersistenceSync.bootSeedAppliedToAppDbc = false;
				g_tagPersistenceSync.bootSeededAppDbcIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				g_tagPersistenceSync.cloudSeedAppliedUid.clear();
				g_tagPersistenceSync.cloudSeedAppliedRevision = -1;
				if (!g_tagPersistenceSync.userExplicitlyPickedTagThisBoot)
					g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			}
			else if (action == ForGloryOnline::Hygiene::AccountTagReloadAction::ClearPreLoginBootSeed)
			{
				if (g_tagPersistenceSync.bootSeededAppDbcIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
					clearAppDbcIdx = g_tagPersistenceSync.bootSeededAppDbcIdx;
				g_rememberedNameTag.clear();
				g_rememberedNameTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				g_hasRememberedKeyConfig = false;
				g_rememberedKeyConfig.fill(0);
				g_tagPersistenceSync.bootInitialTag.reset();
				g_tagPersistenceSync.currentTagIsBootSeeded = false;
				g_tagPersistenceSync.bootSeedAppliedToAppDbc = false;
				g_tagPersistenceSync.bootSeededAppDbcIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				g_tagPersistenceSync.cloudSeedAppliedUid.clear();
				g_tagPersistenceSync.cloudSeedAppliedRevision = -1;
				g_activeTagRumbleMask.store(0xFFFFFFFFu, std::memory_order_release);
				if (!g_tagPersistenceSync.userExplicitlyPickedTagThisBoot)
					g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			}
		}
		if (clearAppDbcIdx < ForGloryOnline::Hygiene::kNoNameTagIdx &&
		    IsGuestWritable(kVaAppSecondarySlotTagTable, 4u) &&
		    ReadBE32(kVaAppSecondarySlotTagTable) == static_cast<uint32_t>(clearAppDbcIdx))
		{
			WriteBE32(kVaAppSecondarySlotTagTable, ForGloryOnline::Hygiene::kNoNameTagIdx);
		}
		// Online CSS never auto-prefills a remembered fighter on entry; keep direct code history only.
		if (!BrawlOnlineCore::IsAvailable())
		{
			auto codes = Smash4Persistence::LoadDirectCodes(onlineDir, uid);
			if (!codes.empty())
			{
				std::lock_guard lk(g_mtx);
				g_recentCodes = std::move(codes);
			}
		}
	}

	void QueueSaveActiveNameTag(const std::string& tagUtf8)
	{
		const bool allowOutsideLock = ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation(
			IsCliReplayModeEnabled(),
			Rollback::IsReplayPlaybackActive(),
			Smash4Spectate::IsEnabled(),
			Smash4Spectate::IsActiveMatchPlayback(),
			false);
		if (!allowOutsideLock)
			return;
		std::lock_guard lk(g_mtx);
		if (g_testKeyConfigOverride)
			return;
		g_tagPersistenceSync.queuedSaveTag = tagUtf8;
	}

	void FlushPendingSavedTag()
	{
		const bool allowMutation = ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation(
			IsCliReplayModeEnabled(),
			Rollback::IsReplayPlaybackActive(),
			Smash4Spectate::IsEnabled(),
			Smash4Spectate::IsActiveMatchPlayback(),
			false);
		if (!allowMutation)
		{
			std::lock_guard lk(g_mtx);
			g_tagPersistenceSync.queuedSaveTag.reset();
			return;
		}
		bool doSave = false;
		std::string tagName;
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			if (g_tagPersistenceSync.queuedSaveTag.has_value() && !g_onlineDir.empty())
			{
				doSave = true;
				tagName = std::move(*g_tagPersistenceSync.queuedSaveTag);
				g_tagPersistenceSync.queuedSaveTag.reset();
				onlineDir = g_onlineDir;
			}
		}
		if (!doSave)
			return;
		std::string uid;
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			uid = BrawlOnlineCore::GetAccountInfo().uid;
		{
			std::lock_guard lk(g_mtx);
			if (g_tagPersistenceSync.saveDedup.ShouldSkip(tagName, uid))
				return;
		}
		if (Smash4Persistence::UpdateLastTagSelection(onlineDir, uid, tagName))
		{
			std::lock_guard lk(g_mtx);
			g_tagPersistenceSync.saveDedup.RecordSaved(tagName, uid);
		}
	}

	void ReconcileSaveDataProfilesIfDirty(bool allowDuringOnlineEntry) noexcept
	{
		if (!g_tagPersistenceSync.profilesDirtyRefreshPending.load(std::memory_order_acquire))
			return;
		if (!IsSaveDataNameTagTableLoaded())
			return;

		ForGloryOnline::Hygiene::RememberedNameTagState rem{};
		{
			std::lock_guard lk(g_mtx);
			if ((!allowDuringOnlineEntry && g_onlineCssSession) || g_onCssLive || g_testKeyConfigOverride)
				return;
			rem.idx = g_rememberedNameTagIdx;
			rem.hasKeyConfig = g_hasRememberedKeyConfig;
			rem.keyConfig = g_rememberedKeyConfig;
			rem.nameTag = g_rememberedNameTag;
		}
		g_tagPersistenceSync.profilesDirtyRefreshPending.store(false, std::memory_order_release);

		uint8_t liveAppDbcSlot0 = ForGloryOnline::Hygiene::kNoNameTagIdx;
		if (memory_isAddressRangeAccessible(kVaAppSecondarySlotTagTable, 4u))
		{
			const uint32_t raw = ReadBE32(kVaAppSecondarySlotTagTable);
			if (raw < ForGloryOnline::Hygiene::kNoNameTagIdx)
				liveAppDbcSlot0 = static_cast<uint8_t>(raw);
		}

		bool shouldPersistRenamedTag = false;
		uint8_t updatedAppDbcSlot0 = ForGloryOnline::Hygiene::kUnchangedAppDbcSlot;
		const bool changed = ForGloryOnline::Hygiene::ReconcileRememberedTagAfterSaveDataEdit(
			rem,
			liveAppDbcSlot0,
			[](uint8_t prefIdx, const std::string& expName, uint8_t& outIdx,
			   std::array<uint8_t, 60>& outKc, std::string& outName) noexcept {
				return LookupSaveDataNameTagEntry(prefIdx, expName, outIdx, outKc, outName);
			},
			[](uint8_t idxOnly, uint8_t& outIdx,
			   std::array<uint8_t, 60>& outKc, std::string& outName) noexcept {
				return LookupSaveDataNameTagEntry(idxOnly, std::string{}, outIdx, outKc, outName);
			},
			shouldPersistRenamedTag,
			updatedAppDbcSlot0);

		if (changed)
		{
			{
				std::lock_guard lk(g_mtx);
				if ((!allowDuringOnlineEntry && g_onlineCssSession) || g_onCssLive || g_testKeyConfigOverride)
					return;
				g_rememberedNameTagIdx = rem.idx;
				g_hasRememberedKeyConfig = rem.hasKeyConfig;
				g_rememberedKeyConfig = rem.keyConfig;
				g_rememberedNameTag = rem.nameTag;
				if (rem.idx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
					g_tagPersistenceSync.currentTagIsBootSeeded = false;
			}
			if (updatedAppDbcSlot0 != ForGloryOnline::Hygiene::kUnchangedAppDbcSlot &&
			    IsGuestWritable(kVaAppSecondarySlotTagTable, 4u))
			{
				WriteBE32(kVaAppSecondarySlotTagTable, static_cast<uint32_t>(updatedAppDbcSlot0));
			}
			if (shouldPersistRenamedTag && !rem.nameTag.empty())
				QueueSaveActiveNameTag(rem.nameTag);
		}
	}

	void TrySeedBootCloudTagsIntoSaveDataRam() noexcept
	{
		if (!ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation(
		        IsCliReplayModeEnabled(),
		        Rollback::IsReplayPlaybackActive(),
		        Smash4Spectate::IsEnabled(),
		        Smash4Spectate::IsActiveMatchPlayback(),
		        false))
			return;
		if (!IsSaveDataNameTagTableLoaded())
			return;

		std::string onlineDir;
		std::string uid;
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			if (acc.loggedIn && !acc.uid.empty())
				uid = acc.uid;
		}
		std::string safeUid = uid.empty() ? std::string("local") : uid;
		{
			std::lock_guard lk(g_mtx);
			if (g_testKeyConfigOverride || g_onlineDir.empty())
				return;
			if (g_tagPersistenceSync.cloudSeedAppliedUid == safeUid &&
			    g_tagPersistenceSync.cloudSeedAppliedRevision >= 0)
				return;
			onlineDir = g_onlineDir;
		}

		Smash4Persistence::CloudTagsSeedFile seed{};
		const bool loaded = Smash4Persistence::LoadCloudTagsSeed(onlineDir, uid, seed) ||
		                    (!uid.empty() && Smash4Persistence::LoadCloudTagsSeed(onlineDir, std::string{}, seed));
		Smash4Persistence::CloudTagSeedApplyResult applyRes{};
		bool mutated = false;
		if (loaded && !seed.tags.empty())
		{
			mutated = SeedCloudTagsIntoGuestSaveDataRam(seed, &applyRes);
			if (mutated)
			{
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] Boot RAM cloud tag seed applied (uid={}, rev={}, inserted={}, updated={})",
					safeUid, seed.revision, applyRes.inserted, applyRes.updated);
			}
		}
		{
			std::lock_guard lk(g_mtx);
			g_tagPersistenceSync.cloudSeedAppliedUid = safeUid;
			g_tagPersistenceSync.cloudSeedAppliedRevision = loaded ? seed.revision : 0;
			if (mutated && applyRes.updated > 0u)
				g_tagPersistenceSync.profilesDirtyRefreshPending.store(true, std::memory_order_release);
		}
	}

	void TrySeedBootInitialNameTagFromPersistence() noexcept
	{
		if (!ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation(
		        IsCliReplayModeEnabled(),
		        Rollback::IsReplayPlaybackActive(),
		        Smash4Spectate::IsEnabled(),
		        Smash4Spectate::IsActiveMatchPlayback(),
		        false))
			return;
		// Run Boot #1 cloud tag RAM seed BEFORE resolving bootInitialTag against guest SaveData RAM
		// so a fresh PC with no prior system_data.bin has all synced tags & controls ready immediately!
		TrySeedBootCloudTagsIntoSaveDataRam();
		ReconcileSaveDataProfilesIfDirty();

		// 1. Resolve pending cross-boot initial tag once system_data.bin header is valid in RAM
		//    (never prematurely wipe bootInitialTag while sys_buf is still zero-filled!).
		std::string bootTag;
		bool hasBootTag = false;
		bool testOverride = false;
		{
			std::lock_guard lk(g_mtx);
			testOverride = g_testKeyConfigOverride;
			if (g_tagPersistenceSync.bootInitialTag.has_value())
			{
				hasBootTag = true;
				bootTag = *g_tagPersistenceSync.bootInitialTag;
			}
		}
		if (hasBootTag)
		{
			if (testOverride || bootTag.empty())
			{
				std::lock_guard lk(g_mtx);
				g_tagPersistenceSync.bootInitialTag.reset();
			}
			else if (IsSaveDataNameTagTableLoaded())
			{
				uint8_t resolvedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				std::array<uint8_t, 60> kc{};
				std::string liveTag;
				uint32_t liveRumbleMask = kNameTagDefaultRumbleMask;
				const bool found = LookupSaveDataNameTagEntry(
					ForGloryOnline::Hygiene::kNoNameTagIdx, bootTag, resolvedIdx, kc, liveTag, &liveRumbleMask);
				std::lock_guard lk(g_mtx);
				g_tagPersistenceSync.bootInitialTag.reset();
				if (found && resolvedIdx < ForGloryOnline::Hygiene::kNoNameTagIdx &&
				    !g_testKeyConfigOverride && !g_tagPersistenceSync.userExplicitlyPickedTagThisBoot)
				{
					if (g_rememberedNameTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx ||
					    g_tagPersistenceSync.currentTagIsBootSeeded)
					{
						g_rememberedNameTagIdx = resolvedIdx;
						g_hasRememberedKeyConfig = true;
						g_rememberedKeyConfig = kc;
						g_rememberedNameTag = liveTag;
						g_tagPersistenceSync.currentTagIsBootSeeded = true;
						g_activeTagRumbleMask.store(liveRumbleMask, std::memory_order_release);
					}
				}
				else if (!found && g_rememberedNameTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx &&
				         g_rememberedNameTag == bootTag)
				{
					g_rememberedNameTag.clear();
					g_tagPersistenceSync.currentTagIsBootSeeded = false;
					g_activeTagRumbleMask.store(0xFFFFFFFFu, std::memory_order_release);
				}
			}
		}

		// 2. Seed retail appState + 0xDBC[0] once on boot / Title Screen reset when InitAppStateAll
		//    has initialized slot 0 to 0x78 ("No Name") and no P2-P8 slot owns our tag, so
		//    Offline Local Smash, Training Mode, and Online CSS all start with the user's tag.
		bool onlineCssSession = false;
		bool clearedOffline = false;
		bool alreadyApplied = false;
		uint8_t remIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		std::string remTag;
		{
			std::lock_guard lk(g_mtx);
			onlineCssSession = g_onlineCssSession;
			testOverride = g_testKeyConfigOverride;
			clearedOffline = g_tagPersistenceSync.userExplicitlyClearedOfflineSlot0;
			alreadyApplied = g_tagPersistenceSync.bootSeedAppliedToAppDbc;
			remIdx = g_rememberedNameTagIdx;
			remTag = g_rememberedNameTag;
		}
		if (!alreadyApplied && !onlineCssSession && !testOverride && !clearedOffline &&
		    remIdx < ForGloryOnline::Hygiene::kNoNameTagIdx &&
		    IsSaveDataNameTagTableLoaded() &&
		    IsGuestWritable(kVaAppSecondarySlotTagTable, 8u * 4u))
		{
			std::array<uint8_t, 8> liveAppDbc{};
			for (uint32_t s = 0u; s < 8u; ++s)
			{
				const uint32_t raw = ReadBE32(kVaAppSecondarySlotTagTable + s * 4u);
				liveAppDbc[s] = (raw < ForGloryOnline::Hygiene::kNoNameTagIdx)
					? static_cast<uint8_t>(raw)
					: ForGloryOnline::Hygiene::kNoNameTagIdx;
			}
			// Re-validate against live SaveData so a deleted/shifted tag index is never written.
			uint8_t verifiedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
			std::array<uint8_t, 60> liveKc{};
			std::string liveTag;
			if (LookupSaveDataNameTagEntry(remIdx, remTag, verifiedIdx, liveKc, liveTag) &&
			    verifiedIdx < ForGloryOnline::Hygiene::kNoNameTagIdx &&
			    ForGloryOnline::Hygiene::ShouldSeedOfflineAppDbcSlot0(
			        onlineCssSession, testOverride, clearedOffline, verifiedIdx, liveAppDbc))
			{
				WriteBE32(kVaAppSecondarySlotTagTable, static_cast<uint32_t>(verifiedIdx));
				std::lock_guard lk(g_mtx);
				g_rememberedNameTagIdx = verifiedIdx;
				g_hasRememberedKeyConfig = true;
				g_rememberedKeyConfig = liveKc;
				g_rememberedNameTag = liveTag;
				g_tagPersistenceSync.bootSeedAppliedToAppDbc = true;
				g_tagPersistenceSync.bootSeededAppDbcIdx = verifiedIdx;
			}
		}
	}

	void NotifySaveDataProfilesWritten() noexcept
	{
		if (!ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation(
		        IsCliReplayModeEnabled(),
		        Rollback::IsReplayPlaybackActive(),
		        Smash4Spectate::IsEnabled(),
		        Smash4Spectate::IsActiveMatchPlayback(),
		        false))
			return;
		g_tagPersistenceSync.profilesDirtyRefreshPending.store(true, std::memory_order_release);
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			onlineDir = g_onlineDir;
		}
		if (onlineDir.empty())
			return;
		std::string uid;
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			uid = BrawlOnlineCore::GetAccountInfo().uid;
		(void)Smash4Persistence::TouchControlsDirtySignal(onlineDir, uid);
	}

	void FlushPendingSavedPick()
	{
		if (!ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation(
		        IsCliReplayModeEnabled(),
		        Rollback::IsReplayPlaybackActive(),
		        Smash4Spectate::IsEnabled(),
		        Smash4Spectate::IsActiveMatchPlayback(),
		        false))
		{
			std::lock_guard lk(g_mtx);
			g_pendingSavePick = false;
			return;
		}
		bool doSave = false;
		uint8_t fid = 0xFFu;
		uint8_t cid = 0u;
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingSavePick && g_pendingSavePickFid != 0xFFu && !g_onlineDir.empty())
			{
				doSave = true;
				fid = g_pendingSavePickFid;
				cid = g_pendingSavePickCid;
				onlineDir = g_onlineDir;
				g_pendingSavePick = false;
			}
		}
		if (!doSave)
			return;
		std::string uid;
		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			uid = BrawlOnlineCore::GetAccountInfo().uid;
		{
			std::lock_guard lk(g_mtx);
			if (fid == g_lastSavedPickFid && cid == g_lastSavedPickCid && uid == g_lastSavedPickUid)
				return;
			g_lastSavedPickFid = fid;
			g_lastSavedPickCid = cid;
			g_lastSavedPickUid = uid;
		}
		Smash4Persistence::SavedCssPick pick{};
		pick.fighterId = fid;
		pick.costumeId = cid;
		(void)Smash4Persistence::SaveCssPick(onlineDir, uid, pick);
	}


	void SetTransientCssErrorLocked(const std::string& msg, int seconds)
	{
		g_onlineCssTransientError = msg;
		g_onlineCssErrorUntil = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		g_cssMsbtRefreshPending = true;
	}

	void PushRecentCodeLocked(const std::string& code)
	{
		if (code.empty())
			return;
		g_recentCodes.erase(std::remove(g_recentCodes.begin(), g_recentCodes.end(), code), g_recentCodes.end());
		g_recentCodes.insert(g_recentCodes.begin(), code);
		if (g_recentCodes.size() > 8)
			g_recentCodes.resize(8);
		g_recentCodeIdx = 0;
	}

	namespace
	{
		ForGloryOnline::Hygiene::SavedOfflineStageSwitchState g_savedOfflineStageSwitch{};
	} // namespace

	// Write locked BrawlOnline competitive rules into appState (0x10488240).
	// Note: Do NOT overwrite slot 0 in 0x1048BDCC directly before Smash 4 binds VPAD 0 -
	// P1 joins cleanly via Smash 4's native controller join so it gets a real red P1 panel & hand cursor!
	void SaveOfflineRulesIfNeeded() noexcept
	{
		// Re-resolve any in-game Options > Controls / Names edits before snapshotting offline tags.
		ReconcileSaveDataProfilesIfDirty(/*allowDuringOnlineEntry=*/true);
		bool adoptOfflineTag = false;
		uint8_t adoptedTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		{
			std::lock_guard lk(g_mtx);
			if (g_savedOfflineRules.saved)
				return;
			if (!memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x18u) ||
			    !memory_isAddressRangeAccessible(kVaAppState + kAppRuleBackupOff, 0x18u) ||
			    !memory_isAddressRangeAccessible(kVaAppState + 0xE4u, 0x10u))
				return;
			std::memcpy(g_savedOfflineRules.live.data(), memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleLiveOff), 0x18u);
			std::memcpy(g_savedOfflineRules.backup.data(), memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleBackupOff), 0x18u);
			std::memcpy(g_savedOfflineRules.items.data(), memory_getPointerFromVirtualOffset(kVaAppState + 0xE4u), 0x10u);
			if (memory_isAddressRangeAccessible(
			        kVaAppState + ForGloryOnline::Hygiene::kAppStageSwitchRangeOff,
			        ForGloryOnline::Hygiene::kAppStageSwitchRangeSize))
			{
				std::memcpy(g_savedOfflineStageSwitch.bytes.data(),
				            memory_getPointerFromVirtualOffset(kVaAppState + ForGloryOnline::Hygiene::kAppStageSwitchRangeOff),
				            ForGloryOnline::Hygiene::kAppStageSwitchRangeSize);
				g_savedOfflineStageSwitch.saved = true;
			}
			else
			{
				g_savedOfflineStageSwitch.saved = false;
			}
			// Snapshot retail appState + 0xDBC[0..7] BEFORE Online CSS runs so visiting Online
			// (1v1 or Room Guest) NEVER destroys Local Smash P1-P8 persistent tags (T1/T2).
			if (memory_isAddressRangeAccessible(kVaAppSecondarySlotTagTable, 8u * 4u))
			{
				std::array<uint8_t, 8> liveOfflineTags{};
				for (uint32_t s = 0u; s < 8u; ++s)
				{
					const uint32_t raw = ReadBE32(kVaAppSecondarySlotTagTable + s * 4u);
					liveOfflineTags[s] = (raw < ForGloryOnline::Hygiene::kNoNameTagIdx)
						? static_cast<uint8_t>(raw)
						: ForGloryOnline::Hygiene::kNoNameTagIdx;
				}
				const bool hasPendingBootName = !g_rememberedNameTag.empty() &&
				                                g_rememberedNameTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx;
				uint8_t candidateIdx = g_rememberedNameTagIdx;
				if (!g_testKeyConfigOverride &&
				    g_persistentTagOverlay.SnapshotOnOnlineEnter(liveOfflineTags, candidateIdx, hasPendingBootName))
				{
					adoptOfflineTag = true;
					adoptedTagIdx = candidateIdx;
				}
			}
			g_savedOfflineRules.globalMode = ReadBE32(kVaGlobalModeId);
			g_savedOfflineRules.saved = true;
		}
		if (adoptOfflineTag)
		{
			if (adoptedTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
			{
				std::lock_guard lk(g_mtx);
				if (!g_testKeyConfigOverride)
				{
					g_rememberedNameTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
					g_hasRememberedKeyConfig = false;
					g_rememberedKeyConfig.fill(0);
					g_rememberedNameTag.clear();
				}
			}
			else
			{
				uint8_t resolvedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				std::array<uint8_t, 60> liveKc{};
				std::string liveTag;
				if (LookupSaveDataNameTagEntry(adoptedTagIdx, std::string{}, resolvedIdx, liveKc, liveTag) &&
				    resolvedIdx == adoptedTagIdx)
				{
					std::lock_guard lk(g_mtx);
					if (!g_testKeyConfigOverride)
					{
						g_rememberedNameTagIdx = resolvedIdx;
						g_hasRememberedKeyConfig = true;
						g_rememberedKeyConfig = liveKc;
						g_rememberedNameTag = liveTag;
					}
				}
			}
		}
	}

	void RestoreOfflineRulesIfSaved() noexcept
	{
		std::lock_guard lk(g_mtx);
		if (!g_savedOfflineRules.saved)
			return;
		if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleLiveOff, 0x18u))
		{
			uint8_t* dst = memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleLiveOff);
			Rollback::EnsureWritable(dst, 0x18u);
			std::memcpy(dst, g_savedOfflineRules.live.data(), 0x18u);
		}
		if (memory_isAddressRangeAccessible(kVaAppState + kAppRuleBackupOff, 0x18u))
		{
			uint8_t* dst = memory_getPointerFromVirtualOffset(kVaAppState + kAppRuleBackupOff);
			Rollback::EnsureWritable(dst, 0x18u);
			std::memcpy(dst, g_savedOfflineRules.backup.data(), 0x18u);
		}
		if (memory_isAddressRangeAccessible(kVaAppState + 0xE4u, 0x10u))
		{
			uint8_t* dst = memory_getPointerFromVirtualOffset(kVaAppState + 0xE4u);
			Rollback::EnsureWritable(dst, 0x10u);
			std::memcpy(dst, g_savedOfflineRules.items.data(), 0x10u);
		}
		if (g_savedOfflineStageSwitch.saved &&
		    memory_isAddressRangeAccessible(
		        kVaAppState + ForGloryOnline::Hygiene::kAppStageSwitchRangeOff,
		        ForGloryOnline::Hygiene::kAppStageSwitchRangeSize))
		{
			uint8_t* dst = memory_getPointerFromVirtualOffset(
				kVaAppState + ForGloryOnline::Hygiene::kAppStageSwitchRangeOff);
			Rollback::EnsureWritable(dst, ForGloryOnline::Hygiene::kAppStageSwitchRangeSize);
			std::memcpy(dst, g_savedOfflineStageSwitch.bytes.data(),
			            ForGloryOnline::Hygiene::kAppStageSwitchRangeSize);
		}
		g_savedOfflineStageSwitch.saved = false;
		// Restore saved Local Smash appState + 0xDBC[0..7] tags non-destructively (preserving P2-P8
		// and carrying the local player's final Online tag cleanly back to slot 0, T1/T2).
		std::array<uint8_t, 8> restoredTags{};
		const bool hasFinalOnlineTag = !g_testKeyConfigOverride &&
		                               g_rememberedNameTagIdx < ForGloryOnline::Hygiene::kNoNameTagIdx;
		if (g_persistentTagOverlay.BuildOfflineRestoreTable(
		        g_rememberedNameTagIdx, hasFinalOnlineTag, restoredTags) &&
		    IsGuestWritable(kVaAppSecondarySlotTagTable, 8u * 4u))
		{
			for (uint32_t s = 0u; s < 8u; ++s)
				WriteBE32(kVaAppSecondarySlotTagTable + s * 4u, static_cast<uint32_t>(restoredTags[s]));
		}
		const uint32_t restoredGlobalMode = ResolveRestoredGlobalModeOnMenuExit(
			g_currentScene, g_savedOfflineRules.globalMode);
		WriteBE32(kVaGlobalModeId, restoredGlobalMode);
		g_savedOfflineRules.saved = false;
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] Restored saved offline rules, stage switch & per-slot tags on Online CSS exit (globalMode={})",
			restoredGlobalMode);
	}

	ResolvedOnlineModeRules ResolveCurrentOnlineModeRules(BrawlOnlineCore::SearchMode mode) noexcept
	{
		bool modOverlayActive = false;
		uint8_t modStocks = 2u;
		uint8_t modMins = 6u;
		bool modTeamAttack = true;
		bool modPauseAllowed = false;
		std::string gameSlug;
		bool hasOfficial = false;
		std::string officialGame;
		uint8_t officialStocks = 2u;
		uint8_t officialMins = 6u;
		bool officialTeamAttack = true;
		bool officialPause = false;
		const bool fgMode = IsForGloryMode();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (fgMode)
		{
			modOverlayActive = ForGloryOnline::Extensions::IsModRulesetOverlayActiveForOnlineDefault();
			ForGloryOnline::Extensions::GetDefaultOnlineRules(
				modStocks, modMins, modTeamAttack, modPauseAllowed);
			const auto officialMode = (mode == BrawlOnlineCore::SearchMode::Twos)
				? smash4_online::OfficialPlayMode::kDoubles2v2
				: (mode == BrawlOnlineCore::SearchMode::Unranked
					? smash4_online::OfficialPlayMode::kUnranked1v1
					: (mode == BrawlOnlineCore::SearchMode::Direct
						? smash4_online::OfficialPlayMode::kDirect1v1
						: smash4_online::OfficialPlayMode::kRanked1v1));
			gameSlug = ForGloryOnline::CoreBackend::ResolveActiveOfficialGameSlug();
			const auto official = ForGloryOnline::CoreBackend::GetOfficialModeRuleset(gameSlug, officialMode);
			hasOfficial = true;
			officialGame = official.game;
			officialStocks = official.ruleset.stocks;
			officialMins = official.ruleset.time_minutes;
			officialTeamAttack = official.ruleset.team_attack;
			officialPause = official.ruleset.pause;
		}
#endif
		return ResolveEffectiveOnlineModeRules(
			mode,
			fgMode,
			modOverlayActive,
			modStocks,
			modMins,
			modTeamAttack,
			modPauseAllowed,
			gameSlug,
			hasOfficial,
			officialGame,
			officialStocks,
			officialMins,
			officialTeamAttack,
			officialPause);
	}

	static RoomRulesConfig Effective1v1Rules() noexcept
	{
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		{
			std::lock_guard lk(g_mtx);
			mode = g_activeSearchMode;
		}
		const ResolvedOnlineModeRules resolved = ResolveCurrentOnlineModeRules(mode);
		RoomRulesConfig cfg{};
		cfg.style = 1u; // Stock
		cfg.stocks = resolved.stocks;
		cfg.timeMinutes = resolved.timeMinutes;
		cfg.damageRatio = 10u;
		cfg.teamAttack = resolved.teamAttack;
		cfg.pauseNormal = resolved.pauseAllowed;
		cfg.scoreDisplay = false;
		cfg.damageGauge = true;
		return cfg;
	}

	void ApplyOnlineCssRulesAndAutoJoin(bool clearRemoteSlots) noexcept
	{
		bool saveNow = false;
		{
			std::lock_guard lk(g_mtx);
			saveNow = g_onlineCssSession;
		}
		if (saveNow)
			SaveOfflineRulesIfNeeded();
		RoomRulesConfig rules{};
		bool isRoom = false;
		bool inTwosParty = false;
		BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
		{
			std::lock_guard lk(g_mtx);
			rules = g_roomRules;
			isRoom = g_inRoomSessionMode;
			inTwosParty = g_inTwosPartyMode;
			searchMode = g_activeSearchMode;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			ForGloryOnline::Extensions::SetModRulesetSuspendedForOnlineRoom(isRoom);
#endif
		const ResolvedOnlineModeRules defRules = ResolveCurrentOnlineModeRules(searchMode);
		const uint8_t defStocks = defRules.stocks;
		const uint8_t defMins = defRules.timeMinutes;
		const bool defTeamAtk = defRules.teamAttack;
		const bool defPauseNorm = defRules.pauseAllowed;
		const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
		const uint8_t handicapMode = hcPol.handicapMode;
		const uint16_t maxHandicapPct = hcPol.maxHandicapPct;
		const uint8_t style = isRoom ? rules.style : 1u;
		const uint8_t stocks = isRoom ? rules.stocks : defStocks;
		const uint8_t mins = isRoom ? rules.timeMinutes : defMins;
		const uint8_t dmgRatio = isRoom ? rules.damageRatio : 10u;
		const bool teamAtk = isRoom ? rules.teamAttack : defTeamAtk;
		const bool pauseNorm = isRoom ? rules.pauseNormal : defPauseNorm;
		const bool scoreDisp = isRoom ? rules.scoreDisplay : false;
		const bool dmgGauge = isRoom ? rules.damageGauge : true;
		const uint8_t itemFreq = isRoom ? ClampRetailItemFrequency(rules.itemFrequency) : 0u;
		const bool customFighters = ResolveEffectiveRoomCustomFighters(isRoom, rules.customFighters);

		for (const uint32_t off : { kAppRuleLiveOff, kAppRuleBackupOff })
		{
			const uint32_t r = kVaAppState + off;
			WriteU8(r + 0x00u, style);
			WriteU8(r + 0x01u, mins);
			WriteU8(r + 0x02u, stocks);
			WriteU8(r + 0x03u, handicapMode); // Handicap mode: 0=Off (Vanilla), 2=On/Custom (4xM 1.8.2)
			WriteU8(r + 0x04u, dmgRatio);
			WriteU8(r + 0x05u, 0u); // Stage choice: Choose
			WriteU8(r + 0x06u, customFighters ? 1u : 0u); // Custom Fighters: Rooms-only (#393)
			WriteU8(r + 0x0Au, mins);
			WriteU8(r + 0x0Bu, teamAtk ? 1u : 0u);
			WriteU8(r + 0x0Cu, pauseNorm ? 1u : 0u);
			WriteU8(r + 0x0Du, scoreDisp ? 1u : 0u);
			WriteU8(r + 0x0Fu, dmgGauge ? 1u : 0u);
			WriteU8(r + 0x10u, 0xFFu); // SD penalty -1
		}
		// Items (canonical 96-bit item switch mask: zeroed when Off, synced mask when On)
		std::array<uint32_t, 3> roomItemMask{ 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
		{
			std::lock_guard lk(g_mtx);
			roomItemMask = g_roomRules.itemSwitchMask;
		}
		const auto effItemMask = ResolveEffectiveOnlineItemSwitchMask(itemFreq, roomItemMask);
		WriteU8(kVaAppState + 0xE4u, itemFreq);
		WriteBE32(kVaAppState + 0xE8u, effItemMask[0]);
		WriteBE32(kVaAppState + 0xECu, effItemMask[1]);
		WriteBE32(kVaAppState + 0xF0u, effItemMask[2]);
		const bool isTwosMode = !isRoom && (inTwosParty || searchMode == BrawlOnlineCore::SearchMode::Twos);
		WriteBE32(kVaGlobalModeId, 0x01u);
		WriteCssRuleBlock(!isRoom, isTwosMode, stocks, mins, teamAtk, pauseNorm, style, dmgRatio, scoreDisp, dmgGauge, handicapMode, customFighters);
		if (handicapMode == 2u && maxHandicapPct > 0u)
		{
			// Enforce legal handicap cap (Direct <= 30%, Rooms/Custom 0..80% enabling Turbo).
			for (uint32_t slot = 0u; slot < 8u; ++slot)
			{
				const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
				const uint8_t curIdx = ReadU8(sb + 0x18u + 0x00u);
#if defined(ENABLE_4GLORY_PLUGIN)
				const uint8_t clampedIdx = smash4_online::guest_layout::clamp_handicap_idx(curIdx, maxHandicapPct);
				const uint16_t clampedDmg = smash4_online::guest_layout::handicap_damage_for_idx(clampedIdx);
#else
				const uint8_t clampedIdx = ClampRetailHandicapIdx(curIdx, maxHandicapPct);
				const uint16_t clampedDmg = RetailHandicapDamageForIdx(clampedIdx);
#endif
				WriteU8(sb + 0x18u + 0x00u, clampedIdx);
				WriteBE16(kVaCssSelectionBlock + 0x448u + slot * 2u, clampedDmg);
			}
		}
		else
		{
			// Ranked / Unranked (1v1 & 2v2) and Vanilla: hard-enforce 0% handicap across all 8 CSS slots.
			for (uint32_t slot = 0u; slot < 8u; ++slot)
			{
				const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
				WriteU8(sb + 0x18u + 0x00u, 0u);
				WriteBE16(kVaCssSelectionBlock + 0x448u + slot * 2u, 0u);
			}
		}
		if (!customFighters)
		{
			// When Custom Fighters is OFF (or Host toggles Custom Fighters OFF mid-CSS),
			// scrub non-Mii custom move fields & special indices across all 8 CSS slots.
			for (uint32_t slot = 0u; slot < 8u; ++slot)
			{
				const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
				if (!memory_isAddressRangeAccessible(sb + 0x18u, 0x50u))
					continue;
				const uint8_t sKind = ReadU8(sb + 0x18u + 0x06u);
				const uint8_t sFid = ReadU8(sb + 0x18u + 0x02u);
				if (ShouldClearNonMiiCssSlotCustomMoves(sKind, sFid, false))
				{
					ClearNonMiiCssSlotCustomMoveFields(sb, sKind, sFid, false);
					if (IsGuestWritable(sb + 0x18u + 0x0Cu, 4u))
						WriteBE32(sb + 0x18u + 0x0Cu, 0u);
				}
			}
		}

		if (clearRemoteSlots)
		{
			int keepSlot = 0;
			BrawlOnlineCore::RoomSnapshot rm{};
			bool wantTeams = false;
			if (isRoom)
			{
				rm = GetEffectiveRoomSnapshot();
				keepSlot = ResolveLocalCssCursorIdx(true, rm.localSlot);
				bool hasOptTeams = false;
				BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
				{
					std::lock_guard lk(g_mtx);
					hasOptTeams = g_roomOptHasTeams;
					optTeams = g_roomOptTeamsMode;
				}
				const auto activeTeams = (rm.inRoom && !hasOptTeams)
					? rm.teamsMode
					: (hasOptTeams ? optTeams : rm.teamsMode);
				wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
			}
			// Preserve the retail Smash 4 CursorManager::Init invariant: GameState+0x4AC[s]
			// may hold a physical padSlot ONLY when LocalCssBlock[s].kind == 2 (Human).
			// Pre-binding an Empty (kind==1) slot saturates 1v1 maxCursors==1 and traps
			// CursorManager::tryJoinAllPads, leaving Slot 0 without a player token.
			const uint8_t kind = (keepSlot >= 0 && keepSlot < 8)
				? ReadU8(kVaCssSelectionBlock + static_cast<uint32_t>(keepSlot) * kCssSlotStride + 0x18u + 0x06u)
				: 1u;
			if (isRoom)
			{
				WriteCssPadSlotsToGuest(keepSlot, kind == 2u);
			}
			else if (kind == 2u)
			{
				WriteCssPadSlotsToGuest(0, true);
			}
			else
			{
				ClearCssPadSlotsToGuest();
			}
			// In an active Room, preserve active occupied remote slots (0..3) via
			// ResolveOnlineCssOtherSlotSeed so HookPushCss-seeded opponents do not flash
			// blank/Empty before cssF == 18; cleanly clear empty, sitting-out, watching,
			// out-of-range (4..7), or non-room (1v1/2v2) slots.
			for (uint32_t slot = 0u; slot < 8u; ++slot)
			{
				if (static_cast<int>(slot) == keepSlot)
					continue;
				const bool slotPresent = isRoom && rm.inRoom && slot < rm.slots.size();
				const auto seed = ResolveOnlineCssOtherSlotSeed(
					isRoom,
					rm.inRoom,
					slot,
					slotPresent,
					slotPresent ? rm.slots[slot].occupied : false,
					slotPresent ? rm.slots[slot].sittingOut : false,
					slotPresent ? rm.slots[slot].watching : false,
					slotPresent ? rm.slots[slot].fighterId : 0xFFu,
					slotPresent ? rm.slots[slot].costumeId : 0u,
					wantTeams,
					slotPresent ? rm.slots[slot].team : 0u,
					rm.set.game,
					rm.roomStatus);
				const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
				WriteU8(sb + 0x18u + 0x02u, seed.fighterId);
				WriteU8(sb + 0x18u + 0x03u, 0xFFu);
				WriteU8(sb + 0x18u + 0x04u, seed.costumeId);
				WriteU8(sb + 0x18u + 0x05u, seed.team);
				WriteU8(sb + 0x18u + 0x06u, seed.kind);
				WriteU8(sb + 0x18u + 0x07u, seed.fighterId);
				WriteU8(sb + 0x18u + 0x08u, seed.costumeId);
				if (slot < 4u)
					WriteU8(sb + 0x18u + 0x09u, static_cast<uint8_t>(slot));
				if (seed.kind == 1u && IsGuestWritable(sb + 0x18u, 0x44u))
					ClearNonMiiCssSlotCustomMoveFields(sb, seed.kind, seed.fighterId, customFighters);
			}
		}
	}

	// Sync native Smash 4 MSBT labels used by ui/lumen/chara, ui/lumen/chara_base, and ui/lumen/chara_ready
	// so the in-game CSS header, buttons, empty slots, and banner reflect live BrawlOnline state natively!
	void UpdateOnlineCssMsbtOverrides()
	{
		BrawlOnlineCore::SearchMode sm = BrawlOnlineCore::SearchMode::Unranked;
		bool inRoom = false;
		bool locked = false;
		bool roomReady = false;
		RoomRulesConfig rules{};
		std::string transientErr;
		bool hasOptTeams = false;
		BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
		bool hasOptVis = false;
		BrawlOnlineCore::RoomVisibility optVis = BrawlOnlineCore::RoomVisibility::Public;
		bool roomCpActive = false;
		bool roomCpMyLock = false;
		bool roomCpPeerLock = false;
		bool roomCpIsDoubles = false;
		int roomCpWinSlot = -1;
		int roomCpMySlot = 0;
		uint8_t roomCpPeerFid = 0xFFu;
		uint8_t roomCpPeerCid = 0u;
		uint8_t roomCpStageId = 0xFFu;
		uint8_t roomCpStageForm = 0u;
		std::string roomCpPeerName;
		int roomCpSecs = 0;
		{
			std::lock_guard lk(g_mtx);
			if (!g_onlineCssSession)
				return;
			sm = g_activeSearchMode;
			inRoom = g_inRoomSessionMode;
			locked = g_onlineCssLock;
			roomReady = g_roomLocalReady;
			rules = g_roomRules;
			hasOptTeams = g_roomOptHasTeams;
			optTeams = g_roomOptTeamsMode;
			hasOptVis = g_roomOptHasVis;
			optVis = g_roomOptVisibility;
			roomCpActive = g_charPickActive;
			roomCpMyLock = g_charPickMyLocked;
			roomCpPeerLock = g_charPickPeerLocked;
			roomCpIsDoubles = g_activeSetup.teamBattle ||
				(g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Twos);
			roomCpWinSlot = g_charPickWinnerSlot;
			roomCpMySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
			roomCpPeerFid = g_charPickPeerFighter;
			roomCpPeerCid = g_charPickPeerCostume;
			roomCpStageId = g_activeSetup.stageId;
			roomCpStageForm = g_activeSetup.stageForm;
			roomCpPeerName = g_charPickPeerName;
			if (roomCpIsDoubles && roomCpMySlot >= 0 && roomCpMySlot < 4)
			{
				const uint8_t myTeam = g_activeSetup.players[roomCpMySlot].teamId;
				std::string oppPair;
				for (int s = 0; s < 4; ++s)
				{
					if (s == roomCpMySlot || !g_activeSetup.players[s].active)
						continue;
					if (g_activeSetup.players[s].teamId == myTeam)
						continue;
					const std::string& nm = g_activeSetup.players[s].displayName;
					if (nm.empty())
						continue;
					if (!oppPair.empty())
						oppPair += " & ";
					oppPair += nm;
				}
				if (!oppPair.empty())
					roomCpPeerName = oppPair;
			}
			if (roomCpActive)
			{
				roomCpSecs = ComputeCharPickSecondsLeft(std::chrono::steady_clock::now(), g_charPickDeadline);
			}
			if (!g_onlineCssTransientError.empty() && std::chrono::steady_clock::now() < g_onlineCssErrorUntil)
				transientErr = g_onlineCssTransientError;
			if (inRoom)
				g_cssLastCharPickSecRendered = (roomCpActive && transientErr.empty()) ? roomCpSecs : -1;
		}

		const auto cssHeaderMetrics = Smash4Theme::GetCssHeaderLayoutMetrics();
		const auto cssChromePlan = Smash4Theme::GetCssChromePlan();
		std::string publishedHeaderLine1;
		std::string publishedHeaderLine2;

		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
			const auto activeVis = (rm.inRoom && !hasOptVis) ? rm.visibility : (hasOptVis ? optVis : rm.visibility);
			const char* tmStr = "FFA";
			switch (activeTeams)
			{
			case BrawlOnlineCore::RoomTeamsMode::Ffa:           tmStr = "FFA"; break;
			case BrawlOnlineCore::RoomTeamsMode::Teams:         tmStr = "Team Battle"; break;
			case BrawlOnlineCore::RoomTeamsMode::RainbowTeams:  tmStr = "Rainbow"; break;
			case BrawlOnlineCore::RoomTeamsMode::RandomTeams:   tmStr = "Random"; break;
			case BrawlOnlineCore::RoomTeamsMode::RainbowRandom: tmStr = "R.Random"; break;
			}
			const std::string fittedModeStr = FitHeaderModeLabel(tmStr, cssHeaderMetrics.btn02TextW);
			const char* visStr = "Public";
			switch (activeVis)
			{
			case BrawlOnlineCore::RoomVisibility::Public:  visStr = "Public"; break;
			case BrawlOnlineCore::RoomVisibility::Friends: visStr = "Friends"; break;
			case BrawlOnlineCore::RoomVisibility::Invite:  visStr = "Invite"; break;
			case BrawlOnlineCore::RoomVisibility::Private: visStr = "Private"; break;
			}
			std::string roomRuleTitle = "Room Setup";
			const bool hideCode = rm.inviteOnly || activeVis == BrawlOnlineCore::RoomVisibility::Invite;
			if (rm.inRoom)
			{
				if (hideCode || rm.code.empty())
					roomRuleTitle = "Room (Invite)";
				else if (IsRoomCodeHidden())
					roomRuleTitle = "Room " + std::string(rm.code.size(), '*');
				else
					roomRuleTitle = "Room " + rm.code;
			}
			else if (rm.joining)
				roomRuleTitle = "Joining...";

			std::string headerVisLine(visStr);
			if (rm.inRoom)
			{
				uint8_t roomCap = rm.maxPlayers;
				if (roomCap < 2u)
				{
					int openCnt = 0;
					for (int i = 0; i < 4 && i < static_cast<int>(rm.slots.size()); ++i)
						if (IsRoomSlotOpen(rm, i)) ++openCnt;
					roomCap = static_cast<uint8_t>(std::clamp(openCnt, 2, 4));
				}
				headerVisLine += " | " + std::to_string(roomCap) + "P";
			}

			const std::string roomCpStageHeader = (roomCpWinSlot >= 0 && roomCpStageId != 0u && roomCpStageId != 0xFFu)
				? Smash4StageHeaderName(roomCpStageId, roomCpStageForm)
				: std::string{};
			const std::string roomCpStageFull = (roomCpWinSlot >= 0 && roomCpStageId != 0u && roomCpStageId != 0xFFu)
				? Smash4StageDisplayName(roomCpStageId, roomCpStageForm)
				: std::string{};
			publishedHeaderLine1 = roomRuleTitle;
			publishedHeaderLine2 = roomCpActive
				? FormatCharPickHeaderLine2(
					roomCpMyLock, roomCpWinSlot, roomCpMySlot, roomCpPeerLock, roomCpSecs, roomCpStageHeader)
				: headerVisLine;

			std::string subLabel;
			if (!transientErr.empty())
			{
				subLabel = transientErr;
			}
			else if (roomCpActive)
			{
				subLabel = FormatRankedCharPickStatusStrip(
					roomCpWinSlot, roomCpMySlot, roomCpMyLock, roomCpPeerLock,
					roomCpPeerFid, roomCpPeerName, roomCpSecs, roomCpStageFull, roomCpIsDoubles, roomCpPeerCid);
			}
			else
			{
				subLabel = roomReady ? "READY - B/Z TO CANCEL" : "PRESS START TO READY";
			}

			// Verified live CSS Lumen bindings (re-queried every frame at 0x02892064!):
			// - MmelChara_36 / 38 -> btn_02 (left red pill: FFA/Teams/Rainbow/Random)
			// - MmelRule_3        -> btn_08 line 1 (only when native btn_08 is standalone!)
			// - MmelChara_9       -> btn_08 line 2 (only when native btn_08 is standalone!)
			// - MmelChara_46      -> empty panel bottom pill ("OPEN")
			// - MmelChara_57/176  -> empty panel controller & GamePad sub-label
			SetMsbtOverride("MmelChara_36", fittedModeStr);
			SetMsbtOverride("MmelChara_37", fittedModeStr);
			SetMsbtOverride("MmelChara_38", fittedModeStr);
			if (cssChromePlan.useNativeBtn08)
			{
				SetMsbtOverride("MmelRule_3", roomRuleTitle);
				SetMsbtOverride("MmelChara_9", publishedHeaderLine2);
				SetMsbtOverride("MmelChara_10", publishedHeaderLine2);
			}
			else
			{
				ClearMsbtOverride("MmelRule_3");
				ClearMsbtOverride("MmelChara_9");
				ClearMsbtOverride("MmelChara_10");
			}
			SetMsbtOverride("MmelChara_46", "OPEN");
			SetMsbtOverride("MmelChara_57", subLabel);
			SetMsbtOverride("MmelChara_176", subLabel);
		}
		else
		{
			bool inTwos = false;
			bool directConn = false;
			bool pairedRematch = false;
			bool pairedActive = false;
			bool pairedLocalReady = false;
			std::string directOpp;
			std::string pairedOpp;
			std::string directCode;
			bool cpActive = false;
			bool cpMyLock = false;
			bool cpPeerLock = false;
			bool cpIsRanked = false;
			int cpMySlot = 0;
			int cpWinSlot = -1;
			uint8_t cpPeerFid = 0xFF;
			uint8_t cpStageId = 0xFFu;
			uint8_t cpStageForm = 0u;
			std::string cpPeerName;
			int cpSecs = 0;
			bool pendingReenterSss = false;
			bool pendingBo3Next = false;
			bool postStrikeActive = false;
			int postStrikeWinSlot = -1;
			int postStrikeMySlot = 0;
			uint8_t postStrikeStageId = 0xFFu;
			uint8_t postStrikeStageForm = 0u;
			bool pendingPairedEntry = false;
			std::string rankedOppCopy;
			{
				std::lock_guard lk(g_mtx);
				inTwos = g_inTwosPartyMode;
				directConn = g_directPeerConnected;
				pairedRematch = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
				pendingPairedEntry = (g_pairedRematchState == PairedRematchState::PendingCssEntry ||
				                      g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
				pairedActive = pairedRematch || g_pairedCssPeerActive;
				pairedLocalReady = (pairedRematch && g_charPickMyLocked) || g_pairedCssLocalReady;
				directOpp = g_directOpponentName;
				pairedOpp = !g_pairedOpponentName.empty() ? g_pairedOpponentName : g_pairedCssOpponentName;
				rankedOppCopy = g_rankedOpponentName;
				directCode = g_activeConnectCode;
				cpActive = g_charPickActive;
				cpMyLock = g_charPickMyLocked;
				cpPeerLock = g_charPickPeerLocked;
				cpIsRanked = (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
				cpMySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
				cpWinSlot = g_charPickWinnerSlot;
				cpPeerFid = g_charPickPeerFighter;
				cpStageId = g_activeSetup.stageId;
				cpStageForm = g_activeSetup.stageForm;
				cpPeerName = g_charPickPeerName;
				pendingReenterSss = g_pendingReenterStageSelectAfterCss;
				pendingBo3Next = g_pendingBo3NextGame;
				postStrikeActive = g_postStrikeCharPick.active;
				postStrikeWinSlot = g_postStrikeCharPick.winnerSlot;
				postStrikeMySlot = std::clamp(g_postStrikeCharPick.handover.localSlot, 0, 7);
				postStrikeStageId = g_activeSetup.stageId;
				postStrikeStageForm = g_activeSetup.stageForm;
				if (cpActive && !pairedRematch)
				{
					cpSecs = ComputeCharPickSecondsLeft(std::chrono::steady_clock::now(), g_charPickDeadline);
					g_cssLastCharPickSecRendered = transientErr.empty() ? cpSecs : -1;
				}
				else
				{
					g_cssLastCharPickSecRendered = -1;
				}
			}
			const CssBo3TransitionDisplay pendingTrans = ResolveCssPendingTransitionDisplay(
				pendingReenterSss, pendingBo3Next, postStrikeActive, pendingPairedEntry);
			const bool rankedBlindNow = IsRankedOpponentNameMasked();
			const std::string shownCpPeerName = ResolveMaskedRankedPeerName(
				cpIsRanked, rankedBlindNow, cpPeerName, "opponent");
			const bool isTwosQueue = inTwos || (sm == BrawlOnlineCore::SearchMode::Twos);
			const char* modeTitle = isTwosQueue ? "Unranked 2v2"
				: ((sm == BrawlOnlineCore::SearchMode::Ranked) ? "Ranked"
				: ((sm == BrawlOnlineCore::SearchMode::Direct) ? "Direct" : "Unranked"));
			const RoomRulesConfig eff1v1 = Effective1v1Rules();
			char ruleBuf[48]{};
			std::snprintf(ruleBuf, sizeof(ruleBuf), "%u Stock | %u:00",
				static_cast<unsigned>(eff1v1.stocks), static_cast<unsigned>(eff1v1.timeMinutes));

			std::string btn08Line1 = ruleBuf;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				if (sm == BrawlOnlineCore::SearchMode::Ranked)
				{
					const auto rk = BrawlOnlineCore::GetRankedRankInfo();
					const float rating = (rk.state == 2u && rk.rating > 0.0f) ? rk.rating : acc.rankedRating;
					if (rating > 0.0f)
					{
						char ebuf[48]{};
						if (rk.state == 2u && rk.hasChange)
						{
							const int chg = static_cast<int>(rk.change >= 0.0f ? rk.change + 0.5f : rk.change - 0.5f);
							std::snprintf(ebuf, sizeof(ebuf), "ELO %d (%+d)", static_cast<int>(rating + 0.5f), chg);
						}
						else
						{
							std::snprintf(ebuf, sizeof(ebuf), "ELO %d", static_cast<int>(rating + 0.5f));
						}
						btn08Line1 = ebuf;
					}
					else
					{
						btn08Line1 = "ELO ????";
					}
				}
				else if (acc.loggedIn && !acc.connectCode.empty())
				{
					btn08Line1 = "Code: " + acc.connectCode;
				}
			}

			std::string btn08Line2;
			std::string bannerTxt;
			if (!transientErr.empty())
			{
				bannerTxt = transientErr;
				btn08Line2 = transientErr;
			}
			else if (pairedRematch)
			{
				const std::string oppLabel = !pairedOpp.empty() ? pairedOpp
					: (!cpPeerName.empty() ? cpPeerName : std::string("Opponent"));
				if (cpMyLock)
				{
					bannerTxt = "READY - WAITING ON " + oppLabel;
					btn08Line2 = "Ready!";
				}
				else
				{
					bannerTxt = "VS " + oppLabel + " - PRESS START";
					btn08Line2 = "vs " + oppLabel;
				}
			}
			else if (cpActive)
			{
				// Keep P2's dimmed empty slot (MmelChara_57) spotless during Ranked CharPick;
				// Smash4OverlayUi renders the restrained BrawlOnline-style status strip cleanly at bottom-center.
				const std::string cpStageHeader = (cpWinSlot >= 0 && cpStageId != 0u && cpStageId != 0xFFu)
					? Smash4StageHeaderName(cpStageId, cpStageForm)
					: std::string{};
				bannerTxt.clear();
				btn08Line2 = FormatCharPickHeaderLine2(
					cpMyLock, cpWinSlot, cpMySlot, cpPeerLock, cpSecs, cpStageHeader);
			}
			else if (pendingTrans == CssBo3TransitionDisplay::EnteringCharPick)
			{
				const std::string psStageHeader = (postStrikeWinSlot >= 0 && postStrikeStageId != 0u && postStrikeStageId != 0xFFu)
					? Smash4StageHeaderName(postStrikeStageId, postStrikeStageForm)
					: std::string{};
				bannerTxt.clear();
				btn08Line2 = FormatCharPickHeaderLine2(
					false, postStrikeWinSlot, postStrikeMySlot, false, kCharPickSeconds, psStageHeader);
			}
			else if (pendingTrans == CssBo3TransitionDisplay::EnteringStageSelect)
			{
				bannerTxt.clear();
				btn08Line2 = "Stage Select...";
			}
			else if (pendingTrans == CssBo3TransitionDisplay::EnteringPairedRematch)
			{
				const std::string oppLabel = !pairedOpp.empty() ? pairedOpp
					: (!rankedOppCopy.empty() ? rankedOppCopy : std::string("Opponent"));
				bannerTxt = "VS " + oppLabel + " - PRESS START";
				btn08Line2 = "vs " + oppLabel;
			}
			else if (pairedActive && pairedLocalReady)
			{
				const std::string& oppLabel = !pairedOpp.empty() ? pairedOpp : (!directOpp.empty() ? directOpp : std::string("opponent"));
				bannerTxt = "LOCKED - Waiting on " + oppLabel;
				btn08Line2 = "Waiting...";
			}
			else if (locked)
			{
				std::chrono::steady_clock::time_point startedAt{};
				{
					std::lock_guard lk(g_mtx);
					startedAt = g_searchStartedAt;
				}
				const uint32_t sec = (startedAt.time_since_epoch().count() > 0)
					? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - startedAt).count())
					: 0u;
				bannerTxt.clear();
				char s2buf[48]{};
				std::snprintf(s2buf, sizeof(s2buf), "Searching %u:%02u", sec / 60u, sec % 60u);
				btn08Line2 = s2buf;
			}
			else if (inTwos)
			{
				bannerTxt = "A ON P2: PARTNER CODE | START: QUEUE";
				btn08Line2 = "Press START";
			}
			else if (sm == BrawlOnlineCore::SearchMode::Direct)
			{
				const std::string directPill = FormatDirectCssStatusPill(directConn, directOpp, directCode);
				// Blank the pale native MmelChara_57 text when Smash4OverlayUi draws the crisp
				// high-contrast charcoal scrim pill for "DIRECT: <CODE> - START" over bright CSS skies.
				bannerTxt = !directPill.empty() ? std::string{} : std::string("PRESS START FOR CODE");
				btn08Line2 = FormatDirectCssHeaderLine2(directConn, directOpp, directCode);
			}
			else if (sm == BrawlOnlineCore::SearchMode::Unranked && pairedActive && !pairedOpp.empty())
			{
				bannerTxt = "PLAYING: " + pairedOpp + " - START";
				btn08Line2 = "vs " + pairedOpp;
			}
			else
			{
				bannerTxt = "PRESS START TO SEARCH";
				btn08Line2 = "Press START";
			}
			publishedHeaderLine1 = btn08Line1;
			publishedHeaderLine2 = btn08Line2;
			if (cssChromePlan.useNativeBtn08)
			{
				SetMsbtOverride("MmelChara_9", btn08Line2);
				SetMsbtOverride("MmelChara_10", btn08Line2);
				SetMsbtOverride("MmelRule_3", btn08Line1);
			}
			else
			{
				ClearMsbtOverride("MmelChara_9");
				ClearMsbtOverride("MmelChara_10");
				ClearMsbtOverride("MmelRule_3");
			}
			SetMsbtOverride("MmelRule_2", ruleBuf);
			SetMsbtOverride("MmelChara_4", ruleBuf);
			SetMsbtOverride("MmelChara_5", ruleBuf);
			const std::string fitted1v1Mode = FitHeaderModeLabel(modeTitle, cssHeaderMetrics.btn02TextW);
			SetMsbtOverride("MmelChara_36", fitted1v1Mode);
			SetMsbtOverride("MmelChara_37", fitted1v1Mode);
			SetMsbtOverride("MmelChara_38", fitted1v1Mode);
			const std::string p2PillText = (pairedRematch && !pairedOpp.empty()) ? pairedOpp
				: ((locked && !pairedActive) ? std::string("Searching...")
				: (inTwos ? std::string("A: Enter Code")
				: (isTwosQueue ? std::string("Searching...")
				: ((cpActive && (!cpPeerName.empty() || (cpIsRanked && rankedBlindNow))) ? shownCpPeerName
				: ((directConn && !directOpp.empty()) ? directOpp
				: ((pairedActive && !pairedOpp.empty()) ? pairedOpp
				: ((sm == BrawlOnlineCore::SearchMode::Direct)
					? (!directCode.empty() ? directCode : std::string("Direct 1v1"))
					: std::string("1v1 Opponent"))))))));
			SetMsbtOverride("MmelChara_46", p2PillText);
			SetMsbtOverride("MmelChara_57", bannerTxt);
			SetMsbtOverride("MmelChara_176", bannerTxt);
		}
		{
			std::lock_guard lk(g_mtx);
			g_cssHeaderLine1 = std::move(publishedHeaderLine1);
			g_cssHeaderLine2 = std::move(publishedHeaderLine2);
			g_cssLumenTextDirty = true;
			g_cssMsbtRefreshPending = false;
			g_cssHadTransientErrRendered = !transientErr.empty();
		}
	}

	void ClearOnlineCssMsbtOverrides()
	{
		ClearMsbtOverride("MmenPopup_button_1");
		ClearMsbtOverride("MmenPopup_button_2");
		ClearMsbtOverride("MmelChara_9");
		ClearMsbtOverride("MmelChara_10");
		ClearMsbtOverride("MmelRule_3");
		ClearMsbtOverride("MmelRule_2");
		ClearMsbtOverride("MmelChara_4");
		ClearMsbtOverride("MmelChara_5");
		ClearMsbtOverride("MmelChara_36");
		ClearMsbtOverride("MmelChara_37");
		ClearMsbtOverride("MmelChara_38");
		ClearMsbtOverride("MmelChara_46");
		ClearMsbtOverride("MmelChara_57");
		ClearMsbtOverride("MmelChara_176");
		std::lock_guard lk(g_mtx);
		g_cssBoundLumenTexts.clear();
		g_panelLumenBindings.clear();
		g_loggedCssTextCalls.clear();
		g_lastPanelNameText.fill({});
		g_lastPanelStatusText.fill({});
		g_activePanelWidgetSlot = -1;
		g_cssLastTeamModeApplied = -1;
		g_lastReportedRoomCoinFid = 0xFF;
		g_lastReportedRoomCoinCid = 0;
		g_lastReportedRoomCoinPlaced = false;
		g_lastReportedRoomReady = false;
		g_cssLumenTextDirty = false;
		g_cssMsbtRefreshPending = false;
		g_cssReadyBannerShown = false;
		g_cssLastSearchSecRendered = UINT32_MAX;
		g_cssLastCharPickSecRendered = -1;
		g_cssHadTransientErrRendered = false;
		g_roomOptHasTeams = false;
		g_roomOptHasVis = false;
		g_cssLastRoomRenderKey.clear();
		g_cssLastRankedRenderKey.clear();
	}

	static bool IsGuestKpadSlotReady(int32_t padSlot) noexcept
	{
		if (!IsRetailPadSlotKpad(padSlot))
			return true;
		return padscore::IsGuestWpadChannelConnected(static_cast<uint32_t>(padSlot - 2));
	}

	static void WriteCssPadSlotsToGuestWithPad(int localSlot, int32_t overridePadSlot, bool slotAlreadyHuman) noexcept
	{
		SeedInitialLocalPadSourceIfUnchosen();
		const LocalOnlinePadBinding activePad = LoadLocalOnlinePadBinding();
		auto padSlots = BuildOnlineCssEntryPadSlots(
			localSlot, slotAlreadyHuman, activePad.source, activePad.gcPort, activePad.kpadChannel);
		if (slotAlreadyHuman && localSlot >= 0 && localSlot < 8 && overridePadSlot >= 0 && overridePadSlot < 26)
			padSlots[static_cast<size_t>(localSlot)] = static_cast<uint8_t>(overridePadSlot);
		if (slotAlreadyHuman && localSlot >= 0 && localSlot < 8)
		{
			const int32_t rawSlot = static_cast<int32_t>(padSlots[static_cast<size_t>(localSlot)]);
			padSlots[static_cast<size_t>(localSlot)] = static_cast<uint8_t>(
				ResolveSafeCssEntryPadSlot(rawSlot, IsGuestKpadSlotReady(rawSlot)));
		}
		ForGloryOnline::Hygiene::WriteAllCssPadSlotTables(
			kVaAppState, kVaCssSelectionBlock, kCssPadSlotsOff, padSlots,
			[](uint32_t va, uint8_t val) noexcept {
				if (memory_isAddressRangeAccessible(va, 1u))
					WriteU8(va, val);
			});
	}

	void WriteCssPadSlotsToGuest(int localSlot, bool slotAlreadyHuman) noexcept
	{
		WriteCssPadSlotsToGuestWithPad(localSlot, -1, slotAlreadyHuman);
	}

	void ClearCssPadSlotsToGuest() noexcept
	{
		WriteCssPadSlotsToGuestWithPad(-1, -1, false);
	}

	bool HasActiveLocalCssSubWidget() noexcept
	{
		uint32_t cssThis = 0u;
		{
			std::lock_guard lk(g_mtx);
			cssThis = g_cssSceneThis;
		}
		if (cssThis < 0x10000000u || !memory_isAddressRangeAccessible(cssThis + 0x18Cu, 32u))
			return false;
		for (uint32_t i = 0u; i < 8u; ++i)
		{
			if (ReadBE32(cssThis + 0x18Cu + i * 4u) != 0u)
				return true;
		}
		return false;
	}

	bool IsCssSubDialogOpenForSlot(int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 8)
			return false;
		uint32_t cssThis = 0u;
		{
			std::lock_guard lk(g_mtx);
			cssThis = g_cssSceneThis;
		}
		const uint32_t slotSubVa = cssThis + 0x18Cu + static_cast<uint32_t>(slotIdx) * 4u;
		if (cssThis < 0x10000000u || !memory_isAddressRangeAccessible(slotSubVa, 4u))
			return false;
		return ReadBE32(slotSubVa) != 0u;
	}

	static void EnsureOnlineCssUiInputActionMasks(uint32_t cssThis) noexcept
	{
		if (cssThis < 0x10000000u || g_nativePopupOpen.load(std::memory_order_acquire) ||
		    g_inNativeRuleFlow.load(std::memory_order_acquire))
		{
			return;
		}
		bool anySubDialogOpen = false;
		if (memory_isAddressRangeAccessible(cssThis + 0x18Cu, 32u))
		{
			for (uint32_t i = 0u; i < 8u; ++i)
			{
				if (ReadBE32(cssThis + 0x18Cu + i * 4u) != 0u)
				{
					anySubDialogOpen = true;
					break;
				}
			}
		}
		if (anySubDialogOpen)
			return;
		if (!memory_isAddressRangeAccessible(kVaUiManagerGlobalPtr, 4u))
			return;
		const uint32_t uiMgr = ReadBE32(kVaUiManagerGlobalPtr);
		if (uiMgr < 0x10000000u || !memory_isAddressRangeAccessible(uiMgr, 4u))
			return;
		const uint32_t uiInput = ReadBE32(uiMgr);
		if (uiInput < 0x10000000u || !memory_isAddressRangeAccessible(uiInput + 0x08u, 4u))
			return;
		const uint32_t actionMasks = ReadBE32(uiInput + 0x08u);
		if (actionMasks < 0x10000000u || !memory_isAddressRangeAccessible(actionMasks, 8u))
			return;
		const uint32_t curConfirm = ReadBE32(actionMasks + 0x00u);
		const uint32_t curCancel = ReadBE32(actionMasks + 0x04u);
		if (ShouldNormalizeCssUiInputActionMasks(true, false, false, false, curConfirm, curCancel))
		{
			WriteBE32(actionMasks + 0x00u, kCssUiActionMaskConfirm);
			WriteBE32(actionMasks + 0x04u, kCssUiActionMaskCancel);
			cemuLog_log(LogType::Force,
				"[Smash4OnlineUI] Restored CSS UiInput actionMasks (confirm 0x{:x}->0x{:x}, cancel 0x{:x}->0x{:x})",
				curConfirm, kCssUiActionMaskConfirm, curCancel, kCssUiActionMaskCancel);
		}
	}

	static uint32_t ReadCursorPtrForSlot(int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 8)
			return 0u;
		if (!memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
			return 0u;
		const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
		if (cursorMgr < 0x10000000u || !memory_isAddressRangeAccessible(cursorMgr, 0x34u))
			return 0u;
		const uint32_t cursorCount = ReadBE32(cursorMgr + 0x00u);
		if (static_cast<uint32_t>(slotIdx) >= cursorCount)
			return 0u;
		const uint32_t curPtr = ReadBE32(cursorMgr + 0x14u + static_cast<uint32_t>(slotIdx) * 4u);
		return (curPtr >= 0x10000000u) ? curPtr : 0u;
	}

	static uint32_t ReadCoinPtrForSlot(int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 8)
			return 0u;
		if (!memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
			return 0u;
		const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
		if (cursorMgr < 0x10000000u || !memory_isAddressRangeAccessible(cursorMgr, 0x54u))
			return 0u;
		const uint32_t coinCount = ReadBE32(cursorMgr + 0x04u);
		if (static_cast<uint32_t>(slotIdx) >= coinCount)
			return 0u;
		const uint32_t coinPtr = ReadBE32(cursorMgr + 0x34u + static_cast<uint32_t>(slotIdx) * 4u);
		return (coinPtr >= 0x10000000u) ? coinPtr : 0u;
	}

	// Mirrors retail cross_f.rpx CssCoin::isVisible (0x028A331C -> 0x0311287C -> 0x032FF640/668 -> 0x03426498).
	static bool IsLocalCoinVisibleForSlot(int slotIdx) noexcept
	{
		const uint32_t coin = ReadCoinPtrForSlot(slotIdx);
		if (coin == 0u || !memory_isAddressRangeAccessible(coin, 4u))
			return false;
		const uint32_t model = ReadBE32(coin + 0x00u);
		if (model < 0x10000000u || !memory_isAddressRangeAccessible(model + 0x08u, 12u))
			return false;
		if (ReadBE32(model + 0x08u) == 0xFFFFFFFFu)
			return false;
		const uint32_t inner = ReadBE32(model + 0x10u);
		if (inner < 0x10000000u || !memory_isAddressRangeAccessible(inner + 0x7DBu, 1u))
			return false;
		return ReadU8(inner + 0x7DBu) != 0u;
	}

	// Mirrors retail cross_f.rpx CursorManager::syncFromCssSelectionBlock (0x0289FD28) pad-slot visibility gate.
	static bool IsLocalPadSlotBoundForSlot(int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 8)
			return false;
		const uint32_t padSlotVa = kVaCssSelectionBlock + kCssPadSlotsOff + static_cast<uint32_t>(slotIdx);
		if (!memory_isAddressRangeAccessible(padSlotVa, 1u))
			return false;
		return ReadU8(padSlotVa) != 0xFFu;
	}

	static int32_t ReadActiveCursorBoundPadSlot(int slotIdx) noexcept
	{
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		if (cur == 0u || !memory_isAddressRangeAccessible(cur, 0x3Cu))
			return -1;
		if (ReadBE32(cur + 0x04u) == 0u)
			return -1;
		const int32_t ps = static_cast<int32_t>(ReadBE32(cur + 0x38u));
		return (ps >= 0 && ps < 26) ? ps : -1;
	}

	static bool IsLocalHeldCoinMatchedForSlot(int slotIdx) noexcept
	{
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		const uint32_t expectedCoin = ReadCoinPtrForSlot(slotIdx);
		if (cur == 0u || expectedCoin == 0u || !memory_isAddressRangeAccessible(cur + 0x20u, 4u))
			return false;
		return ReadBE32(cur + 0x20u) == expectedCoin;
	}

	bool IsLocalCoinHeldInHandForSlot(int slotIdx) noexcept
	{
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		if (cur == 0u || !memory_isAddressRangeAccessible(cur + 0x20u, 4u))
			return false;
		return ReadBE32(cur + 0x20u) != 0u;
	}

	bool IsLocalCoinHeldInHand() noexcept
	{
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
		}
		int slotIdx = 0;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			slotIdx = ResolveLocalCssCursorIdx(true, rm.localSlot);
		}
		return IsLocalCoinHeldInHandForSlot(slotIdx);
	}

	bool IsLocalCursorActiveForSlot(int slotIdx) noexcept
	{
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		if (cur == 0u || !memory_isAddressRangeAccessible(cur + 0x04u, 4u))
			return false;
		return ReadBE32(cur + 0x04u) != 0u;
	}

	bool TryReadLocalCssCursorPos(float& outX, float& outY) noexcept
	{
		bool onCss = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			onCss = g_onCssLive;
			inRoom = g_inRoomSessionMode;
		}
		if (!onCss)
			return false;
		int slotIdx = 0;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			slotIdx = ResolveLocalCssCursorIdx(true, rm.localSlot);
		}
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		if (cur < 0x10000000u || !memory_isAddressRangeAccessible(cur, 0x24u))
			return false;
		if (ReadBE32(cur + 0x04u) == 0u)
			return false;
		const uint32_t stateObj = ReadBE32(cur + 0x1Cu);
		if (stateObj < 0x10000000u || !memory_isAddressRangeAccessible(stateObj + 0x78u, 8u))
			return false;
		const float x = ReadBEFloat(stateObj + 0x78u);
		const float y = ReadBEFloat(stateObj + 0x7Cu);
		if (!std::isfinite(x) || !std::isfinite(y))
			return false;
		outX = x;
		outY = y;
		return true;
	}

#if defined(ENABLE_4GLORY_PLUGIN)
	namespace
	{
		std::atomic<uint32_t> s_offlineCssSfxCode{ 0u };

		bool TryReadCssCursorPosForSlot(int slotIdx, float& outX, float& outY) noexcept
		{
			const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
			if (cur < 0x10000000u || !memory_isAddressRangeAccessible(cur, 0x24u))
				return false;
			if (ReadBE32(cur + 0x04u) == 0u)
				return false;
			const uint32_t stateObj = ReadBE32(cur + 0x1Cu);
			if (stateObj < 0x10000000u || !memory_isAddressRangeAccessible(stateObj + 0x78u, 8u))
				return false;
			const float x = ReadBEFloat(stateObj + 0x78u);
			const float y = ReadBEFloat(stateObj + 0x7Cu);
			if (!std::isfinite(x) || !std::isfinite(y))
				return false;
			outX = x;
			outY = y;
			return true;
		}

		bool IsCssSubDialogOpenOnSceneForSlot(uint32_t cssThis, int slotIdx) noexcept
		{
			if (cssThis < 0x10000000u || slotIdx < 0 || slotIdx >= 8)
				return false;
			const uint32_t slotSubVa = cssThis + 0x18Cu + static_cast<uint32_t>(slotIdx) * 4u;
			if (!memory_isAddressRangeAccessible(slotSubVa, 4u))
				return false;
			return ReadBE32(slotSubVa) != 0u;
		}

		int32_t ReadCursorBoundPadSlotForSlot(int slotIdx) noexcept
		{
			const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
			if (cur < 0x10000000u || !memory_isAddressRangeAccessible(cur, 0x3Cu))
				return -1;
			if (ReadBE32(cur + 0x04u) == 0u)
				return -1;
			const int32_t ps = static_cast<int32_t>(ReadBE32(cur + 0x38u));
			return (ps >= 0 && ps < 26) ? ps : -1;
		}

		float ReadOfflineCssPanelCenterNormX(int slotIdx) noexcept
		{
			if (slotIdx < 0 || slotIdx >= 8)
				return -1.0f;
			if (!memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
				return -1.0f;
			const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
			const uint32_t posVa = cursorMgr + 0x54u + static_cast<uint32_t>(slotIdx) * 8u;
			if (cursorMgr < 0x10000000u || !memory_isAddressRangeAccessible(posVa, 8u))
				return -1.0f;
			const float px = ReadBEFloat(posVa);
			if (!std::isfinite(px) || px < 40.0f || px > (kCssLumenCanvasWidth - 40.0f))
				return -1.0f;
			return px / kCssLumenCanvasWidth;
		}

		void SyncOfflineCssMiiSpecialsAtomicsLocked() noexcept
		{
			const bool sceneActive =
				!g_onlineCssSession &&
				g_offlineCssSceneKind != OfflineCssSceneKind::None &&
				g_offlineCssSceneThis != 0u &&
				!g_inMeleeScene.load(std::memory_order_acquire) &&
				!g_inNativeRuleFlow.load(std::memory_order_acquire) &&
				!g_nativePopupOpen.load(std::memory_order_acquire) &&
				g_codePrompt == CodePromptKind::None;

			bool anyPicker = false;
			bool anyBadge = false;
			const int maxSlots = sceneActive ? MaxOfflineMiiSpecialsSlots(g_offlineCssSceneKind) : 0;
			for (int s = 0; s < maxSlots; ++s)
			{
				const auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(s)];
				const bool show = ShouldShowOfflineCssMiiSpecialsPill(
					g_offlineCssSceneKind, s, g_onlineCssSession,
					g_inMeleeScene.load(std::memory_order_acquire),
					g_inNativeRuleFlow.load(std::memory_order_acquire),
					g_nativePopupOpen.load(std::memory_order_acquire),
					g_codePrompt, sl.liveSlotKind, sl.coinPlaced, sl.liveFighterId, sl.subDialogOpen);
				if (show)
				{
					anyBadge = true;
					if (sl.picker.open)
						anyPicker = true;
				}
			}
			g_offlineCssMiiActive.store(sceneActive, std::memory_order_release);
			g_offlineCssMiiHasVisibleBadge.store(anyBadge, std::memory_order_release);
			g_offlineCssAnyPickerOpen.store(anyPicker, std::memory_order_release);
		}

		void SyncOfflineCssMiiSpecialsForSlot(int slotIdx,
		                                      uint8_t slotKind,
		                                      bool coinPlaced,
		                                      uint8_t liveFid,
		                                      bool subDialogOpen,
		                                      int32_t boundPadSlot,
		                                      float panelCenterNormX) noexcept
		{
			if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= kMaxOfflineMiiSpecialsSlots)
				return;

			{
				std::lock_guard lk(g_mtx);
				auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)];
				sl.liveSlotKind = slotKind;
				sl.liveFighterId = liveFid;
				sl.coinPlaced = coinPlaced;
				sl.subDialogOpen = subDialogOpen;
				sl.boundPadSlot = boundPadSlot;
				if (panelCenterNormX >= 0.04f && panelCenterNormX <= 0.96f)
					sl.panelCenterNormX = panelCenterNormX;
				if (slotKind != 2u || !IsMiiUiFighter(liveFid))
				{
					if (sl.override.active || sl.override.fighter_id != 0xFFu ||
					    sl.baselineLoaded || sl.picker.open || sl.picker.handHoveredBadge ||
					    !sl.pendingEvents.empty())
					{
						sl.override.clear();
						sl.activeCreateIdHex.clear();
						sl.picker.Reset();
						sl.guestWritePending = false;
						sl.baselineLoaded = false;
						sl.pendingEvents.clear();
					}
					return;
				}
				if (!coinPlaced || subDialogOpen)
				{
					(void)CloseCssMiiSpecialsPickerAndClearQueue(sl.picker, sl.pendingEvents);
					return;
				}
			}

			EnsureMiiSpecialsPrefsLoaded();

			uint32_t liveMiiSlot = kMiiSlotInvalid;
			const uint32_t slotVa = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride + 0x18u + 0x40u;
			if (memory_isAddressRangeAccessible(slotVa, 4u))
				liveMiiSlot = ReadBE32(slotVa);
			const uint32_t normSlot = (liveMiiSlot < smash4_online::kMiiFighterSlotCount)
				? liveMiiSlot
				: static_cast<uint32_t>(liveFid - 1u);

			bool selectionChanged = false;
			bool needBaselineLoad = false;
			bool needGuestWrite = false;
			std::array<uint8_t, 4> guestWriteSpecials{ 0u, 0u, 0u, 0u };
			{
				std::lock_guard lk(g_mtx);
				auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)];
				selectionChanged =
					(sl.override.fighter_id != liveFid) ||
					(sl.override.mii_save_slot != normSlot);
				if (selectionChanged || !sl.baselineLoaded)
				{
					needBaselineLoad = true;
				}
				else if (sl.override.active)
				{
					guestWriteSpecials = smash4_online::clamp_mii_specials(sl.override.specials);
					if (sl.guestWritePending)
					{
						sl.guestWritePending = false;
						needGuestWrite = true;
					}
					else
					{
						const uint32_t spVa = kVaCssSelectionBlock +
							static_cast<uint32_t>(slotIdx) * kCssSlotStride + 0x18u + 0x0Cu;
						if (memory_isAddressRangeAccessible(spVa, 4u))
						{
							for (size_t i = 0u; i < 4u; ++i)
							{
								if (ReadU8(spVa + static_cast<uint32_t>(i)) != guestWriteSpecials[i])
								{
									needGuestWrite = true;
									break;
								}
							}
						}
					}
				}
			}

			if (needBaselineLoad)
			{
				std::array<uint8_t, 4> baselineSpecials{ 0u, 0u, 0u, 0u };
				std::string createIdHex;
				// Strictly read-only baseline read from live SaveData (never modifies system_data.bin).
				(void)ForGloryOnline::Extensions::ReadSystemDataMiiBaseline(
					liveFid, normSlot, baselineSpecials, createIdHex);
				const uint8_t cls = smash4_online::mii_class_from_ui_fighter_id(liveFid);

				std::lock_guard lk(g_mtx);
				auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)];
				const bool stillSelectionChanged =
					(sl.override.fighter_id != liveFid) ||
					(sl.override.mii_save_slot != normSlot);
				std::array<uint8_t, 4> savedPref{ 0u, 0u, 0u, 0u };
				const bool hasPref = !createIdHex.empty() &&
					smash4_online::find_mii_specials_pref(
						g_miiSpecialsPrefs, cls, createIdHex, savedPref, normSlot, &baselineSpecials);
				const bool shouldApply = sl.override.sync_selection(
					true, liveFid, normSlot, baselineSpecials, hasPref ? &savedPref : nullptr);
				sl.activeCreateIdHex = std::move(createIdHex);
				sl.activeBaselineSpecials = baselineSpecials;
				sl.baselineLoaded = true;
				if (selectionChanged || stillSelectionChanged)
				{
					sl.picker.Reset();
					sl.pendingEvents.clear();
				}
				sl.guestWritePending = false;
				if (shouldApply)
				{
					needGuestWrite = true;
					guestWriteSpecials = smash4_online::clamp_mii_specials(sl.override.specials);
				}
			}

			if (needGuestWrite)
			{
				WriteCssMiiSpecialsToGuestSlot(static_cast<uint32_t>(slotIdx), guestWriteSpecials);
			}
		}

		void ApplyOfflineCssMiiSpecialsStepOutcome(int slotIdx,
		                                           uint8_t liveFid,
		                                           const CssMiiSpecialsPickerStepResult& step) noexcept
		{
			if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= kMaxOfflineMiiSpecialsSlots)
				return;
			switch (step.action)
			{
			case CssMiiSpecialsPickerAction::Open:
				s_offlineCssSfxCode.store(1u, std::memory_order_release);
				return;
			case CssMiiSpecialsPickerAction::Close:
				s_offlineCssSfxCode.store(step.closedByCancelB ? 2u : 1u, std::memory_order_release);
				return;
			case CssMiiSpecialsPickerAction::HoverEnter:
				s_offlineCssSfxCode.store(kPracticeCancelTickSeCode, std::memory_order_release);
				return;
			case CssMiiSpecialsPickerAction::MoveRow:
			{
				{
					std::lock_guard lk(g_mtx);
					g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)].override.focused_slot =
						static_cast<uint8_t>(step.rowIdx & 3u);
				}
				s_offlineCssSfxCode.store(kPracticeCancelTickSeCode, std::memory_order_release);
				return;
			}
			case CssMiiSpecialsPickerAction::CycleMove:
			{
				if (step.cycleDelta == 0 || Rollback::IsSessionRunning() || Rollback::IsResimulating())
					return;
				bool needSync = false;
				{
					std::lock_guard lk(g_mtx);
					const auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)];
					needSync = !sl.baselineLoaded || sl.override.fighter_id != liveFid;
				}
				if (needSync)
				{
					const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride;
					const uint8_t kind = memory_isAddressRangeAccessible(sb + 0x1Eu, 1u) ? ReadU8(sb + 0x1Eu) : 0u;
					SyncOfflineCssMiiSpecialsForSlot(
						slotIdx, kind, true, liveFid, false,
						ReadCursorBoundPadSlotForSlot(slotIdx),
						ReadOfflineCssPanelCenterNormX(slotIdx));
				}

				bool mutated = false;
				std::array<uint8_t, 4> newSpecials{ 0u, 0u, 0u, 0u };
				std::string onlineDirCopy;
				smash4_online::MiiSpecialsPrefs prefsCopy{};
				bool shouldPersist = false;
				{
					std::lock_guard lk(g_mtx);
					auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)];
					mutated = sl.override.cycle_slot(
						static_cast<uint8_t>(step.rowIdx & 3u), step.cycleDelta, true, false);
					if (mutated)
					{
						sl.picker.focusedRow = static_cast<uint8_t>(sl.override.focused_slot & 3u);
						newSpecials = smash4_online::clamp_mii_specials(sl.override.specials);
						sl.guestWritePending = true;
						const uint8_t cls = smash4_online::mii_class_from_ui_fighter_id(liveFid);
						if (!sl.activeCreateIdHex.empty() &&
						    smash4_online::upsert_mii_specials_pref(
						        g_miiSpecialsPrefs, cls, sl.activeCreateIdHex, newSpecials,
						        sl.override.mii_save_slot, &sl.activeBaselineSpecials) &&
						    !g_onlineDir.empty())
						{
							onlineDirCopy = g_onlineDir;
							prefsCopy = g_miiSpecialsPrefs;
							shouldPersist = true;
						}
					}
					SyncOfflineCssMiiSpecialsAtomicsLocked();
				}
				if (mutated)
				{
					WriteCssMiiSpecialsToGuestSlot(static_cast<uint32_t>(slotIdx), newSpecials);
					if (shouldPersist)
					{
						(void)smash4_online::save_mii_specials_prefs_file(
							std::filesystem::path(onlineDirCopy), prefsCopy);
					}
					s_offlineCssSfxCode.store(kPracticeCancelTickSeCode, std::memory_order_release);
				}
				return;
			}
			case CssMiiSpecialsPickerAction::None:
			default:
				return;
			}
		}
	} // namespace

	bool IsAnyOfflineCssMiiSpecialsPickerOpenLocked() noexcept
	{
		if (g_onlineCssSession || g_offlineCssSceneKind == OfflineCssSceneKind::None)
			return false;
		const int maxSlots = MaxOfflineMiiSpecialsSlots(g_offlineCssSceneKind);
		for (int s = 0; s < maxSlots; ++s)
		{
			if (g_offlineCssMiiSlots[static_cast<size_t>(s)].picker.open)
				return true;
		}
		return false;
	}

	void ClearOfflineCssMiiSpecialsRuntimeLocked(uint32_t cssThis) noexcept
	{
		if (cssThis != 0u && g_offlineCssSceneThis != 0u && g_offlineCssSceneThis != cssThis)
			return;
		g_offlineCssSceneKind = OfflineCssSceneKind::None;
		g_offlineCssSceneThis = 0u;
		g_offlineCssHasTeamFlag = false;
		for (auto& sl : g_offlineCssMiiSlots)
		{
			(void)CloseCssMiiSpecialsPickerAndClearQueue(sl.picker, sl.pendingEvents);
			sl.coinPlaced = false;
			sl.subDialogOpen = false;
			sl.boundPadSlot = -1;
		}
		s_offlineCssSfxCode.store(0u, std::memory_order_release);
		g_offlineCssMiiActive.store(false, std::memory_order_release);
		g_offlineCssMiiHasVisibleBadge.store(false, std::memory_order_release);
		g_offlineCssAnyPickerOpen.store(false, std::memory_order_release);
	}

	void ResetAllOfflineCssMiiSpecialsLocked() noexcept
	{
		ClearOfflineCssMiiSpecialsRuntimeLocked(0u);
		for (auto& sl : g_offlineCssMiiSlots)
		{
			sl.override.clear();
			sl.activeCreateIdHex.clear();
			sl.baselineLoaded = false;
			sl.guestWritePending = false;
			sl.liveFighterId = 0xFFu;
			sl.liveSlotKind = 0u;
			sl.panelCenterNormX = -1.0f;
		}
	}

	int FindOfflineCssMiiSlotForPad(int32_t padSlot,
	                                OfflineCssSceneKind& outSceneKind,
	                                bool& outHasTeamFlag,
	                                uint8_t& outSlotKind,
	                                bool& outCoinPlaced,
	                                uint8_t& outLiveFid,
	                                bool& outSubDialogOpen,
	                                bool& outPickerOpen,
	                                float& outPanelCenterNormX) noexcept
	{
		outSceneKind = OfflineCssSceneKind::None;
		outHasTeamFlag = false;
		outSlotKind = 0u;
		outCoinPlaced = false;
		outLiveFid = 0xFFu;
		outSubDialogOpen = false;
		outPickerOpen = false;
		outPanelCenterNormX = -1.0f;
		if (padSlot < 0 || !g_offlineCssMiiActive.load(std::memory_order_acquire))
			return -1;
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession || g_offlineCssSceneKind == OfflineCssSceneKind::None)
			return -1;
		const int maxSlots = MaxOfflineMiiSpecialsSlots(g_offlineCssSceneKind);
		for (int s = 0; s < maxSlots; ++s)
		{
			const auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(s)];
			if (sl.boundPadSlot == padSlot)
			{
				outSceneKind = g_offlineCssSceneKind;
				outHasTeamFlag = g_offlineCssHasTeamFlag;
				outSlotKind = sl.liveSlotKind;
				outCoinPlaced = sl.coinPlaced;
				outLiveFid = sl.liveFighterId;
				outSubDialogOpen = sl.subDialogOpen;
				outPickerOpen = sl.picker.open;
				outPanelCenterNormX = sl.panelCenterNormX;
				return s;
			}
		}
		return -1;
	}

	bool IsOfflineCssCursorOverMiiSpecialsBadge(int slotIdx,
	                                            OfflineCssSceneKind sceneKind,
	                                            bool hasTeamFlagTopLeft,
	                                            float panelCenterNormX) noexcept
	{
		if (sceneKind == OfflineCssSceneKind::None ||
		    slotIdx < 0 || slotIdx >= MaxOfflineMiiSpecialsSlots(sceneKind))
		{
			return false;
		}
		float handX = 0.0f;
		float handY = 0.0f;
		return TryReadCssCursorPosForSlot(slotIdx, handX, handY) &&
			HitTestOfflineCssMiiSpecialsBadgeByLumenCursor(
				sceneKind, slotIdx, handX, handY, hasTeamFlagTopLeft, panelCenterNormX);
	}

	void CloseOfflineCssMiiSpecialsPickerForSlot(int slotIdx) noexcept
	{
		if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= kMaxOfflineMiiSpecialsSlots)
			return;
		std::lock_guard lk(g_mtx);
		auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)];
		if (CloseCssMiiSpecialsPickerAndClearQueue(sl.picker, sl.pendingEvents))
			SyncOfflineCssMiiSpecialsAtomicsLocked();
	}

	CssMiiSpecialsPickerStepResult HandleOfflineCssMiiSpecialsControllerInput(
		int slotIdx,
		uint8_t liveFid,
		bool coinPlaced,
		bool canEdit,
		bool cursorOverBadge,
		uint32_t edgePress,
		uint32_t dirStep) noexcept
	{
		CssMiiSpecialsPickerStepResult step{};
		if (!canEdit || !coinPlaced || !IsMiiUiFighter(liveFid) ||
		    slotIdx < 0 || static_cast<size_t>(slotIdx) >= kMaxOfflineMiiSpecialsSlots ||
		    Rollback::IsSessionRunning() || Rollback::IsResimulating())
		{
			CloseOfflineCssMiiSpecialsPickerForSlot(slotIdx);
			return step;
		}
		{
			std::lock_guard lk(g_mtx);
			auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)];
			step = sl.picker.StepController(
				true, cursorOverBadge, edgePress, dirStep, sl.override.focused_slot);
			SyncOfflineCssMiiSpecialsAtomicsLocked();
		}
		ApplyOfflineCssMiiSpecialsStepOutcome(slotIdx, liveFid, step);
		return step;
	}

	void TickOfflineCssMiiSpecialsOnCssUpdate(PoyoBridge::GuestHookContext& ctx, uint32_t cssThis) noexcept
	{
		if (Rollback::IsResimulating())
			return;
		if (cssThis < 0x10000000u ||
		    Rollback::IsSessionRunning() ||
		    Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled())
		{
			std::lock_guard lk(g_mtx);
			ResetAllOfflineCssMiiSpecialsLocked();
			return;
		}

		uint32_t cssVtbl = 0u;
		if (memory_isAddressRangeAccessible(cssThis + 0x54u, 4u))
			cssVtbl = ReadBE32(cssThis + 0x54u);

		std::string curSceneSnap;
		bool isOnline = false;
		CodePromptKind promptNow = CodePromptKind::None;
		{
			std::lock_guard lk(g_mtx);
			curSceneSnap = g_currentScene;
			isOnline = g_onlineCssSession;
			promptNow = g_codePrompt;
		}
		if (isOnline)
			return;

		const OfflineCssSceneKind sceneKind = ClassifyOfflineCssScene(curSceneSnap, cssVtbl);
		if (sceneKind == OfflineCssSceneKind::None)
		{
			// Unsupported CSS subclass (e.g. Classic, All-Star, Stadium, Smash Tour): clear all
			// cached overrides so Local Smash / Training selections never bleed into other modes.
			std::lock_guard lk(g_mtx);
			ResetAllOfflineCssMiiSpecialsLocked();
			return;
		}
		const bool inMelee = g_inMeleeScene.load(std::memory_order_acquire);
		const bool inRuleFlow = g_inNativeRuleFlow.load(std::memory_order_acquire);
		const bool nativePopup = g_nativePopupOpen.load(std::memory_order_acquire);
		if (inMelee || inRuleFlow || nativePopup || promptNow != CodePromptKind::None)
		{
			std::lock_guard lk(g_mtx);
			ClearOfflineCssMiiSpecialsRuntimeLocked(0u);
			return;
		}

		const bool teamBattle = (sceneKind != OfflineCssSceneKind::Training) &&
			memory_isAddressRangeAccessible(kVaCssSelectionBlock + 0x458u, 1u) &&
			(ReadU8(kVaCssSelectionBlock + 0x458u) != 0u);
		{
			std::lock_guard lk(g_mtx);
			g_offlineCssSceneKind = sceneKind;
			g_offlineCssSceneThis = cssThis;
			g_offlineCssHasTeamFlag = teamBattle;
		}

		if (const uint32_t sfx = s_offlineCssSfxCode.exchange(0u, std::memory_order_acq_rel); sfx != 0u)
			PlayUiSfx(ctx, sfx);

		const int maxSlots = MaxOfflineMiiSpecialsSlots(sceneKind);
		for (int s = 0; s < maxSlots; ++s)
		{
			const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(s) * kCssSlotStride;
			if (!memory_isAddressRangeAccessible(sb + 0x18u, 0x44u))
				continue;
			const uint8_t slotKind = ReadU8(sb + 0x1Eu);
			const uint8_t liveFid = ReadU8(sb + 0x18u + 0x02u);
			const uint8_t holderSlot = ReadU8(sb + 0x18u + 0x03u);
			const bool heldInHand = IsLocalCoinHeldInHandForSlot(s) || (holderSlot != 0xFFu);
			const bool coinPlaced = (slotKind == 2u) && IsMiiUiFighter(liveFid) && !heldInHand;
			const bool subDialogOpen = IsCssSubDialogOpenOnSceneForSlot(cssThis, s);
			const int32_t boundPadSlot = ReadCursorBoundPadSlotForSlot(s);
			const float panelCenterNormX = ReadOfflineCssPanelCenterNormX(s);

			SyncOfflineCssMiiSpecialsForSlot(
				s, slotKind, coinPlaced, liveFid, subDialogOpen, boundPadSlot, panelCenterNormX);

			std::vector<PendingCssMiiSpecialsUiEvent> pending;
			float resolvedCenterNormX = panelCenterNormX;
			{
				std::lock_guard lk(g_mtx);
				auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(s)];
				if (!sl.pendingEvents.empty())
					pending.swap(sl.pendingEvents);
				resolvedCenterNormX = sl.panelCenterNormX;
			}

			const bool canProcess = CanProcessOfflineCssMiiSpecialsInput(
				sceneKind, s, false, inMelee, inRuleFlow, nativePopup, promptNow,
				slotKind, coinPlaced, liveFid, subDialogOpen,
				Rollback::IsSessionRunning(), Rollback::IsResimulating());
			if (!canProcess)
			{
				std::lock_guard lk(g_mtx);
				auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(s)];
				(void)CloseCssMiiSpecialsPickerAndClearQueue(sl.picker, sl.pendingEvents);
				continue;
			}

			const bool cursorOverBadge = IsOfflineCssCursorOverMiiSpecialsBadge(
				s, sceneKind, teamBattle, resolvedCenterNormX);
			bool hoverEntered = false;
			{
				std::lock_guard lk(g_mtx);
				hoverEntered = g_offlineCssMiiSlots[static_cast<size_t>(s)].picker.UpdateHandHover(
					true, cursorOverBadge);
			}
			if (hoverEntered)
				s_offlineCssSfxCode.store(kPracticeCancelTickSeCode, std::memory_order_release);

			for (const auto& ev : pending)
			{
				CssMiiSpecialsPickerStepResult step{};
				{
					std::lock_guard lk(g_mtx);
					auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(s)];
					step = sl.picker.StepUiEvent(
						true, ev.kind, ev.rowIdx, static_cast<int>(ev.delta), sl.override.focused_slot);
				}
				ApplyOfflineCssMiiSpecialsStepOutcome(s, liveFid, step);
			}
		}

		// Clear inactive trailing slots (e.g., slots 1..3 in Training Mode).
		{
			std::lock_guard lk(g_mtx);
			for (size_t s = static_cast<size_t>(maxSlots); s < kMaxOfflineMiiSpecialsSlots; ++s)
			{
				auto& sl = g_offlineCssMiiSlots[s];
				(void)CloseCssMiiSpecialsPickerAndClearQueue(sl.picker, sl.pendingEvents);
				sl.override.clear();
				sl.activeCreateIdHex.clear();
				sl.baselineLoaded = false;
				sl.guestWritePending = false;
				sl.coinPlaced = false;
				sl.subDialogOpen = false;
				sl.boundPadSlot = -1;
				sl.liveSlotKind = 0u;
				sl.liveFighterId = 0xFFu;
			}
			SyncOfflineCssMiiSpecialsAtomicsLocked();
		}
	}

	void ApplyOfflineCssMiiSpecialsToGuestMatchPlayers() noexcept
	{
		if (Rollback::IsSessionRunning() || Rollback::IsResimulating() ||
		    Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled())
		{
			return;
		}
		std::array<smash4_online::CssMiiSpecialsOverride, kMaxOfflineMiiSpecialsSlots> snap{};
		bool anyActive = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession)
				return;
			for (size_t s = 0u; s < kMaxOfflineMiiSpecialsSlots; ++s)
			{
				snap[s] = g_offlineCssMiiSlots[s].override;
				if (snap[s].active && IsMiiUiFighter(snap[s].fighter_id))
					anyActive = true;
			}
		}
		if (!anyActive)
			return;
		constexpr uint32_t kMaxMatchPlayerEntries = 8u;
		const uint32_t tableBytes = kMaxMatchPlayerEntries * kMatchPlayerSetupStride;
		if (IsGuestWritable(kVaMatchPlayerSetupBase, tableBytes))
		{
			uint8_t* tablePtr = memory_getPointerFromVirtualOffset(kVaMatchPlayerSetupBase);
			Rollback::EnsureWritable(tablePtr, tableBytes);
			(void)ApplyOfflineMiiSpecialsToMatchPlayerTable(
				tablePtr, kMaxMatchPlayerEntries, kMatchPlayerSetupStride, snap);
		}
	}
#endif

	static uint32_t ReadLocalCursorState(int slotIdx) noexcept
	{
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		if (cur == 0u || !memory_isAddressRangeAccessible(cur + 0x1Cu, 4u))
			return 0u;
		const uint32_t stateObj = ReadBE32(cur + 0x1Cu);
		if (stateObj < 0x10000000u || !memory_isAddressRangeAccessible(stateObj + 0x14u, 4u))
			return 0u;
		return ReadBE32(stateObj + 0x14u);
	}

	static void ApplyLocalCursorSelectedState(int slotIdx) noexcept
	{
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		if (cur == 0u || !memory_isAddressRangeAccessible(cur + 0x1Cu, 4u))
			return;
		const uint32_t stateObj = ReadBE32(cur + 0x1Cu);
		if (stateObj >= 0x10000000u && memory_isAddressRangeAccessible(stateObj + 0x14u, 4u))
		{
			const uint32_t curState = ReadBE32(stateObj + 0x14u);
			if (ShouldSyncLocalCursor0SelectedState(curState))
				WriteBE32(stateObj + 0x14u, 9u);
		}
	}

	// Clears a stale cursor+0x20 heldCoin pointer ONLY when LocalCssBlock[slotIdx] confirms the
	// fighter is actually placed (kind==2, fid!=0xFF, holderSlot==0xFF). Never touches a genuinely
	// held/hovering coin (where holderSlot==slotIdx != 0xFF). Prevents Cursor::update (0x0289D0F0)
	// and SnapLocalHeldCoinToHandIfNeeded from dragging a placed coin onto the bottom portrait card.
	static void ClearStaleHeldCoinIfSlotPlaced(int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 4)
			return;
		const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride;
		if (!memory_isAddressRangeAccessible(sb + 0x18u, 0x08u))
			return;
		const uint8_t kind = ReadU8(sb + 0x18u + 0x06u);
		const uint8_t fid = ReadU8(sb + 0x18u + 0x02u);
		const uint8_t holderSlot = ReadU8(sb + 0x18u + 0x03u);
		if (!ShouldClearStaleHeldCoinForSlot(kind, fid, holderSlot, IsCssSubDialogOpenForSlot(slotIdx)))
			return;
		if (!memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
			return;
		const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
		if (cursorMgr < 0x10000000u ||
		    !memory_isAddressRangeAccessible(cursorMgr + 0x34u + static_cast<uint32_t>(slotIdx) * 4u, 4u))
			return;
		const uint32_t coin = ReadBE32(cursorMgr + 0x34u + static_cast<uint32_t>(slotIdx) * 4u);
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		if (cur >= 0x10000000u && coin >= 0x10000000u &&
		    memory_isAddressRangeAccessible(cur + 0x20u, 4u) &&
		    ReadBE32(cur + 0x20u) == coin)
		{
			WriteBE32(cur + 0x20u, 0u);
		}
	}

	// Mod-agnostic coin positioning (Vanilla, 4xM 1.8.2, 4xM Dev, and custom chara.lm rosters):
	// Verifies PanelMgr::hasFighterIcon (0x028C0C1C), queries live PanelMgr::getFighterIconPos
	// (0x028C0B44 -> r3=xBits, r4=yBits; rejects (-1,-1) sentinel) & getFighterIconSize (0x028C0BB0),
	// clears stale held/moveTarget state, syncs CssCoin::setFighterId (0x028A3524), and applies
	// CssCoin::setPos (0x028A2CD0). When onlyIfOffTile=true, preserves manual in-tile drops while
	// immediately snapping any coin drifted onto (-100,-100) or the bottom-left portrait card.
	static bool SyncPlacedCoinPositionToFighterTile(
		PoyoBridge::GuestHookContext& ctx,
		int slotIdx,
		uint8_t fighterId,
		bool onlyIfOffTile = false) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 4 || fighterId == 0xFFu)
			return false;
		if (IsCssSubDialogOpenForSlot(slotIdx))
			return false;
		if (!g_hasPanelMgrGetFighterIconPos || !g_hasCssCoinSetPos)
			return false;
		if (!memory_isAddressRangeAccessible(kVaPanelMgrPtr, 4u) ||
		    !memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
			return false;
		const uint32_t panelMgr = ReadBE32(kVaPanelMgrPtr);
		const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
		if (panelMgr < 0x10000000u || cursorMgr < 0x10000000u ||
		    !memory_isAddressRangeAccessible(cursorMgr + 0x34u + static_cast<uint32_t>(slotIdx) * 4u, 4u))
			return false;
		const uint32_t coin = ReadBE32(cursorMgr + 0x34u + static_cast<uint32_t>(slotIdx) * 4u);
		if (coin < 0x10000000u || !memory_isAddressRangeAccessible(coin, 0x38u))
			return false;
		const uint32_t posVa = VaCoinPosScratch();
		if (posVa == 0u || !memory_isAddressRangeAccessible(posVa, 8u))
			return false;

		ClearStaleHeldCoinIfSlotPlaced(slotIdx);

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t iconArgs[2] = { panelMgr, static_cast<uint32_t>(fighterId) };
		if (g_hasPanelMgrHasFighterIcon)
		{
			const auto hasRes = PoyoBridge::CallGuestFull(ctx, kVaPanelMgrHasFighterIcon, iconArgs, 2u, nullptr, 0u);
			if ((hasRes.r3 & 0xFFu) == 0u)
			{
				// On non-DLC or partial-DLC clients, a remote peer's DLC fighter has no tile on
				// this local CSS grid while retail CSS::commitSlotEntry (0x0290ADA4) still renders
				// their portrait cleanly. Park the remote coin cleanly off-screen and return true
				// so g_cssCoinPosSync settles with zero stale-tile overlap or retry churn.
				int localCssSlot = 0;
				{
					std::lock_guard lk(g_mtx);
					if (g_inRoomSessionMode && g_lastRoomLocalSlot >= 0 && g_lastRoomLocalSlot < 4)
						localCssSlot = g_lastRoomLocalSlot;
				}
				if (slotIdx != localCssSlot && IsDlcFighterId(fighterId))
				{
					WriteU8(coin + 0x24u, 0u);
					WriteBE32(coin + 0x28u, 0u);
					if (g_hasCssCoinSetFighterId && ReadU8(coin + 0x1Cu) != fighterId)
						PoyoBridge::CallGuest(ctx, kVaCssCoinSetFighterId, coin, static_cast<uint32_t>(fighterId));
					constexpr uint32_t kOffscreenCoordBits = 0xC3480000u; // -200.0f
					WriteBE32(posVa + 0u, kOffscreenCoordBits);
					WriteBE32(posVa + 4u, kOffscreenCoordBits);
					PoyoBridge::CallGuest(ctx, kVaCssCoinSetPos, coin, posVa);
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					return true;
				}
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				return false;
			}
		}

		const auto posRes = PoyoBridge::CallGuestFull(ctx, kVaPanelMgrGetFighterIconPos, iconArgs, 2u, nullptr, 0u);
		float fx = 0.0f;
		float fy = 0.0f;
		std::memcpy(&fx, &posRes.r3, sizeof(float));
		std::memcpy(&fy, &posRes.r4, sizeof(float));
		bool applied = false;
		if (IsValidCssFighterIconPos(fx, fy))
		{
			float fw = -1.0f;
			float fh = -1.0f;
			if (g_hasPanelMgrGetFighterIconSize)
			{
				const auto szRes = PoyoBridge::CallGuestFull(ctx, kVaPanelMgrGetFighterIconSize, iconArgs, 2u, nullptr, 0u);
				std::memcpy(&fw, &szRes.r3, sizeof(float));
				std::memcpy(&fh, &szRes.r4, sizeof(float));
			}

			const float coinX = ReadBEFloat(coin + 0x10u);
			const float coinY = ReadBEFloat(coin + 0x14u);
			const uint8_t coinMoving = ReadU8(coin + 0x24u);
			const uint32_t coinTarget = ReadBE32(coin + 0x28u);
			const uint8_t coinFid = ReadU8(coin + 0x1Cu);
			const bool insideTile = IsPlacedCoinInsideFighterTileRect(coinX, coinY, fx, fy, fw, fh);

			if (onlyIfOffTile && insideTile && coinMoving == 0u && coinTarget == 0u && coinFid == fighterId)
			{
				applied = true;
			}
			else
			{
				WriteU8(coin + 0x24u, 0u);
				WriteBE32(coin + 0x28u, 0u);
				if (g_hasCssCoinSetFighterId && coinFid != fighterId)
					PoyoBridge::CallGuest(ctx, kVaCssCoinSetFighterId, coin, static_cast<uint32_t>(fighterId));
				WriteBE32(posVa + 0u, posRes.r3);
				WriteBE32(posVa + 4u, posRes.r4);
				PoyoBridge::CallGuest(ctx, kVaCssCoinSetPos, coin, posVa);
				applied = true;
			}
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		return applied;
	}

	static void SyncPlacedCoinAndTrack(
		PoyoBridge::GuestHookContext& ctx,
		int slotIdx,
		uint8_t fighterId) noexcept
	{
		const bool ok = SyncPlacedCoinPositionToFighterTile(ctx, slotIdx, fighterId, /*onlyIfOffTile=*/false);
		std::lock_guard lk(g_mtx);
		g_cssCoinPosSync.RecordAttempt(slotIdx, fighterId, ok);
	}

	static void RetryUnsyncedPlacedCoinsOnCssFrame(
		PoyoBridge::GuestHookContext& ctx,
		int localSlotIdx,
		bool localCoinHeld,
		bool forceRecheck,
		bool checkOffTileDrift = false) noexcept
	{
		for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
		{
			if (IsCssSubDialogOpenForSlot(slotIdx))
				continue;
			const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride;
			if (!memory_isAddressRangeAccessible(sb + 0x18u, 0x10u))
				continue;
			const uint8_t kind = ReadU8(sb + 0x18u + 0x06u);
			const uint8_t fid = ReadU8(sb + 0x18u + 0x02u);
			const uint8_t holderSlot = ReadU8(sb + 0x18u + 0x03u);
			if (IsCssSlotRememberedPlaced(kind, fid, holderSlot))
				ClearStaleHeldCoinIfSlotPlaced(slotIdx);
			const bool isHeld = (slotIdx == localSlotIdx)
				? (localCoinHeld && holderSlot != 0xFFu)
				: (holderSlot != 0xFFu);
			const bool placed = (kind == 2u && fid != 0xFFu && !isHeld);
			bool needSync = false;
			{
				std::lock_guard lk(g_mtx);
				needSync = g_cssCoinPosSync.ShouldSyncSlot(slotIdx, placed, fid, forceRecheck);
			}
			if (needSync)
				SyncPlacedCoinAndTrack(ctx, slotIdx, fid);
			else if (placed && checkOffTileDrift)
				(void)SyncPlacedCoinPositionToFighterTile(ctx, slotIdx, fid, /*onlyIfOffTile=*/true);
		}
	}

	static uint32_t ResolvePanelWinWidgetForSlot(
		const std::array<uint32_t, 4>& winWidgets,
		int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 4)
			return 0u;
		for (uint32_t w : winWidgets)
		{
			if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x18u, 1u) &&
			    ReadU8(w + 0x18u) == static_cast<uint8_t>(slotIdx))
				return w;
		}
		return winWidgets[slotIdx];
	}

	static void SyncCssPanelWinStarsSlotNative(
		PoyoBridge::GuestHookContext& ctx,
		uint32_t winWidgetVa,
		int slotIdx,
		uint16_t wins,
		uint16_t prevWins,
		bool forceLabel = false) noexcept
	{
		if (winWidgetVa < 0x10000000u || !memory_isAddressRangeAccessible(winWidgetVa + 0x24u, 8u))
			return;
		const uint32_t clamped = ClampCssWinStarCount(wins);
		PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, winWidgetVa + 0x24u, (clamped > 0u) ? 1u : 0u);
		const uint32_t winLabelVa = VaWinLabelScratch();
		if ((forceLabel || wins != prevWins) && g_hasLumenMcSetLabel && g_hasLumenMcGotoAndStop &&
		    winLabelVa != 0u && memory_isAddressRangeAccessible(winLabelVa, 16u))
		{
			char* wdst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(winLabelVa));
			std::memset(wdst, 0, 16u);
			if (clamped > 0u)
				std::snprintf(wdst, 16u, "win_%u", clamped);
			else
				std::snprintf(wdst, 16u, "off");
			PoyoBridge::CallGuest(ctx, kVaLumenMcSetLabel, winWidgetVa + 0x24u, winLabelVa);
			PoyoBridge::CallGuest(ctx, kVaLumenMcGotoAndStop, winWidgetVa + 0x24u);
			WriteBE16(winWidgetVa + 0x28u, static_cast<uint16_t>(clamped));
			if (slotIdx >= 0 && slotIdx < 4)
			{
				std::lock_guard lk(g_mtx);
				g_panelLastWins[slotIdx] = wins;
			}
		}
	}

	PoyoBridge::GuestHookAction HookOnlineCssPanelWinRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// PanelWidget6_win::ctor (0x028B83F8) allocates internally (called with r3 == 0), so
		// HookPanelWinCtor never sees the live widget pointer. Capture the real PanelWidget6_win*
		// on every PanelWidget6_win::refresh(r3=this) call so online Win Stars drive win_mc reliably.
		const uint32_t w = ctx.gpr[3];
		std::lock_guard lk(g_mtx);
		if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x18u, 1u))
		{
			const uint8_t slotIdx = ReadU8(w + 0x18u);
			if (slotIdx < 4u)
			{
				g_panelWinWidgets[slotIdx] = w;
				if (g_panelWinCount <= slotIdx)
					g_panelWinCount = static_cast<uint32_t>(slotIdx) + 1u;
			}
			else if (std::find(g_panelWinWidgets.begin(), g_panelWinWidgets.end(), w) == g_panelWinWidgets.end() &&
			         g_panelWinCount < 4u)
			{
				g_panelWinWidgets[g_panelWinCount++] = w;
			}
		}
		// Suppress native offline KO-star table across ALL Online CSS sessions (Rooms, Unranked,
		// Direct, Ranked) so offline KO stars never bleed in and our win-star count stays authoritative.
		if (g_onlineCssSession && g_onCssLive)
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	static void DeactivateNonLocalRoomCursors(
		PoyoBridge::GuestHookContext& ctx,
		int keepSlot,
		int32_t& outCapturedPadSlot,
		uint32_t& outCapturedPadObj) noexcept
	{
		if (!memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
			return;
		const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
		if (cursorMgr < 0x10000000u || !memory_isAddressRangeAccessible(cursorMgr, 0x34u))
			return;
		const uint32_t cursorCount = std::min<uint32_t>(ReadBE32(cursorMgr + 0x00u), 4u);
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		const uint32_t savedR6 = ctx.gpr[6];
		for (uint32_t c = 0u; c < cursorCount; ++c)
		{
			if (static_cast<int>(c) == keepSlot)
				continue;
			const uint32_t cur = ReadBE32(cursorMgr + 0x14u + c * 4u);
			if (cur < 0x10000000u || !memory_isAddressRangeAccessible(cur + 0x3Cu, 4u))
				continue;
			const uint32_t padObj = ReadBE32(cur + 0x04u);
			if (padObj == 0u)
				continue;
			if (outCapturedPadObj == 0u && padObj >= 0x10000000u)
			{
				const int32_t ps = static_cast<int32_t>(ReadBE32(cur + 0x38u));
				if (ps >= 0 && ps < 26)
				{
					outCapturedPadSlot = ps;
					outCapturedPadObj = padObj;
				}
			}
			if (g_hasCursorMgrDeactivate)
				PoyoBridge::CallGuest(ctx, kVaCursorMgrDeactivateCursor, cursorMgr, c);
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
		ctx.gpr[6] = savedR6;
	}

	static void EnsureLocalRoomCursorActive(
		PoyoBridge::GuestHookContext& ctx,
		int localSlot,
		int32_t preferredPadSlot,
		uint32_t preferredPadObj) noexcept
	{
		if (localSlot < 0 || localSlot >= 4 || IsLocalCursorActiveForSlot(localSlot))
			return;
		if (!g_hasCursorMgrActivate || !memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
			return;
		const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
		if (cursorMgr < 0x10000000u || !memory_isAddressRangeAccessible(cursorMgr, 0x34u))
			return;
		if (static_cast<uint32_t>(localSlot) >= ReadBE32(cursorMgr + 0x00u))
			return;

		int32_t padSlot = preferredPadSlot;
		if (padSlot < 0 || padSlot >= 26)
		{
			SeedInitialLocalPadSourceIfUnchosen();
			const LocalOnlinePadBinding activePad = LoadLocalOnlinePadBinding();
			padSlot = static_cast<int32_t>(ResolveRetailPadSlot(activePad));
		}
		const int32_t safePadSlot = ResolveSafeCssEntryPadSlot(padSlot, IsGuestKpadSlotReady(padSlot));
		if (safePadSlot != padSlot)
		{
			padSlot = safePadSlot;
			preferredPadObj = 0u;
		}

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		const uint32_t savedR6 = ctx.gpr[6];

		uint32_t padObj = preferredPadObj;
		if (padObj < 0x10000000u && g_hasPadMgrGetPad && memory_isAddressRangeAccessible(kVaPadManagerGlobalPtr, 4u))
		{
			const uint32_t padMgr = ReadBE32(kVaPadManagerGlobalPtr);
			if (padMgr >= 0x10000000u)
				padObj = PoyoBridge::CallGuest(ctx, kVaPadManagerGetPad, padMgr, static_cast<uint32_t>(padSlot));
		}
		if (padObj >= 0x10000000u)
		{
			const uint32_t gprArgs[4] = {
				cursorMgr,
				static_cast<uint32_t>(localSlot),
				static_cast<uint32_t>(padSlot),
				padObj,
			};
			PoyoBridge::CallGuestFull(ctx, kVaCursorMgrActivateCursor, gprArgs, 4u, nullptr, 0u);
		}

		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
		ctx.gpr[6] = savedR6;
	}

	// Event-driven live Online CSS cursor rebind when the player deliberately switches
	// controllers on CSS (e.g. GC Port 1 -> Port 2..8, GC -> Pro KPAD 0..6, VPAD -> GC):
	// rebinds cursors[localSlot]->+0x04 (padObj) & +0x38 (padSlot) in-place without dropping
	// a held coin or resetting cursor position, preventing the P2 live-switch hand freeze.
	// Returns true once the live cursor is active and bound to wantPadSlot (so callers do not
	// consume bindingEpoch while the cursor is still transiently inactive).
	static bool RebindLocalOnlineCssCursorToActivePad(
		PoyoBridge::GuestHookContext& ctx,
		int localSlot,
		const LocalOnlinePadBinding& activePad) noexcept
	{
		if (localSlot < 0 || localSlot >= 4)
			return false;
		const uint32_t cur = ReadCursorPtrForSlot(localSlot);
		if (cur < 0x10000000u || !memory_isAddressRangeAccessible(cur, 0x40u))
			return false;
		if (ReadBE32(cur + 0x04u) == 0u)
			return false;
		const int32_t wantPadSlot = static_cast<int32_t>(ResolveRetailPadSlot(activePad));
		if (wantPadSlot < 0 || wantPadSlot >= 26)
			return false;
		if (!CanBindCssCursorToPadSlot(wantPadSlot, IsGuestKpadSlotReady(wantPadSlot)))
			return false;
		const int32_t curPadSlot = static_cast<int32_t>(ReadBE32(cur + 0x38u));
		if (curPadSlot == wantPadSlot)
			return true;
		if (!g_hasPadMgrGetPad || !memory_isAddressRangeAccessible(kVaPadManagerGlobalPtr, 4u))
			return false;
		const uint32_t padMgr = ReadBE32(kVaPadManagerGlobalPtr);
		if (padMgr < 0x10000000u)
			return false;
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t wantPadObj = PoyoBridge::CallGuest(ctx, kVaPadManagerGetPad, padMgr, static_cast<uint32_t>(wantPadSlot));
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		if (wantPadObj < 0x10000000u)
			return false;
		WriteBE32(cur + 0x04u, wantPadObj);
		WriteBE32(cur + 0x38u, static_cast<uint32_t>(wantPadSlot));
		WriteCssPadSlotsToGuestWithPad(localSlot, wantPadSlot, true);
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] Rebound live Online CSS cursor[{}] padSlot {} -> {} (src={}, gcPort={}, kpadCh={})",
			localSlot, curPadSlot, wantPadSlot,
			static_cast<unsigned>(activePad.source),
			static_cast<unsigned>(activePad.gcPort),
			static_cast<unsigned>(activePad.kpadChannel));
		return true;
	}

	static void SnapLocalHeldCoinToHandIfNeeded(
		PoyoBridge::GuestHookContext& ctx,
		int slotIdx) noexcept
	{
		if (slotIdx < 0 || slotIdx >= 4 || !g_hasCssCoinSetPos)
			return;
		const uint32_t cur = ReadCursorPtrForSlot(slotIdx);
		if (cur < 0x10000000u || !memory_isAddressRangeAccessible(cur, 0x44u))
			return;
		if (ReadBE32(cur + 0x04u) == 0u)
			return;
		// Keep cursor->0x41 armed once active (matching CursorManager::Init at 0x0289EBE8) so
		// CursorManager::coinSync (0x028A00A0) never resets a newly attached coin back to (0, 0).
		const bool cursorCoinInitFlag = (ReadU8(cur + 0x41u) != 0u);
		if (!cursorCoinInitFlag)
			WriteU8(cur + 0x41u, 1u);

		const uint32_t stateObj = ReadBE32(cur + 0x1Cu);
		const uint32_t coin = ReadBE32(cur + 0x20u);
		if (stateObj < 0x10000000u || coin < 0x10000000u ||
		    !memory_isAddressRangeAccessible(stateObj + 0x78u, 8u) ||
		    !memory_isAddressRangeAccessible(coin, 0x38u))
			return;

		const float handX = ReadBEFloat(stateObj + 0x78u);
		const float handY = ReadBEFloat(stateObj + 0x7Cu);
		const float coinX = ReadBEFloat(coin + 0x10u);
		const float coinY = ReadBEFloat(coin + 0x14u);
		const bool coinMoving = (ReadU8(coin + 0x24u) != 0u);
		float offX = 0.0f;
		float offY = 0.0f;
		if (coinMoving && ReadBE32(coin + 0x28u) == stateObj)
		{
			offX = ReadBEFloat(coin + 0x2Cu);
			offY = ReadBEFloat(coin + 0x30u);
		}
		const float targetX = handX + offX;
		const float targetY = handY + offY;
		bool entrySnapPending = false;
		{
			std::lock_guard lk(g_mtx);
			entrySnapPending = g_cssCoinEntrySnapPending;
		}
		const bool targetValid = std::isfinite(targetX) && std::isfinite(targetY) &&
			(std::fabs(targetX) >= 0.5f || std::fabs(targetY) >= 0.5f);
		if (!ShouldSnapHeldCoinToHandOnCssEntry(
			true, entrySnapPending, cursorCoinInitFlag, coinMoving, coinX, coinY, targetX, targetY))
		{
			// Once the hand has a real position and the coin is already sitting inside it,
			// mark initial entry snap complete so later B-recalls preserve retail pull feel.
			if (entrySnapPending && targetValid &&
			    std::isfinite(coinX) && std::isfinite(coinY))
			{
				const float dx = targetX - coinX;
				const float dy = targetY - coinY;
				if ((dx * dx + dy * dy) <= 1.0f)
				{
					std::lock_guard lk(g_mtx);
					g_cssCoinEntrySnapPending = false;
				}
			}
			return;
		}

		const uint32_t posVa = VaCoinPosScratch();
		if (posVa == 0u || !memory_isAddressRangeAccessible(posVa, 8u))
			return;
		WriteU8(coin + 0x24u, 0u);
		WriteBEFloat(posVa + 0u, targetX);
		WriteBEFloat(posVa + 4u, targetY);
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		PoyoBridge::CallGuest(ctx, kVaCssCoinSetPos, coin, posVa);
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		{
			std::lock_guard lk(g_mtx);
			g_cssCoinEntrySnapPending = false;
		}
	}

	// Structural Room CSS active-slot CssCoin attachment matching retail cross_f.rpx
	// CursorManager::syncFromCssSelectionBlock (0x0289FBD4):
	//   1) Deactivate stray non-local cursors while preserving/capturing the live pad slot.
	//   2) Bind GameState+0x4AC[localSlot] (kCssPadSlotsOff) BEFORE kVaCommitSlotEntry so
	//      0x0289FD28..0x0289FDE8 calls CssCoin::setVisible(coins[localSlot], 1) instead of 0.
	//   3) Ensure cursors[localSlot]->padObj != 0 (EnsureLocalRoomCursorActive) BEFORE
	//      kVaCommitSlotEntry so 0x028A0034..0x028A0050 attaches cursor+0x20 = coins[localSlot].
	//   4) Commit LocalCssBlock[localSlot] with (isLocalHeldEmpty=true, kind=2, fid=0xFF,
	//      holderSlot=localSlot) via kVaCommitSlotEntry.
	//   5) Arm entry snap and immediately position the held coin into the hand (cursor+0x41=1).
	static void AttachLocalRoomSlotHeldCoin(
		PoyoBridge::GuestHookContext& ctx,
		int localSlot,
		uint8_t team,
		uint8_t& outKind,
		uint8_t& outFid,
		uint8_t& outCid,
		bool& outCoinHeld,
		bool& outCoinVisible,
		bool& outPadSlotBound) noexcept
	{
		if (localSlot < 0 || localSlot >= 4)
			return;
		const int32_t existingBoundPad = ReadActiveCursorBoundPadSlot(localSlot);
		int32_t capturedPadSlot = -1;
		uint32_t capturedPadObj = 0u;
		DeactivateNonLocalRoomCursors(ctx, localSlot, capturedPadSlot, capturedPadObj);
		const int32_t targetPadSlot = (existingBoundPad >= 0) ? existingBoundPad : capturedPadSlot;
		const uint32_t targetPadObj = (existingBoundPad >= 0) ? 0u : capturedPadObj;
		WriteCssPadSlotsToGuestWithPad(localSlot, targetPadSlot, true);
		EnsureLocalRoomCursorActive(ctx, localSlot, targetPadSlot, targetPadObj);

		const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
		const uint32_t slotEntryVa = VaSlotEntry92Scratch();
		if (g_hasCommitSlotEntry && !g_inCommitSlotEntry &&
		    slotEntryVa != 0u && memory_isAddressRangeAccessible(slotEntryVa, 92u))
		{
			uint8_t* dst = memory_getPointerFromVirtualOffset(slotEntryVa);
			PrepareSlotEntry92(dst, localSlot, /*isLocalHeldEmpty=*/true, /*kind=*/2u, /*fid=*/0xFFu, 0u, team);
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			g_inCommitSlotEntry = true;
			PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(localSlot), slotEntryVa);
			g_inCommitSlotEntry = false;
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
		}
		else if (memory_isAddressRangeAccessible(sb + 0x18u, 0x0Cu))
		{
			WriteU8(sb + 0x18u + 0x02u, 0xFFu);
			WriteU8(sb + 0x18u + 0x03u, ResolveSlotEntryHolderSlot(localSlot, true));
			WriteU8(sb + 0x18u + 0x04u, 0u);
			WriteU8(sb + 0x18u + 0x05u, team);
			WriteU8(sb + 0x18u + 0x06u, 2u);
			WriteU8(sb + 0x18u + 0x07u, 0xFFu);
			WriteU8(sb + 0x18u + 0x08u, 0u);
			WriteU8(sb + 0x18u + 0x09u, static_cast<uint8_t>(localSlot));
		}

		{
			std::lock_guard lk(g_mtx);
			g_cssCoinEntrySnapPending = true;
		}
		if (IsLocalHeldCoinMatchedForSlot(localSlot))
			SnapLocalHeldCoinToHandIfNeeded(ctx, localSlot);

		if (memory_isAddressRangeAccessible(sb + 0x18u, 0x08u))
		{
			outKind = ReadU8(sb + 0x18u + 0x06u);
			outFid = ReadU8(sb + 0x18u + 0x02u);
			outCid = ReadU8(sb + 0x18u + 0x04u);
		}
		outCoinHeld = IsLocalHeldCoinMatchedForSlot(localSlot);
		outCoinVisible = IsLocalCoinVisibleForSlot(localSlot);
		outPadSlotBound = IsLocalPadSlotBoundForSlot(localSlot);
	}

	PoyoBridge::GuestHookAction HookCssCoinMoveToward(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CssCoin::moveToward(r3=coin, r4=stateObj, r5=offsetVec2Ptr, f1=speed) at 0x028A33A8.
		// On Online CSS entry (or whenever a newly spawned coin sits at (0,0)), snap the coin
		// straight into the hand instead of slowly gliding it across the screen.
		if (!g_hasCssCoinSetPos)
			return PoyoBridge::GuestHookAction::RunOriginal;
		bool onOnlineCss = false;
		bool entrySnapPending = false;
		{
			std::lock_guard lk(g_mtx);
			onOnlineCss = g_onlineCssSession && g_onCssLive;
			entrySnapPending = g_cssCoinEntrySnapPending;
		}
		if (!onOnlineCss)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t coin = ctx.gpr[3];
		const uint32_t stateObj = ctx.gpr[4];
		const uint32_t offPtr = ctx.gpr[5];
		if (coin < 0x10000000u || stateObj < 0x10000000u || offPtr < 0x10000000u ||
		    !memory_isAddressRangeAccessible(coin, 0x38u) ||
		    !memory_isAddressRangeAccessible(stateObj + 0x78u, 8u) ||
		    !memory_isAddressRangeAccessible(offPtr, 8u))
			return PoyoBridge::GuestHookAction::RunOriginal;

		// Never snap a placed remembered coin (kind==2, fid!=0xFF, holderSlot==0xFF) onto the hand.
		if (memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
		{
			const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
			if (cursorMgr >= 0x10000000u && memory_isAddressRangeAccessible(cursorMgr + 0x34u, 16u))
			{
				for (int s = 0; s < 4; ++s)
				{
					if (ReadBE32(cursorMgr + 0x34u + static_cast<uint32_t>(s) * 4u) == coin)
					{
						const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(s) * kCssSlotStride;
						if (memory_isAddressRangeAccessible(sb + 0x18u, 0x08u) &&
						    IsCssSlotRememberedPlaced(ReadU8(sb + 0x18u + 0x06u),
						                              ReadU8(sb + 0x18u + 0x02u),
						                              ReadU8(sb + 0x18u + 0x03u)))
							return PoyoBridge::GuestHookAction::RunOriginal;
						break;
					}
				}
			}
		}

		const float handX = ReadBEFloat(stateObj + 0x78u);
		const float handY = ReadBEFloat(stateObj + 0x7Cu);
		const float offX = ReadBEFloat(offPtr + 0u);
		const float offY = ReadBEFloat(offPtr + 4u);
		const float coinX = ReadBEFloat(coin + 0x10u);
		const float coinY = ReadBEFloat(coin + 0x14u);
		const float targetX = handX + offX;
		const float targetY = handY + offY;
		if (!ShouldSnapHeldCoinToHandOnCssEntry(
			true, entrySnapPending, true, true, coinX, coinY, targetX, targetY))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t posVa = VaCoinPosScratch();
		if (posVa == 0u || !memory_isAddressRangeAccessible(posVa, 8u))
			return PoyoBridge::GuestHookAction::RunOriginal;

		WriteU8(coin + 0x24u, 0u);
		WriteBEFloat(posVa + 0u, targetX);
		WriteBEFloat(posVa + 4u, targetY);
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		const uint32_t sr5 = ctx.gpr[5];
		PoyoBridge::CallGuest(ctx, kVaCssCoinSetPos, coin, posVa);
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCursorIdxToSlot(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCursorMgrTryJoinPad(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CursorManager::tryJoinPad(r3=cursorMgr, r4=padSlot, r5=padObj) at 0x0289EF8C.
		// In Room mode, route controller join strictly to cursors[localSlot] (P1..P4) and NEVER
		// let an idle controller or premature press activate Slot 0 or another player's cursor.
		bool guardRoomCursor = false;
		{
			std::lock_guard lk(g_mtx);
			guardRoomCursor = ShouldGuardRoomCssCursorActivation(
				g_inRoomSessionMode, g_onlineCssSession, g_onCssLive, g_cssSceneThis);
		}
		if (!guardRoomCursor)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		const int targetSlot = ResolveLocalCssCursorIdx(true, rm.localSlot);
		const bool localSittingOut =
			(targetSlot >= 0 && targetSlot < static_cast<int>(rm.slots.size()) &&
			 (rm.slots[targetSlot].sittingOut || rm.slots[targetSlot].watching));
		if (targetSlot < 0 || !CanActivateRoomCssCursor(true, targetSlot, localSittingOut, static_cast<uint32_t>(targetSlot)))
			return PoyoBridge::GuestHookAction::Return;
		if (IsLocalCursorActiveForSlot(targetSlot))
			return PoyoBridge::GuestHookAction::Return;
		if (g_hasCursorMgrActivate && ctx.gpr[3] >= 0x10000000u && ctx.gpr[5] >= 0x10000000u)
		{
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			const uint32_t savedR5 = ctx.gpr[5];
			const uint32_t savedR6 = ctx.gpr[6];
			const uint32_t gprArgs[4] = {
				savedR3,
				static_cast<uint32_t>(targetSlot),
				savedR4,
				savedR5,
			};
			PoyoBridge::CallGuestFull(ctx, kVaCursorMgrActivateCursor, gprArgs, 4u, nullptr, 0u);
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			ctx.gpr[5] = savedR5;
			ctx.gpr[6] = savedR6;
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCursorMgrActivateCursor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CursorManager::activateCursor(r3=cursorMgr, r4=cursorIdx, r5=padSlot, r6=padObj) at 0x0289EC94.
		// Belt-and-suspenders guard: in Room mode, reject activation of any cursorIdx != localSlot.
		bool guardRoomCursor = false;
		{
			std::lock_guard lk(g_mtx);
			guardRoomCursor = ShouldGuardRoomCssCursorActivation(
				g_inRoomSessionMode, g_onlineCssSession, g_onCssLive, g_cssSceneThis);
		}
		if (!guardRoomCursor)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const auto rm = GetEffectiveRoomSnapshot();
		const bool localSittingOut =
			(rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()) &&
			 (rm.slots[rm.localSlot].sittingOut || rm.slots[rm.localSlot].watching));
		if (!CanActivateRoomCssCursor(true, rm.localSlot, localSittingOut, ctx.gpr[4]))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssOnMiiSelected(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CharacterSelectSceneBase::onMiiSelected(r3=cssThis, r4=cursorObj, r5=..., r6=miiSaveSlot) at 0x0204CB30.
		// 1. (#395) Retail 0x0204CB64 loads r30 = *(cursorObj + 0x20) (heldCoin) and passes it directly
		//    to placeCoinOnFighter -> clampCoinToFighterTile -> CssCoin::getPos(r30) WITHOUT a null check.
		//    If cursorObj->heldCoin is null, restore cursorMgr->coins[slotIdx] before RunOriginal so
		//    CssCoin::getPos(NULL + 0x10) is structurally impossible.
		// 2. (G2+ Mii CharPick) Record an explicit user Mii selection on this CSS visit so eager-restore
		//    never clobbers a newly selected Mii (including switching back to default slot 0/1/2).
		const uint32_t cursorObj = ctx.gpr[4];
		const uint32_t miiSaveSlot = ctx.gpr[6];
		uint32_t effectiveHeldCoin = 0u;
		uint8_t slotIdx = 0xFFu;
		if (cursorObj >= 0x10000000u && memory_isAddressRangeAccessible(cursorObj + 0x1Cu, 0x28u))
		{
			slotIdx = ReadU8(cursorObj + 0x40u);
			const uint32_t curHeldCoin = ReadBE32(cursorObj + 0x20u);
			effectiveHeldCoin = curHeldCoin;
			if (curHeldCoin < 0x10000000u && slotIdx < 4u &&
			    memory_isAddressRangeAccessible(kVaCssCursorManagerPtr, 4u))
			{
				const uint32_t cursorMgr = ReadBE32(kVaCssCursorManagerPtr);
				if (cursorMgr >= 0x10000000u &&
				    memory_isAddressRangeAccessible(cursorMgr + 0x34u + static_cast<uint32_t>(slotIdx) * 4u, 4u))
				{
					const uint32_t slotCoin = ReadBE32(cursorMgr + 0x34u + static_cast<uint32_t>(slotIdx) * 4u);
					const uint32_t resolvedCoin = ResolveMiiSelectedCoinPtr(curHeldCoin, slotCoin);
					if (resolvedCoin >= 0x10000000u && IsGuestWritable(cursorObj + 0x20u, 4u))
					{
						WriteBE32(cursorObj + 0x20u, resolvedCoin);
						effectiveHeldCoin = resolvedCoin;
						cemuLog_log(LogType::Force,
							"[Smash4OnlineUI] onMiiSelected restored null cursor->heldCoin for slot={} (coin=0x{:08x})",
							static_cast<unsigned>(slotIdx), resolvedCoin);
					}
				}
			}
			if (ShouldAbortMiiSelectedNullCoin(effectiveHeldCoin))
			{
				// Close Mii select dialog state cleanly (retail 0x0204CBD4..0x0204CBDC: *(cursorObj->owner + 0x14) = 9)
				// instead of entering selectFighterAndDropCoin -> CssCoin::getPos(NULL + 0x10).
				const uint32_t ownerObj = ReadBE32(cursorObj + 0x1Cu);
				if (ownerObj >= 0x10000000u && IsGuestWritable(ownerObj + 0x14u, 4u))
					WriteBE32(ownerObj + 0x14u, 9u);
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] onMiiSelected aborted: unrecoverable null cursor->heldCoin (slot={} cursor=0x{:08x})",
					static_cast<unsigned>(slotIdx), cursorObj);
				return PoyoBridge::GuestHookAction::Return;
			}
			if (miiSaveSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots && slotIdx < 4u)
			{
				bool isOnline = false;
				bool inRoom = false;
				{
					std::lock_guard lk(g_mtx);
					isOnline = g_onlineCssSession && g_onCssLive;
					inRoom = g_inRoomSessionMode;
				}
				if (isOnline)
				{
					const int localSlotIdx = inRoom
						? ResolveLocalCssCursorIdx(true, GetEffectiveRoomSnapshot().localSlot)
						: 0;
					if (static_cast<int>(slotIdx) == localSlotIdx)
					{
						g_cssVisitMiiRestore.MarkUserSelected(miiSaveSlot);
						std::lock_guard lk(g_mtx);
						g_rememberedMiiSlot = miiSaveSlot;
					}
				}
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssOnClickFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::onClickFighterIcon(r3=cssThis, r4=cursorObj, r5=actionType, r6=playerIdx, r7=fighterId) at 0x0204CC08.
		// Block fighter swaps while locked/searching/transitioning, and enforce strict slot ownership in Room mode.
		bool isOnline = false;
		bool inRoom = false;
		bool onCss = false;
		bool locked = false;
		const State curState = g_state.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode && g_onlineCssSession;
			onCss = g_onCssLive;
			locked = g_onlineCssLock || g_roomLocalReady || g_pairedCssLocalReady || g_charPickMyLocked;
		}
		if (!CanClickFighterOnOnlineCss(isOnline && onCss, locked, curState))
			return PoyoBridge::GuestHookAction::Return;
		if (inRoom && onCss)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			if (!CanEditRoomCssSlot(true, rm.localSlot, ctx.gpr[6]))
				return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssUnselectFighter(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::unselectFighter(r3=cssThis, r4=slot, r5=cursorIdx) at 0x0204CD6C.
		// Enforce strict slot ownership in Room mode, preserve Ranked Bo3 lock, and let
		// clicking your own coin with a free P1 hand cleanly unready/cancel in non-Ranked modes.
		bool isOnline = false;
		bool inRoom = false;
		bool onCss = false;
		bool locked = false;
		bool pairedRematchActive = false;
		bool charPickMyLocked = false;
		bool charPickPeerLocked = false;
		bool pairedCssLocalReady = false;
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		const State curState = g_state.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode && g_onlineCssSession;
			onCss = g_onCssLive;
			locked = g_onlineCssLock || g_roomLocalReady || g_pairedCssLocalReady || g_charPickMyLocked;
			pairedRematchActive = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			charPickMyLocked = g_charPickMyLocked;
			charPickPeerLocked = g_charPickPeerLocked;
			pairedCssLocalReady = g_pairedCssLocalReady;
			mode = g_activeSearchMode;
		}
		if (inRoom && onCss)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			if (!CanEditRoomCssSlot(true, rm.localSlot, ctx.gpr[4]))
				return PoyoBridge::GuestHookAction::Return;
		}
		const CssUnselectFighterAction action = ResolveCssUnselectFighterAction(
			isOnline && onCss, locked, curState, mode, inRoom, pairedRematchActive, charPickMyLocked, charPickPeerLocked);
		if (action == CssUnselectFighterAction::BlockWithError)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}
		if (action == CssUnselectFighterAction::UnreadyAndAllowUnselect)
		{
			if (inRoom)
			{
				RoomSetReady(false);
			}
			else if (pairedRematchActive && charPickMyLocked)
			{
				{
					std::lock_guard lk(g_mtx);
					g_charPickMyLocked = false;
					g_onlineCssLock = false;
					g_cssMsbtRefreshPending = true;
				}
				NotifyS4cpLocalUnlocked();
				SendS4cpPacket();
				BumpFilterSnapEpoch();
				UpdateOnlineCssMsbtOverrides();
			}
			else if (pairedCssLocalReady)
			{
				{
					std::lock_guard lk(g_mtx);
					g_pairedCssLocalReady = false;
					g_onlineCssLock = false;
				}
				BumpFilterSnapEpoch();
				UpdateOnlineCssMsbtOverrides();
			}
			else
			{
				CancelMatchmaking();
			}
		}
		if (onCss && isOnline)
		{
			std::lock_guard lk(g_mtx);
			g_restoredPickActive = false;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookCssNormalSetupLayout(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CharacterSelectNormalScene::onSetupLayout(r3=cssThis) at 0x020469A0.
		// When entered via BrawlOnline (For Fun / For Glory / Direct / Room), build a genuine native
		// Smash 4 Online CSS inside ui/lumen/chara + ui/lumen/chara_base instead of offline Smash!
		bool isOnlineCss = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnlineCss = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnlineCss)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t cssThis = ctx.gpr[3];
		if (cssThis < 0x10000000u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		g_inNativeRuleFlow.store(false, std::memory_order_release);
		ClearNativeRuleMsbtOverrides();
		{
			std::lock_guard lk(g_mtx);
			g_cssSceneThis = cssThis;
			g_cssExitingToMenu = false;
			g_cssBuiltForRoom = inRoom;
			ClearCssLumenWidgetCachesAndPickerLocked();
			g_cssLastPanelOccMask = 0xFFu;
			g_cssLastPanelHidePromptMask = 0xFFu;
			g_cssLastPanelWinVisMask = 0xFFu;
			g_cssLastPanelClosedMask = 0xFFu;
			g_cssLast1v1HideP2 = -1;
			g_cssLastHeaderCanEdit = -1;
			g_cssLastRulesSyncSig = 0u;
			g_cssLastTeamModeApplied = -1;
		}
		g_cssNativeRulesDirty.store(false, std::memory_order_release);

		if (inRoom)
			SyncGuestRulesFromRoomSnapshot(GetEffectiveRoomSnapshot(), false);
		ApplyOnlineCssRulesAndAutoJoin(true);
		UpdateOnlineCssMsbtOverrides();

		// Set exact retail Online announcer SE ID at cssThis + 0x3C4 (played by
		// CharacterSelectSceneBase::onEnter 0x02049C2C -> SoundMgr::PlaySe 0x031272B4, 100% mod-agnostic).
		// Suppress on match return (retail arg==3 or DirectSceneReplaceToCss), SSS return (arg==4),
		// Bo3 Game 2+ transient pass-through CSS, and Replay/Spectate pass-through so the async
		// snd_se_narration_menu load vs FadeManager->isFinished race cannot leak mode callouts.
		{
			BrawlOnlineCore::SearchMode annMode = BrawlOnlineCore::SearchMode::Unranked;
			bool annInTwos = false;
			bool annHasOptTeams = false;
			BrawlOnlineCore::RoomTeamsMode annOptTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
			uint8_t annRuleStyle = 1u;
			bool annPendingSss = false;
			bool annPendingBo3 = false;
			{
				std::lock_guard lk(g_mtx);
				annMode = g_activeSearchMode;
				annInTwos = g_inTwosPartyMode;
				annHasOptTeams = g_roomOptHasTeams;
				annOptTeams = g_roomOptTeamsMode;
				annPendingSss = g_pendingReenterStageSelectAfterCss;
				annPendingBo3 = g_pendingBo3NextGame;
				if (inRoom)
					annRuleStyle = g_roomRules.style;
			}
			if (!inRoom)
				annRuleStyle = Effective1v1Rules().style;
			bool annIsTeams = annInTwos || (annMode == BrawlOnlineCore::SearchMode::Twos) ||
			                  (annMode == BrawlOnlineCore::SearchMode::Teams);
			if (inRoom)
			{
				const auto rmAnn = GetEffectiveRoomSnapshot();
				const auto activeTeamsAnn = (rmAnn.inRoom && !annHasOptTeams)
					? rmAnn.teamsMode : (annHasOptTeams ? annOptTeams : rmAnn.teamsMode);
				annIsTeams = (activeTeamsAnn != BrawlOnlineCore::RoomTeamsMode::Ffa);
			}
			bool retailIsFirstEntry = true;
			if (g_hasCssBaseIsFirstEntry)
			{
				const uint32_t sr3 = ctx.gpr[3];
				const uint32_t sr4 = ctx.gpr[4];
				retailIsFirstEntry = (PoyoBridge::CallGuest(ctx, kVaCssBaseIsFirstEntry, cssThis) != 0u);
				ctx.gpr[3] = sr3;
				ctx.gpr[4] = sr4;
			}
			const bool returningFromMatchOrReplace =
				g_sceneReplaceFadeState.suppressCssEntryAnnouncer.exchange(false, std::memory_order_acq_rel);
			const uint32_t annSeId = ResolveOnlineCssEntryAnnouncerSeIdForVisit(
				inRoom,
				annMode,
				annIsTeams,
				annRuleStyle,
				retailIsFirstEntry,
				returningFromMatchOrReplace,
				annPendingSss,
				annPendingBo3,
				IsCliReplayModeEnabled() || Rollback::IsReplayPlaybackActive(),
				Smash4Spectate::IsEnabled());
			WriteBE32(cssThis + 964u, annSeId);
		}
		// Unlock Mii Fighter portraits, roster tile, and picker on Online/Room CSS (matches 4glory-jit + css_plugin.cpp).
		if (memory_isAddressRangeAccessible(cssThis + 0x169u, 1u))
			WriteU8(cssThis + 0x169u, 1u);

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];

		// Switch title_group/bg_mc to native Online header background ("bg_2")!
		PoyoBridge::CallGuest(ctx, 0x020499B8u, cssThis);

		const auto cssChromePlan = Smash4Theme::GetCssChromePlan();
		auto captureCustomBtnWidget = [&]() {
			// 0x02048A78 creates title_group/btn_07's Btn08CustomWidget (vtable 0x100AC470)
			// and pushes it onto cssThis + 0x17C (begin=+0x180, end=+0x184) without calling onEvent.
			if (!memory_isAddressRangeAccessible(cssThis + 0x180u, 8u))
				return;
			const uint32_t begin = ReadBE32(cssThis + 0x180u);
			const uint32_t end = ReadBE32(cssThis + 0x184u);
			if (begin < 0x10000000u || end < begin + 4u || (end - begin) > 1024u)
				return;
			const uint32_t w = ReadBE32(end - 4u);
			if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x14u, 20u) &&
			    ReadBE32(w + 0x14u) == kVaVtableBtn08CustomWidget)
			{
				g_btn08Widget.store(w, std::memory_order_release);
				g_btn08RefreshEpoch.fetch_add(1u, std::memory_order_acq_rel);
			}
		};

		const auto cssMetrics = Smash4Theme::GetCssHeaderLayoutMetrics();
		if (inRoom)
		{
			// 4-Panel Room CSS: 4 native cursors (P1..P4, with ONLY cursors[localSlot] bound to local pad!),
			// 4 player panels (type_1), native Online bg_2 header,
			// FFA/Teams (btn_02), native Stock Rules (btn_03) + native Stock Stepper (btn_04/05/06: Host-editable,
			// Guest-dimmed read-only on BOTH Vanilla & 4xM!), and native btn_07 ONLY when mounted chara.lm
			// preserves a standalone 2-line custom header button (Case A).
			WriteBE32(cssThis + 0x154u, 4u); // 4 native cursors (P1..P4) matching 4 panels; only localSlot activates!
			WriteBE32(cssThis + 0x158u, 4u); // 4 panels (Room slots 1-4)
			if (!cssMetrics.parsed || cssMetrics.hasBtn02)
				PoyoBridge::CallGuest(ctx, 0x02047658u, cssThis, 1u); // btn_02 -> Teams mode toggle (hooked in 0x028AD898)
			if (!cssMetrics.parsed || cssMetrics.hasBtn03)
				PoyoBridge::CallGuest(ctx, 0x020479C4u, cssThis);     // btn_03 -> native Smash 4 Rules (hooked in 0x02049DF0)
			if (g_hasCssSetupStockStepper && (!cssMetrics.parsed || cssMetrics.hasStockStepper))
				PoyoBridge::CallGuest(ctx, kVaCssSetupStockStepper, cssThis); // btn_04/05/06 -> native Stock < N > stepper
			if (cssChromePlan.useNativeBtn08)
			{
				PoyoBridge::CallGuest(ctx, 0x02048A78u, cssThis); // btn_07 -> Room visibility toggle (hooked in 0x028AB1B8)
				captureCustomBtnWidget();
			}
			PoyoBridge::CallGuest(ctx, 0x0204959Cu, cssThis, 0u); // type_1 -> native 4-panel Room layout!
			const auto rmSetup = GetEffectiveRoomSnapshot();
			const bool canEditSetup = (!rmSetup.inRoom || rmSetup.isHost) && (rmSetup.roomStatus == 0u);
			RoomRulesConfig setupRules{};
			bool hasOptTeamsSetup = false;
			BrawlOnlineCore::RoomTeamsMode optTeamsSetup = BrawlOnlineCore::RoomTeamsMode::Ffa;
			{
				std::lock_guard lk(g_mtx);
				setupRules = g_roomRules;
				hasOptTeamsSetup = g_roomOptHasTeams;
				optTeamsSetup = g_roomOptTeamsMode;
			}
			const auto activeTeamsSetup = (rmSetup.inRoom && !hasOptTeamsSetup)
				? rmSetup.teamsMode : (hasOptTeamsSetup ? optTeamsSetup : rmSetup.teamsMode);
			const bool wantTeamsSetup = (activeTeamsSetup != BrawlOnlineCore::RoomTeamsMode::Ffa);
			SyncNativeRules(ctx, wantTeamsSetup, setupRules);
			RefreshBtn02EmblemNative(ctx, cssThis);
			SyncCssHeaderRuleControls(ctx, cssThis, canEditSetup, true);
			{
				std::lock_guard lk(g_mtx);
				g_cssLastTeamModeApplied = wantTeamsSetup ? 1 : 0;
			}
			if (cssChromePlan.useNativeBtn08 && g_hasLumenMcSetVisible)
			{
				std::string line2Copy;
				{
					std::lock_guard lk(g_mtx);
					line2Copy = g_cssHeaderLine2;
				}
				ApplyNativeBtn08Repurpose(ctx, ResolveBtn08WidgetFromCssScene(cssThis), line2Copy);
			}
			{
				std::lock_guard lk(g_mtx);
				g_cssOfflineBtnSuppressedHits += cssChromePlan.useNativeBtn08 ? 1 : 2;
				g_cssLastHeaderCanEdit = canEditSetup ? 1 : 0;
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native Room CSS layout built (bg_2 + btn_02/03 + stepper={} + btn_07={} + canEdit={} + type_1 4-panel)",
				g_hasCssSetupStockStepper ? 1 : 0, cssChromePlan.useNativeBtn08 ? 1 : 0, canEditSetup ? 1 : 0);
		}
		else
		{
			// 1v1 Modes (Unranked / Ranked / Direct 1v1):
			// Vibrant non-clickable mode pill (btn_02 kept on bright "on" frame, disabled=1), dimmed read-only
			// Stock + live stock count (btn_03 + btn_06 on "lock" frame, < > hidden), and btn_07 (wrench hidden).
			WriteBE32(cssThis + 0x154u, 1u); // 1 local cursor (P1 only!)
			WriteBE32(cssThis + 0x158u, 2u); // 2 panels (P1 + P2 Opponent)
			WriteU8(cssThis + 0x360u, 1u);
			if (!cssMetrics.parsed || cssMetrics.hasBtn02)
				PoyoBridge::CallGuest(ctx, 0x02047658u, cssThis, 1u); // vibrant red btn_02 (locked non-clickable below)
			if (!cssMetrics.parsed || cssMetrics.hasBtn03)
				PoyoBridge::CallGuest(ctx, 0x020479C4u, cssThis);     // btn_03 (dimmed read-only below)
			if (g_hasCssSetupStockStepper && (!cssMetrics.parsed || cssMetrics.hasStockStepper))
				PoyoBridge::CallGuest(ctx, kVaCssSetupStockStepper, cssThis); // btn_06 read-only stock count (< > hidden below)
			if (cssChromePlan.useNativeBtn08)
			{
				PoyoBridge::CallGuest(ctx, 0x02048A78u, cssThis); // visible top-right btn_07 (wrench hidden, line 2 expanded!)
				captureCustomBtnWidget();
			}
			PoyoBridge::CallGuest(ctx, 0x0204964Cu, cssThis, 0u); // type_3 -> native 2-panel 1v1/2v2 layout (NO P3/P4!)
			bool isTwosSetup = false;
			{
				std::lock_guard lk(g_mtx);
				isTwosSetup = g_inTwosPartyMode || (g_activeSearchMode == BrawlOnlineCore::SearchMode::Twos);
			}
			if (isTwosSetup)
			{
				// Enforce Red (0) vs Blue (1) strictly on 2v2 Unranked queue CSS (zero Green team!).
				WriteU8(kVaCssSelectionBlock + 0u * kCssSlotStride + 0x18u + 0x05u, 0u);
				WriteU8(kVaCssSelectionBlock + 1u * kCssSlotStride + 0x18u + 0x05u, 1u);
			}
			const RoomRulesConfig setupEffRules = Effective1v1Rules();
			const uint8_t setupHandicapMode = GetActiveOnlineHandicapPolicy().handicapMode;
			const uint64_t setupRulesSig = ComputeNonRoomCssRulesSyncSig(
				isTwosSetup,
				setupEffRules.style,
				setupEffRules.stocks,
				setupEffRules.timeMinutes,
				setupEffRules.damageRatio,
				setupEffRules.teamAttack,
				setupEffRules.pauseNormal,
				setupHandicapMode);
			SyncNativeRules(ctx, isTwosSetup, setupEffRules);
			RefreshBtn02EmblemNative(ctx, cssThis);
			SyncCssHeaderRuleControls(ctx, cssThis, false, false);
			{
				std::lock_guard lk(g_mtx);
				g_cssLastTeamModeApplied = isTwosSetup ? 1 : 0;
				g_cssLastRulesSyncSig = setupRulesSig;
			}
			if (cssChromePlan.useNativeBtn08 && g_hasLumenMcSetVisible)
			{
				std::string line2Copy;
				{
					std::lock_guard lk(g_mtx);
					line2Copy = g_cssHeaderLine2;
				}
				ApplyNativeBtn08Repurpose(ctx, ResolveBtn08WidgetFromCssScene(cssThis), line2Copy);
			}
			{
				std::lock_guard lk(g_mtx);
				g_cssOfflineBtnSuppressedHits += 3;
				g_cssLastHeaderCanEdit = 0;
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native 1v1 Online CSS layout built (bg_2 + btn_02/03 + stepper={} + btn_07={} + type_3 2-panel)",
				g_hasCssSetupStockStepper ? 1 : 0, cssChromePlan.useNativeBtn08 ? 1 : 0);
		}

		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		return PoyoBridge::GuestHookAction::Return;
	}

	// Sync native Smash 4 CSS rule block (appState + 0x458: teamBattle, ruleMode, stock/time count,
	// timeMinutes, teamAttack, pauseNormal) via Smash 4's own sub_0290D068 helper so all 4 panels,
	// team flags, btn_03 (Stock/Time), and btn_06 (live Stock count) repaint immediately!
	void SyncNativeRules(PoyoBridge::GuestHookContext& ctx, bool wantTeamBattle, const RoomRulesConfig& rules) noexcept
	{
		if (!g_hasGetGameState || !g_hasResolveAppState || !g_hasSetTeamRules)
			return;
		const uint32_t teamRulesVa = VaTeamRulesScratch();
		if (teamRulesVa == 0u || !memory_isAddressRangeAccessible(teamRulesVa, 24))
			return;
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t gs = PoyoBridge::CallGuest(ctx, kVaGetGameState, kVaGlobalGameStateArg);
		const uint32_t appSt = (gs >= 0x10000000u) ? PoyoBridge::CallGuest(ctx, kVaResolveAppState, gs) : 0u;
		if (appSt >= 0x10000000u)
		{
			if (g_liveAppStateVa != appSt)
			{
				g_liveAppStateVa = appSt;
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Resolved live appState=0x{:08x} (kVaAppState=0x{:08x}, kVaCssSelectionBlock=0x{:08x})",
					appSt, kVaAppState, kVaCssSelectionBlock);
			}
		}
		if (appSt >= 0x10000000u && memory_isAddressRangeAccessible(appSt + 0x458u, 24))
		{
			const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
			const uint8_t* src = memory_getPointerFromVirtualOffset(appSt + 0x458u);
			uint8_t* dst = memory_getPointerFromVirtualOffset(teamRulesVa);
			std::memcpy(dst, src, 24);
			dst[0x00u] = wantTeamBattle ? 1u : 0u;
			dst[0x01u] = hcPol.handicapMode; // appState + 0x459: Handicap mode (0=Off, 2=On/Custom)
			dst[0x02u] = rules.customFighters ? 1u : 0u; // appState + 0x45A: Custom Fighters (#393)
			dst[0x03u] = rules.style; // 0=Time, 1=Stock
			dst[0x04u] = rules.damageRatio;
			const uint32_t countVal = static_cast<uint32_t>(std::clamp<uint8_t>(
				(rules.style == 0u) ? rules.timeMinutes : rules.stocks, 1u, 99u));
			dst[0x08u] = static_cast<uint8_t>((countVal >> 24u) & 0xFFu);
			dst[0x09u] = static_cast<uint8_t>((countVal >> 16u) & 0xFFu);
			dst[0x0Au] = static_cast<uint8_t>((countVal >> 8u) & 0xFFu);
			dst[0x0Bu] = static_cast<uint8_t>(countVal & 0xFFu);
			dst[0x0Fu] = rules.teamAttack ? 1u : 0u;
			dst[0x10u] = rules.timeMinutes;
			dst[0x11u] = rules.pauseNormal ? 1u : 0u;
			dst[0x12u] = rules.scoreDisplay ? 1u : 0u;
			dst[0x13u] = rules.damageGauge ? 1u : 0u;
			PoyoBridge::CallGuest(ctx, kVaSetTeamRules, teamRulesVa);
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
	}

	void SyncNativeTeamMode(PoyoBridge::GuestHookContext& ctx, bool wantTeamBattle) noexcept
	{
		RoomRulesConfig rules{};
		{
			std::lock_guard lk(g_mtx);
			rules = g_roomRules;
		}
		SyncNativeRules(ctx, wantTeamBattle, rules);
	}

	// Explicitly invokes Btn02Widget::refresh (0x028AD950) so btn_02's "mode" MovieClip
	// immediately switches between native mode_1 (Smash Ball emblem) and mode_2 (Team Flag emblem).
	void RefreshBtn02EmblemNative(PoyoBridge::GuestHookContext& ctx, uint32_t cssThis) noexcept
	{
		if (!g_hasBtn02Refresh || cssThis < 0x10000000u ||
		    !memory_isAddressRangeAccessible(cssThis + 0x180u, 8u))
			return;
		const uint32_t begin = ReadBE32(cssThis + 0x180u);
		const uint32_t end = ReadBE32(cssThis + 0x184u);
		if (begin < 0x10000000u || end < begin + 4u || (end - begin) > 1024u)
			return;
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		for (uint32_t p = begin; p < end; p += 4u)
		{
			const uint32_t w = ReadBE32(p);
			if (w < 0x10000000u || !memory_isAddressRangeAccessible(w + 0x14u, 0x14u))
				continue;
			if (ReadBE32(w + 0x14u) == kVaVtableBtn02Widget)
			{
				PoyoBridge::CallGuest(ctx, kVaBtn02Refresh, w);
				break;
			}
		}
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
	}

	// Applies native Smash 4 Host-editable ("on") vs Guest/1v1 read-only ("lock" dimmed + arrows hidden)
	// state to CSS header rule widgets (btn_02, btn_03, btn_04 '<', btn_05 '>', btn_06 stock count)
	// on BOTH Vanilla and modded (4xM) chara.lm layouts.
	void SyncCssHeaderRuleControls(PoyoBridge::GuestHookContext& ctx, uint32_t cssThis, bool canEditRules, bool isRoom) noexcept
	{
		if (cssThis < 0x10000000u || !memory_isAddressRangeAccessible(cssThis + 0x180u, 8u))
			return;
		const uint32_t begin = ReadBE32(cssThis + 0x180u);
		const uint32_t end = ReadBE32(cssThis + 0x184u);
		if (begin < 0x10000000u || end < begin + 4u || (end - begin) > 1024u)
			return;
		const uint32_t boolScratchVa = VaCssRuleBoolScratch();
		const bool canCallSetEnabled = g_hasCssBtnSetEnabled && boolScratchVa != 0u &&
			memory_isAddressRangeAccessible(boolScratchVa, 4u);
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		for (uint32_t p = begin; p < end; p += 4u)
		{
			const uint32_t w = ReadBE32(p);
			if (w < 0x10000000u || !memory_isAddressRangeAccessible(w + 0x14u, 0x14u))
				continue;
			const uint32_t vt = ReadBE32(w + 0x14u);
			if (vt == kVaVtableBtn02Widget)
			{
				if (isRoom)
				{
					if (canCallSetEnabled)
					{
						WriteU8(boolScratchVa, canEditRules ? 1u : 0u);
						PoyoBridge::CallGuest(ctx, kVaCssBtnSetEnabled, w, boolScratchVa);
					}
					else
					{
						WriteU8(w + 0x20u, canEditRules ? 0u : 1u);
					}
				}
				else
				{
					// Keep 1v1 mode badge ("Unranked"/"Ranked"/"Direct") on vibrant red "on" frame, non-clickable.
					WriteU8(w + 0x20u, 1u);
				}
			}
			else if (vt == kVaVtableBtn03Widget || vt == kVaVtableBtn06StockCount)
			{
				// Custom mod CSS chrome (e.g. 4xM chara.lm) uses a pale lock frame on btn_03
				// that washes out light "Stock" text; lock clicks via w+0x20 while keeping the
				// readable active frame when a mod ruleset overlay is active.
				const bool keepReadableModFrame = !canEditRules && vt == kVaVtableBtn03Widget &&
					ForGloryOnline::Extensions::IsModRulesetOverlayActiveForOnlineDefault();
				if (canCallSetEnabled && !keepReadableModFrame)
				{
					WriteU8(boolScratchVa, canEditRules ? 1u : 0u);
					PoyoBridge::CallGuest(ctx, kVaCssBtnSetEnabled, w, boolScratchVa);
				}
				else
				{
					WriteU8(w + 0x20u, canEditRules ? 0u : 1u);
				}
			}
			else if (vt == kVaVtableBtn04LeftArrow || vt == kVaVtableBtn05RightArrow)
			{
				WriteU8(w + 0x20u, canEditRules ? 0u : 1u);
				if (g_hasLumenMcSetVisible && memory_isAddressRangeAccessible(w + 0x18u, 8u))
					PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, w + 0x18u, canEditRules ? 1u : 0u);
			}
		}
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
	}

	PoyoBridge::GuestHookAction HookCssBtn02Click(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.inRoom && (!rm.isHost || rm.roomStatus != 0u))
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return PoyoBridge::GuestHookAction::Return;
			}
			const uint8_t prevMaxPlayers = rm.maxPlayers;
			RoomCycleTeamsMode();
			g_pendingCssSfx.store(1u, std::memory_order_release);
			const auto rmAfter = GetEffectiveRoomSnapshot();
			bool hasOpt = false;
			BrawlOnlineCore::RoomTeamsMode opt = BrawlOnlineCore::RoomTeamsMode::Ffa;
			{
				std::lock_guard lk(g_mtx);
				hasOpt = g_roomOptHasTeams;
				opt = g_roomOptTeamsMode;
			}
			const auto activeTeams = (rmAfter.inRoom && !hasOpt) ? rmAfter.teamsMode : (hasOpt ? opt : rmAfter.teamsMode);
			const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
			const bool capChanged = (rmAfter.inRoom && rmAfter.maxPlayers != prevMaxPlayers);
			SyncNativeTeamMode(ctx, wantTeams);
			uint32_t cssNow = 0u;
			{
				std::lock_guard lk(g_mtx);
				g_cssLastTeamModeApplied = wantTeams ? 1 : 0;
				cssNow = g_cssSceneThis;
				if (capChanged)
				{
					g_panelTexts.fill({});
					g_cssLastPanelHidePromptMask = 0xFFu;
					g_cssLastPanelClosedMask = 0xFFu;
					g_cssMsbtRefreshPending = true;
				}
			}
			if (capChanged)
			{
				const uint8_t cap = std::clamp<uint8_t>(rmAfter.maxPlayers, 2u, 8u);
				SetRoomRulesToast(
					std::string(wantTeams ? "Teams ON (" : "FFA (") + std::to_string(cap) + "P)",
					2);
			}
			RefreshBtn02EmblemNative(ctx, cssNow);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_02 clicked -> cycled Room teams mode (teams={})",
				wantTeams ? 1 : 0);
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssBtn08Click(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			if (rm.inRoom && !rm.isHost)
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return PoyoBridge::GuestHookAction::Return;
			}
			RoomCycleVisibility();
			g_pendingCssSfx.store(1u, std::memory_order_release);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_08 clicked -> cycled Room visibility");
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssBtn03ClickRules(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		bool isOnline = false;
		bool inRoom = false;
		bool wasRoomReady = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
			wasRoomReady = g_roomLocalReady;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
		{
			std::lock_guard lk(g_mtx);
			++g_cssOfflineExitBlockedHits;
			return PoyoBridge::GuestHookAction::Return;
		}
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && (!rm.isHost || rm.roomStatus != 0u))
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}
		if (ShouldUnreadyHostBeforeEnteringNativeRules(inRoom, !rm.inRoom || rm.isHost, wasRoomReady))
			RoomSetReady(false);
		PrepareAndEnterNativeRules();
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS btn_03 (0x02049DF0) clicked -> launching native RuleSequenceScene (unready={})",
			wasRoomReady ? 1 : 0);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	static PoyoBridge::GuestHookAction HandleNativeStockStepperClick(PoyoBridge::GuestHookContext& ctx, int delta) noexcept
	{
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
			return PoyoBridge::GuestHookAction::Return;
		const auto rm = GetEffectiveRoomSnapshot();
		if (rm.inRoom && (!rm.isHost || rm.roomStatus != 0u))
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}
		RoomRulesConfig cfg{};
		bool hasOptTeams = false;
		BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
		bool changed = false;
		{
			std::lock_guard lk(g_mtx);
			cfg = g_roomRules;
			hasOptTeams = g_roomOptHasTeams;
			optTeams = g_roomOptTeamsMode;
			if (cfg.style == 0u)
			{
				const int nextMins = std::clamp<int>(static_cast<int>(cfg.timeMinutes) + delta, 1, 99);
				if (nextMins != static_cast<int>(cfg.timeMinutes))
				{
					cfg.timeMinutes = static_cast<uint8_t>(nextMins);
					g_roomRules.timeMinutes = cfg.timeMinutes;
					changed = true;
				}
			}
			else
			{
				const int nextStocks = std::clamp<int>(static_cast<int>(cfg.stocks) + delta, 1, 99);
				if (nextStocks != static_cast<int>(cfg.stocks))
				{
					cfg.stocks = static_cast<uint8_t>(nextStocks);
					g_roomRules.stocks = cfg.stocks;
					changed = true;
				}
			}
		}
		if (!changed)
		{
			g_pendingCssSfx.store(3u, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}
		const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
		const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
		ApplyOnlineCssRulesAndAutoJoin(false);
		SyncNativeRules(ctx, wantTeams, cfg);
		PushRoomRulesToWire(cfg, false, false);
		UpdateOnlineCssMsbtOverrides();
		g_pendingCssSfx.store(1u, std::memory_order_release);
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] Native CSS Stock stepper {} -> style={} stocks={} time={}m",
			delta < 0 ? "<" : ">", static_cast<unsigned>(cfg.style),
			static_cast<unsigned>(cfg.stocks), static_cast<unsigned>(cfg.timeMinutes));
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssStockDecClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		return HandleNativeStockStepperClick(ctx, -1);
	}

	PoyoBridge::GuestHookAction HookCssStockIncClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		return HandleNativeStockStepperClick(ctx, +1);
	}

	PoyoBridge::GuestHookAction HookCssBlockOfflineExitReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession)
		{
			++g_cssOfflineExitBlockedHits;
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssBlockOfflineExitVoid(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// 0x020523B8 is the native Go Back (Hold-B and top-left Back arrow click) exit back to
		// MeleeLocalSequenceScene state 5 -> menus! Strictly block during Ranked Bo3 mid-set;
		// otherwise cleanly cancel search/ready/paired rematch and return to Online menus.
		bool wasOnline = false;
		bool wasLocked = false;
		bool wasInRoom = false;
		bool wasPaired = false;
		bool wasCharPick = false;
		bool pendingBetweenGame = false;
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		const State curState = g_state.load(std::memory_order_acquire);
		const bool passThroughSss = g_pendingEnterStageSelect.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			wasOnline = g_onlineCssSession;
			wasLocked = g_onlineCssLock || g_roomLocalReady || g_pairedCssLocalReady ||
			            (curState == State::Searching);
			wasInRoom = g_inRoomSessionMode;
			wasPaired = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			wasCharPick = g_charPickActive;
			mode = g_activeSearchMode;
			const bool pairedPendingEntry =
				(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
				 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
			pendingBetweenGame = IsPendingBetweenGameCssTransition(
				passThroughSss,
				g_pendingReenterStageSelectAfterCss,
				g_pendingBo3NextGame,
				g_postStrikeCharPick.active,
				pairedPendingEntry);
			if (wasOnline && (pendingBetweenGame || !CanBackOutFromOnlineCss(curState, mode, wasInRoom, wasPaired, wasCharPick)))
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked CSS Go Back (0x020523B8) during Ranked Bo3 mid-set / between-game transition (state={}, charPick={}, pendingBg={})",
					static_cast<int>(curState), wasCharPick ? 1 : 0, pendingBetweenGame ? 1 : 0);
				return PoyoBridge::GuestHookAction::Return;
			}
			if (wasOnline)
			{
				g_cssExitingToMenu = true;
				g_cssEntryLifecycle.OnCssExitCommitted();
				g_pairedCssLocalReady = false;
			}
		}
		if (!wasOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		g_sceneReplaceFadeState.suppressCssEntryAnnouncer.store(false, std::memory_order_release);
		g_returnToOnlineMenuOnExit.store(true, std::memory_order_release);
		ClearBootJoinCurtain();
		EnsureMenuCommonFullModeIfNeeded(ctx);
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] Go Back (Hold) executed (0x020523B8) -> exiting Online CSS cleanly (wasLocked={}, wasInRoom={}, wasPaired={})",
			wasLocked ? 1 : 0, wasInRoom ? 1 : 0, wasPaired ? 1 : 0);
		if (wasPaired)
		{
			DisconnectPairedRematch(true, "");
		}
		else if (wasLocked)
		{
			if (wasInRoom) RoomSetReady(false);
			else CancelMatchmaking();
		}
		if (!wasInRoom && mode == BrawlOnlineCore::SearchMode::Ranked &&
		    BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			BrawlOnlineCore::RankedOnCleanup();
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// ---- Layer C Phase 2: Native 4-Panel Room CSS click handlers & per-slot text/team hooks ----
	namespace
	{
		void ToggleEmptyRoomSlotFromClick(const BrawlOnlineCore::RoomSnapshot& rm, int panelIdx, int rslot, const char* source)
		{
			const bool curOpen = IsRoomSlotOpen(rm, rslot);
			int openCount = 0;
			for (int i = 0; i < 4 && i < static_cast<int>(rm.slots.size()); ++i)
				if (IsRoomSlotOpen(rm, i)) ++openCount;
			if ((!curOpen || openCount > 2) && RoomSetSlot(rslot, !curOpen))
			{
				const auto updatedRm = GetEffectiveRoomSnapshot();
				uint8_t cap = updatedRm.maxPlayers;
				if (cap < 2u || cap > 4u)
				{
					int updatedOpen = 0;
					for (int i = 0; i < 4 && i < static_cast<int>(updatedRm.slots.size()); ++i)
						if (IsRoomSlotOpen(updatedRm, i)) ++updatedOpen;
					cap = static_cast<uint8_t>(std::clamp(updatedOpen, 2, 4));
				}
				SetRoomRulesToast("Room slots: " + std::to_string(cap) + "P", 2);
				{
					std::lock_guard lk(g_mtx);
					g_panelTexts.fill({});
					g_cssLastPanelHidePromptMask = 0xFFu;
					g_cssLastPanelClosedMask = 0xFFu;
					g_cssMsbtRefreshPending = true;
				}
				UpdateOnlineCssMsbtOverrides();
				g_pendingCssSfx.store(1u, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room panel {} (slot {}) {} clicked -> open={}, cap={}P",
					panelIdx + 1, rslot, source, !curOpen ? 1 : 0, cap);
			}
			else
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
			}
		}
	} // namespace

	PoyoBridge::GuestHookAction HookCssPanelNameClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// "name" widget onClick(widgetThis, cursorObj) at 0x028BB95C, slot = *(int8_t*)(widgetThis + 0x18).
		bool isOnline = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
			return PoyoBridge::GuestHookAction::Return;
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			return PoyoBridge::GuestHookAction::Return;
		const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
		const auto rm = GetEffectiveRoomSnapshot();
		const int localSlot = ResolveRoomPanelClickLocalSlot(rm);
		const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
		if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
		{
			const auto& sl = rm.slots[rslot];
			if (localSlot >= 0 && rslot == localSlot)
			{
				RoomSetSitOut(rslot, !sl.sittingOut);
				{
					std::lock_guard lk(g_mtx);
					if (rslot >= 0 && rslot < 4)
						g_lastCommittedPanel[rslot] = {};
				}
				g_pendingCssSfx.store(1u, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room panel P{} name clicked -> sitOut={}", rslot + 1, !sl.sittingOut ? 1 : 0);
			}
			else if (rm.isHost && sl.occupied && rm.roomStatus == 0)
			{
				RoomSetSitOut(rslot, !sl.sittingOut);
				{
					std::lock_guard lk(g_mtx);
					if (rslot >= 0 && rslot < 4)
						g_lastCommittedPanel[rslot] = {};
				}
				g_pendingCssSfx.store(1u, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Host force sitOut P{} name clicked -> sitOut={}", rslot + 1, !sl.sittingOut ? 1 : 0);
			}
			else if (rm.isHost && !sl.occupied && rm.roomStatus == 0)
			{
				ToggleEmptyRoomSlotFromClick(rm, panelIdx, rslot, "name");
			}
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssTeamFlagClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// "team_flag" widget onClick(widgetThis, cursorObj) at 0x028BCD28, slot = *(int8_t*)(widgetThis + 0x18).
		bool isOnline = false;
		bool inRoom = false;
		bool isTwos = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
			isTwos = g_inTwosPartyMode || (g_activeSearchMode == BrawlOnlineCore::SearchMode::Twos);
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
		{
			// 2v2 Unranked queue locks team flag switching (Red vs Blue only, no manual switch).
			if (isTwos)
				g_pendingCssSfx.store(3u, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			return PoyoBridge::GuestHookAction::Return;
		const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
		const auto rm = GetEffectiveRoomSnapshot();
		const int localSlot = ResolveRoomPanelClickLocalSlot(rm);
		if (localSlot >= 0 && localSlot < 4 && panelIdx == localSlot && rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa)
		{
			const int rslot = PanelIdxToRoomSlot(rm, localSlot);
			if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
			{
				const uint8_t teamMod = (rm.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
				                         rm.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams)
					? 2u : 3u;
				const uint8_t nextTeam = static_cast<uint8_t>((rm.slots[rslot].team + 1u) % teamMod);
				RoomSetTeamColor(nextTeam);
				g_pendingCssSfx.store(1u, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room team_flag clicked -> team={}", nextTeam);
			}
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssFace2CollideClick(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// "face2_rep/collide_area" widget onClick(widgetThis, cursorObj) at 0x028B191C.
		bool isOnline = false;
		bool inRoom = false;
		bool isTwos = false;
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
			isTwos = g_inTwosPartyMode || (g_activeSearchMode == BrawlOnlineCore::SearchMode::Twos);
		}
		if (!isOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!inRoom)
		{
			if (isTwos)
				g_pendingCssSfx.store(3u, std::memory_order_release);
			return PoyoBridge::GuestHookAction::Return;
		}
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis < 0x10000000u || !memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
			return PoyoBridge::GuestHookAction::Return;
		const int panelIdx = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
		const auto rm = GetEffectiveRoomSnapshot();
		const int localSlot = ResolveRoomPanelClickLocalSlot(rm);
		const int rslot = PanelIdxToRoomSlot(rm, panelIdx);
		if (rslot >= 0 && rslot < static_cast<int>(rm.slots.size()))
		{
			const auto& sl = rm.slots[rslot];
			if (localSlot >= 0 && rslot == localSlot)
			{
				if (rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa && !sl.sittingOut)
				{
					const uint8_t teamMod = (rm.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
					                         rm.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams)
						? 2u : 3u;
					const uint8_t nextTeam = static_cast<uint8_t>((sl.team + 1u) % teamMod);
					RoomSetTeamColor(nextTeam);
					g_pendingCssSfx.store(1u, std::memory_order_release);
				}
				else
				{
					RoomSetSitOut(rslot, !sl.sittingOut);
					{
						std::lock_guard lk(g_mtx);
						if (rslot >= 0 && rslot < 4)
							g_lastCommittedPanel[rslot] = {};
					}
					g_pendingCssSfx.store(1u, std::memory_order_release);
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room panel P{} plate clicked -> sitOut={}",
						rslot + 1, !sl.sittingOut ? 1 : 0);
				}
			}
			else if (rslot != localSlot && rm.isHost && sl.occupied && rm.roomStatus == 0)
			{
				std::lock_guard lk(g_mtx);
				g_directKickHoldSlot = rslot;
				g_directKickHoldFrames = 1;
			}
			else if (rslot != localSlot && rm.isHost && !sl.occupied && rm.roomStatus == 0)
			{
				ToggleEmptyRoomSlotFromClick(rm, panelIdx, rslot, "panel");
			}
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssIsCostumeOccupied(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::isCostumeOccupied(r3=fighterId, r4=costumeId, r5=slot) @ 0x02909C30.
		// Online CSS only: allow selecting and cycling onto costumes held by other room slots.
		// Offline/local Smash runs original retail duplicate-costume skipping untouched.
		bool onlineCss = false;
		{
			std::lock_guard lk(g_mtx);
			onlineCss = g_onlineCssSession;
		}
		if (!ShouldAllowDuplicateCssCostume(onlineCss))
			return PoyoBridge::GuestHookAction::RunOriginal;
		ctx.gpr[3] = 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssDedupSlotCostume(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::dedupSlotCostume(r3=LocalCssBlock*, r4=slot, r5=costumeId) @ 0x0290A05C.
		// Called by CSS::commitSlotEntry (0x0290ADA4 @ 0x0290B184) to re-bump duplicate costumes
		// across all 8 CSS slots. Online CSS preserves requested costumes unchanged while keeping
		// retail empty-slot behavior (fighterId == 0xFF -> 0); offline/local Smash runs untouched.
		bool onlineCss = false;
		{
			std::lock_guard lk(g_mtx);
			onlineCss = g_onlineCssSession;
		}
		if (!ShouldAllowDuplicateCssCostume(onlineCss))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t blockVa = ctx.gpr[3];
		const uint32_t slot = ctx.gpr[4];
		if (slot < 8u && blockVa >= 0x10000000u &&
		    memory_isAddressRangeAccessible(blockVa + slot * kCssSlotStride + 0x18u + 0x02u, 1u) &&
		    ReadU8(blockVa + slot * kCssSlotStride + 0x18u + 0x02u) == 0xFFu)
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		ctx.gpr[3] = ctx.gpr[5] & 0xFFu;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssPanelWidgetDispatch(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssRegisterSlotNametag(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssPanelNameRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Track which panel slot (0..3) is currently refreshing its "name" widget.
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
		{
			const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			if (s >= 0 && s < 4)
			{
				std::lock_guard lk(g_mtx);
				g_activePanelWidgetSlot = s;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssTeamFlagUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
		{
			const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			if (s >= 0 && s < 4)
			{
				std::lock_guard lk(g_mtx);
				g_activePanelWidgetSlot = s;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssPanelFrameUpdateTeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
		{
			const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			if (s >= 0 && s < 4)
			{
				std::lock_guard lk(g_mtx);
				g_activePanelWidgetSlot = s;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssPanelFrameBuildLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x19u, 1))
		{
			const int8_t s = static_cast<int8_t>(ReadU8(widgetThis + 0x18u));
			if (s >= 0 && s < 4)
			{
				std::lock_guard lk(g_mtx);
				g_activePanelWidgetSlot = s;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// Per-panel MSBT pool slots are declared above (kPanelNamePoolSlotBase = 96u, kPanelStatusPoolSlotBase = 100u).

	PoyoBridge::GuestHookAction HookCssLumenSetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Lumen::SetTextByLabel(r3=node, r4=fieldNamePtr, r5=msbtLabelPtr) at 0x0309A41C.
		bool inRoom = false;
		int8_t activeSlot = -1;
		{
			std::lock_guard lk(g_mtx);
			if (!g_onlineCssSession)
				return PoyoBridge::GuestHookAction::RunOriginal;
			inRoom = g_inRoomSessionMode;
			activeSlot = g_activePanelWidgetSlot;
		}
		const uint32_t node = ctx.gpr[3];
		const uint32_t fieldPtr = ctx.gpr[4];
		const uint32_t labelPtr = ctx.gpr[5];
		if (g_logMsbtLabels && node >= 0x10000000u && fieldPtr >= 0x02000000u && labelPtr >= 0x02000000u)
		{
			char fbuf[48]{}, lbuf[48]{};
			if (memory_isAddressRangeAccessible(fieldPtr, 4))
				std::strncpy(fbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(fieldPtr)), sizeof(fbuf) - 1);
			if (memory_isAddressRangeAccessible(labelPtr, 4))
				std::strncpy(lbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr)), sizeof(lbuf) - 1);
			const uint32_t doc = memory_isAddressRangeAccessible(node + 44u, 4) ? ReadBE32(node + 44u) : 0u;
			std::string key = std::to_string(doc) + ":" + fbuf + ":" + lbuf;
			std::lock_guard lk(g_mtx);
			if (g_loggedCssTextCalls.size() < 64 && g_loggedCssTextCalls.insert(key).second)
				cemuLog_log(LogType::Force, "[Smash4CssText] slot={} doc=0x{:08x} field='{}' label='{}'",
					static_cast<int>(activeSlot), doc, fbuf, lbuf);
		}
		if (inRoom && node >= 0x10000000u && memory_isAddressRangeAccessible(node + 44u, 4) &&
		    labelPtr >= 0x02000000u && memory_isAddressRangeAccessible(labelPtr, 12))
		{
			const char* lbl = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr));
			const bool isNameLbl = (std::strncmp(lbl, "MmelChara_46", 12) == 0);
			const bool isStatusLbl = (std::strncmp(lbl, "MmelChara_57", 12) == 0 ||
			                          std::strncmp(lbl, "MmelChara_176", 13) == 0 ||
			                          std::strncmp(lbl, "MmelChara_47", 12) == 0);
			if ((isNameLbl || isStatusLbl) && activeSlot >= 0 && activeSlot < 4)
			{
				const uint32_t doc = ReadBE32(node + 44u);
				if (doc >= 0x10000000u)
				{
					std::lock_guard lk(g_mtx);
					bool found = false;
					for (auto& b : g_panelLumenBindings)
					{
						if (b.lumenDoc == doc && b.isStatus == isStatusLbl)
						{
							b.panelSlot = activeSlot;
							found = true;
							break;
						}
					}
					if (!found && g_panelLumenBindings.size() < 32)
						g_panelLumenBindings.push_back({ doc, 0u, 0u, activeSlot, isStatusLbl });
				}
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	static bool ComputeCurrentOnlineCssMayLockLocked(bool passThroughSss) noexcept
	{
		const bool pairedRematchActive = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
		const bool pairedPendingEntry =
			(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
			 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
		const bool pendingBetweenGame = IsPendingBetweenGameCssTransition(
			passThroughSss,
			g_pendingReenterStageSelectAfterCss,
			g_pendingBo3NextGame,
			g_postStrikeCharPick.active,
			pairedPendingEntry);
		const int cpLocalSlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
		return ComputeOnlineCssMayLock(
			g_charPickActive,
			pairedRematchActive,
			g_postStrikeCharPick.active,
			g_charPickWinnerSlot,
			cpLocalSlot,
			g_charPickMyLocked,
			g_charPickPeerLocked,
			pendingBetweenGame);
	}

	void TriggerOnlineCssStart()
	{
		// Fail closed outside CssInteractive / CharPick or while inside MeleeScene (prevents #50 white-screen hijack).
		if (!CanTriggerOnlineCssStart(GetMatchLifecyclePhase(), g_inMeleeScene.load(std::memory_order_acquire)))
			return;
		bool coinPlaced = false;
		bool inRoom = false;
		bool locked = false;
		bool charPick = false;
		bool inTwos = false;
		bool postStrikePending = false;
		bool pendingBetweenGame = false;
		bool mayLockNow = true;
		int cpWinSlot = -1;
		int cpMySlot = 0;
		uint8_t cpPeerFid = 0xFF;
		uint8_t liveFid = 0xFF;
		uint8_t liveCid = 0;
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		const bool passThroughSss = g_pendingEnterStageSelect.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			coinPlaced = g_localCoinPlaced;
			inRoom = g_inRoomSessionMode;
			locked = g_onlineCssLock || g_roomLocalReady;
			charPick = g_charPickActive;
			inTwos = g_inTwosPartyMode;
			postStrikePending = g_postStrikeCharPick.active;
			const bool pairedPendingEntry =
				(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
				 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
			pendingBetweenGame = IsPendingBetweenGameCssTransition(
				passThroughSss,
				g_pendingReenterStageSelectAfterCss,
				g_pendingBo3NextGame,
				g_postStrikeCharPick.active,
				pairedPendingEntry);
			mayLockNow = ComputeCurrentOnlineCssMayLockLocked(passThroughSss);
			cpWinSlot = g_charPickWinnerSlot;
			cpMySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
			cpPeerFid = g_charPickPeerFighter;
			liveFid = g_localLiveFighterId;
			liveCid = g_localLiveCostumeId;
			mode = g_activeSearchMode;
		}
		// Selection entries stay 1:1 with room slots (localSlot = rm.localSlot in Room mode, 0 in 1v1).
		// Check Room watching / sittingOut BEFORE `locked` so pressing START while sitting out
		// always un-sits-out cleanly (even if a stale lock existed) and pressing START while
		// watching RoomWatch never flips local ready/lock latches.
		BrawlOnlineCore::RoomSnapshot rm{};
		bool localSittingOut = false;
		bool localWatching = false;
		if (inRoom)
		{
			rm = GetEffectiveRoomSnapshot();
			if (rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()))
			{
				localSittingOut = rm.slots[rm.localSlot].sittingOut;
				localWatching = rm.slots[rm.localSlot].watching;
			}
		}
		const RoomCssStartAction roomStartAction = ResolveRoomCssStartAction(
			inRoom, localSittingOut, localWatching, locked, postStrikePending);
		if (roomStartAction == RoomCssStartAction::Block)
			return;
		if (roomStartAction == RoomCssStartAction::UnSitOut)
		{
			if (rm.localSlot < 0 || rm.localSlot >= static_cast<int>(rm.slots.size()))
				return;
			if (rm.rotationPolicy != 0u && FindRoomSlotBenchQueuePos(rm, rm.localSlot) > 0u)
			{
				std::lock_guard lk(g_mtx);
				SetTransientCssErrorLocked("In rotation queue - waiting for your turn", 2);
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return;
			}
			if (rm.rotationPolicy == 0u && rm.localSlot >= 4)
				return;
			RoomSetSitOut(rm.localSlot, false);
			if (rm.localSlot < 4)
			{
				std::lock_guard lk(g_mtx);
				g_lastCommittedPanel[rm.localSlot] = {};
			}
			g_pendingCssSfx.store(1u, std::memory_order_release);
			return;
		}
		const OnlineCssStartGateResult startGate = EvaluateOnlineCssStartGate(
			locked, postStrikePending, pendingBetweenGame, charPick, mayLockNow, cpWinSlot, cpMySlot);
		if (startGate != OnlineCssStartGateResult::Allow)
		{
			if (startGate == OnlineCssStartGateResult::BlockWaitForWinnerToast)
			{
				std::lock_guard lk(g_mtx);
				SetTransientCssErrorLocked("Wait for winner to pick", 2);
			}
			return;
		}
		const int localSlot = ResolveLocalCssCursorIdx(inRoom, rm.localSlot);
		if (localSlot < 0)
			return;
		const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
		if (memory_isAddressRangeAccessible(sb + 0x18u + 0x08u, 1))
		{
			const uint8_t memFid = ReadU8(sb + 0x18u + 0x02u);
			const uint8_t memCid = ReadU8(sb + 0x18u + 0x04u);
			if (memFid != 0xFFu)
			{
				liveFid = memFid;
				liveCid = memCid;
			}
		}

		bool autoDropped = false;
		if (IsLocalCoinHeldInHandForSlot(localSlot) && liveFid != 0xFFu)
		{
			uint8_t team = 0u;
			if (inRoom)
			{
				bool hasOptTeams = false;
				BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
				{
					std::lock_guard lk(g_mtx);
					hasOptTeams = g_roomOptHasTeams;
					optTeams = g_roomOptTeamsMode;
				}
				const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
				const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
				if (wantTeams && localSlot < static_cast<int>(rm.slots.size()))
					team = rm.slots[localSlot].team;
			}
			WriteU8(sb + 0x18u + 0x02u, liveFid);
			WriteU8(sb + 0x18u + 0x04u, liveCid);
			WriteU8(sb + 0x18u + 0x05u, team);
			WriteU8(sb + 0x18u + 0x06u, 2u);
			WriteU8(sb + 0x18u + 0x07u, liveFid);
			WriteU8(sb + 0x18u + 0x08u, liveCid);
			bool autoDropCustomFighters = false;
			{
				std::lock_guard lk(g_mtx);
				autoDropCustomFighters = ResolveEffectiveRoomCustomFighters(g_inRoomSessionMode, g_roomRules.customFighters);
			}
			ClearNonMiiCssSlotCustomMoveFields(sb, 2u, liveFid, autoDropCustomFighters);
			uint32_t autoDropPreservedMiiSlot = kMiiSlotInvalid;
			bool autoDropAllowCustomSize = false;
			const bool userPickedMiiAutoDrop = g_cssVisitMiiRestore.HasUserSelected();
			{
				const uint32_t liveMiiSlot = (liveFid >= 1u && liveFid <= 3u && memory_isAddressRangeAccessible(sb + 0x18u + 0x40u, 4u))
					? ReadBE32(sb + 0x18u + 0x40u) : 0xFFFFFFFFu;
				std::lock_guard lk(g_mtx);
				const uint32_t preservedMiiSlot = ForGloryOnline::Hygiene::ResolveObservedCssRememberedMiiSlot(
					liveFid, liveMiiSlot, g_rememberedFighterId, g_rememberedMiiSlot, /*cssFrame=*/0u,
					ForGloryOnline::Hygiene::kCssNameTagSettleFrame, /*customMiiRestoredThisVisit=*/false,
					userPickedMiiAutoDrop);
				autoDropPreservedMiiSlot = preservedMiiSlot;
				autoDropAllowCustomSize = g_activeSetup.allowCustomMiiSize;
				g_localCoinPlaced = true;
				g_localLiveFighterId = liveFid;
				g_localLiveCostumeId = liveCid;
				g_hasRememberedPick = true;
				g_rememberedFighterId = liveFid;
				g_rememberedCostumeId = liveCid;
				g_rememberedMiiSlot = preservedMiiSlot;
				g_pendingLocalCommit = true;
				g_pendingLocalCommitSlot = localSlot;
				g_pendingLocalCommitFid = liveFid;
				g_pendingLocalCommitCid = liveCid;
				g_pendingLocalCommitTeam = team;
				g_cssCoinPosSync.InvalidateSlot(localSlot);
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (liveFid >= 1u && liveFid <= 3u && localSlot >= 0 && localSlot < 8)
			{
				const smash4_online::CssMiiSpecialsOverride miiSpecSnap = SnapshotCssMiiSpecialsOverride();
				const uint32_t restoredSlot = ForGloryOnline::Extensions::RestoreCustomMiiToGuestCssSlot(
					static_cast<uint32_t>(localSlot),
					liveFid,
					autoDropPreservedMiiSlot,
					autoDropAllowCustomSize,
					/*injectGuestMiiManager=*/true,
					miiSpecSnap.active ? &miiSpecSnap : nullptr);
				if (restoredSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots)
				{
					std::lock_guard lk(g_mtx);
					g_rememberedMiiSlot = restoredSlot;
				}
			}
#endif
			coinPlaced = true;
			autoDropped = true;
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] START auto-dropped coin onto slot={} fighter={} costume={} team={}",
				localSlot, static_cast<unsigned>(liveFid), static_cast<unsigned>(liveCid), static_cast<unsigned>(team));
		}

		if (!coinPlaced || liveFid == 0xFFu)
		{
			std::lock_guard lk(g_mtx);
			const auto nowErr = std::chrono::steady_clock::now();
			if (!ShouldPreserveActiveRejectionOverSelectCharError(
			        nowErr < g_onlineCssErrorUntil, g_onlineCssTransientError))
			{
				SetTransientCssErrorLocked("Select your character first", 2);
			}
			return;
		}
		if (!charPick)
		{
			std::lock_guard lk(g_mtx);
			g_hasRememberedPick = true;
			g_rememberedFighterId = liveFid;
			g_rememberedCostumeId = liveCid;
			g_prePracticeCssPick.Reset();
		}
		// Snapshot live _pcrCol[localSlot] at lock-in BEFORE any BaseSnapshot restore so fast
		// color cycling or resetting back to default 0xFF sends the exact live color.
		const uint8_t lockedPortCol = SnapshotLiveLocalPortColor(localSlot, true);
		if (charPick)
		{
			if (cpWinSlot >= 0 && cpWinSlot != cpMySlot && cpPeerFid == 0xFFu)
			{
				std::lock_guard lk(g_mtx);
				SetTransientCssErrorLocked("Wait for winner to pick", 2);
				return;
			}
			bool lockedHasKc = false;
			std::array<uint8_t, 60> lockedKc{};
			std::string lockedTag;
			SnapshotLocalKeyConfigAndNameTagForMatch(localSlot, /*projectForNetplay=*/true, lockedHasKc, lockedKc, lockedTag);
#if defined(ENABLE_4GLORY_PLUGIN)
			lockedTag = smash4_online::filter_synced_custom_nametag(lockedTag);
#endif
			const uint8_t lockedFid = (liveFid != 0xFFu) ? liveFid : 4u;
			bool allowCustomSizeNow = false;
			uint32_t preRemMiiSlot = kMiiSlotInvalid;
			uint8_t preRemFid = 0xFFu;
			uint32_t cssFrameNow = 0u;
			{
				std::lock_guard lk(g_mtx);
				allowCustomSizeNow = g_activeSetup.allowCustomMiiSize;
				preRemMiiSlot = g_rememberedMiiSlot;
				preRemFid = g_rememberedFighterId;
				cssFrameNow = g_cssUpdateFrame;
			}
			const bool userPickedMiiLockIn = !autoDropped && g_cssVisitMiiRestore.HasUserSelected();
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsMiiUiFighter(lockedFid) && localSlot >= 0 && localSlot < 8)
			{
				const uint32_t preLiveMiiSlot = memory_isAddressRangeAccessible(sb + 0x18u + 0x40u, 4u)
					? ReadBE32(sb + 0x18u + 0x40u)
					: kMiiSlotInvalid;
				const bool miiRestoredPre = !autoDropped && g_cssVisitMiiRestore.IsRestored();
				const uint32_t wantedMiiSlot = ForGloryOnline::Hygiene::ResolveObservedCssRememberedMiiSlot(
					lockedFid, preLiveMiiSlot, preRemFid, preRemMiiSlot,
					autoDropped ? 0u : cssFrameNow,
					ForGloryOnline::Hygiene::kCssNameTagSettleFrame,
					miiRestoredPre,
					userPickedMiiLockIn);
				if (!userPickedMiiLockIn &&
				    wantedMiiSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots &&
				    (autoDropped || preLiveMiiSlot != wantedMiiSlot))
				{
					const smash4_online::CssMiiSpecialsOverride miiSpecSnap = SnapshotCssMiiSpecialsOverride();
					const uint32_t restoredSlot = ForGloryOnline::Extensions::RestoreCustomMiiToGuestCssSlot(
						static_cast<uint32_t>(localSlot),
						lockedFid,
						wantedMiiSlot,
						allowCustomSizeNow,
						/*injectGuestMiiManager=*/true,
						miiSpecSnap.active ? &miiSpecSnap : nullptr);
					if (restoredSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots)
					{
						std::lock_guard lk(g_mtx);
						g_rememberedMiiSlot = restoredSlot;
					}
				}
			}
#endif
			const uint32_t liveMiiSlotNow = (IsMiiUiFighter(lockedFid) && memory_isAddressRangeAccessible(sb + 0x18u + 0x40u, 4u))
				? ReadBE32(sb + 0x18u + 0x40u)
				: kMiiSlotInvalid;
			uint32_t remMiiSlotNow = kMiiSlotInvalid;
			bool roomCustomFightersLockIn = false;
			{
				std::lock_guard lk(g_mtx);
				allowCustomSizeNow = g_activeSetup.allowCustomMiiSize;
				roomCustomFightersLockIn = ResolveEffectiveRoomCustomFighters(g_inRoomSessionMode, g_roomRules.customFighters);
				g_rememberedMiiSlot = ForGloryOnline::Hygiene::ResolveObservedCssRememberedMiiSlot(
					lockedFid, liveMiiSlotNow, g_rememberedFighterId, g_rememberedMiiSlot,
					autoDropped ? 0u : g_cssUpdateFrame,
					ForGloryOnline::Hygiene::kCssNameTagSettleFrame,
					!autoDropped && g_cssVisitMiiRestore.IsRestored(),
					userPickedMiiLockIn);
				remMiiSlotNow = g_rememberedMiiSlot;
			}
			PlayerSetup lockedMiiScratch{};
			lockedMiiScratch.fighterId = lockedFid;
			if (IsMiiUiFighter(lockedFid))
			{
				PopulateLocalPlayerMiiForSlot(static_cast<uint32_t>(std::max(localSlot, 0)),
				                              allowCustomSizeNow, remMiiSlotNow, lockedMiiScratch,
				                              userPickedMiiLockIn);
			}
			else if (roomCustomFightersLockIn)
			{
				std::array<uint8_t, 4> liveSp{};
				const bool hasLiveSp = memory_isAddressRangeAccessible(sb + 0x18u + 0x0Cu, 4u);
				if (hasLiveSp)
				{
					for (size_t i = 0u; i < 4u; ++i)
						liveSp[i] = ReadU8(sb + 0x18u + 0x0Cu + static_cast<uint32_t>(i));
				}
				lockedMiiScratch.customSpecials = ResolveS4cpLockedNonMiiCustomSpecials(
					true, lockedFid, hasLiveSp, liveSp);
			}
			const EffectiveHandicapPolicy liveHcPol = GetActiveOnlineHandicapPolicy();
			const uint8_t rawLiveHcIdx = memory_isAddressRangeAccessible(sb + 0x18u + 0x00u, 1u)
				? ReadU8(sb + 0x18u + 0x00u)
				: 0u;
			{
				std::lock_guard lk(g_mtx);
				g_charPickMyLocked = true;
				g_onlineCssLock = true;
				auto& dst = g_activeSetup.players[cpMySlot];
				dst.fighterId = lockedFid;
				dst.costumeId = CanonicalizeLocalWireCostumeId(
					lockedFid, liveCid, GetLocalRandomWireByte());
				dst.portColor = lockedPortCol;
				dst.handicapIdx = ResolveS4cpLockedHandicapIdx(
					liveHcPol, /*onCssLive=*/true, rawLiveHcIdx, g_rememberedRoomHandicapIdx);
				const bool keepExistingKc = ShouldPreserveExistingSlotKeyConfigOnLockIn(
					lockedHasKc,
					dst.hasKeyConfig,
					g_restoredNameTagThisCssVisit.load(std::memory_order_acquire),
					IsCssNameTagTransitionPendingLocked());
				if (!keepExistingKc)
				{
					dst.hasKeyConfig = lockedHasKc;
					dst.keyConfig = lockedHasKc ? lockedKc : std::array<uint8_t, 60>{};
					dst.nametag = lockedTag;
				}
				dst.hasMii = lockedMiiScratch.hasMii;
				dst.miiClass = lockedMiiScratch.miiClass;
				dst.miiVoice = lockedMiiScratch.miiVoice;
				dst.miiHatId = lockedMiiScratch.miiHatId;
				dst.miiOutfitId = lockedMiiScratch.miiOutfitId;
				dst.miiFavColor = lockedMiiScratch.miiFavColor;
				dst.miiCustomSize = lockedMiiScratch.miiCustomSize;
				dst.miiStoreData = lockedMiiScratch.miiStoreData;
				dst.customSpecials = lockedMiiScratch.customSpecials;
				if (cpWinSlot >= 0 && cpMySlot == cpWinSlot)
				{
					// Winner locked in Ranked Bo3 Game 2+: give loser a full 45s counterpick window (+3s grace +15s wait).
					g_charPickDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(kCharPickSeconds);
					g_cssLastCharPickSecRendered = -1;
				}
				g_cssMsbtRefreshPending = true;
			}
			SendS4cpPacket();
			g_resetInputEdgesMask.store(0x07u, std::memory_order_release);
			BumpFilterSnapEpoch();
			UpdateOnlineCssMsbtOverrides();
			g_pendingCssSfx.store(1u, std::memory_order_release);
			{
				const std::string fields =
					std::string("{\"context\":\"char_pick\",\"slot\":") + std::to_string(cpMySlot) +
					",\"fighter\":" + std::to_string(static_cast<unsigned>(lockedFid)) +
					",\"costume\":" + std::to_string(static_cast<unsigned>(liveCid)) + "}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"css_lock",
					Rollback::GetBootSwapCount(),
					GetCurrentSceneName(),
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(g_state.load(std::memory_order_acquire)),
					fields);
			}
			return;
		}
		if (inTwos)
		{
			{
				const std::string fields =
					std::string("{\"context\":\"twos\",\"slot\":") + std::to_string(localSlot) +
					",\"fighter\":" + std::to_string(static_cast<unsigned>(liveFid)) +
					",\"costume\":" + std::to_string(static_cast<unsigned>(liveCid)) + "}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"css_lock",
					Rollback::GetBootSwapCount(),
					GetCurrentSceneName(),
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(g_state.load(std::memory_order_acquire)),
					fields);
			}
			StartMatchmaking(BrawlOnlineCore::SearchMode::Twos, {});
			return;
		}
		if (inRoom)
		{
			if (rm.joining)
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return;
			}
			if (!autoDropped && (IsLocalCoinHeldInHandForSlot(localSlot) || ReadU8(sb + 0x1Eu) != 2u))
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return;
			}
			uint8_t activePlayingCnt = 0u;
			uint8_t occupiedCnt = 0u;
			bool localSittingOut = false;
			bool localWatching = false;
			for (size_t si = 0; si < rm.slots.size(); ++si)
			{
				const auto& sl = rm.slots[si];
				if (sl.occupied)
				{
					++occupiedCnt;
					if (!sl.sittingOut && !sl.watching)
						++activePlayingCnt;
					if (static_cast<int>(si) == rm.localSlot)
					{
						localSittingOut = sl.sittingOut;
						localWatching = sl.watching;
					}
				}
			}
			const WaitingRoomConfig wrCfg = GetLocalWaitingRoomConfigFromEnv();
			bool canEnterRoomWaiting = false;
			{
				std::lock_guard lk(g_mtx);
				const bool alreadyStagingOrInPractice =
					g_inPracticeQueue.load(std::memory_order_acquire) ||
					g_awaitingPracticeLaunch.load(std::memory_order_acquire) ||
					g_pendingEnterPractice.load(std::memory_order_acquire);
				canEnterRoomWaiting = EvaluatePublicRoomWaitingRoomEligibility(
					wrCfg,
					g_inRoomSessionMode,
					rm.inRoom,
					rm.visibility == BrawlOnlineCore::RoomVisibility::Public,
					rm.roomStatus,
					occupiedCnt,
					localSittingOut,
					localWatching,
					g_state.load(std::memory_order_acquire),
					g_charPickActive,
					g_inOnlineStageStrike.load(std::memory_order_acquire),
					g_inNativeRuleFlow.load(std::memory_order_acquire),
					g_pendingLaunch,
					g_hasActiveHandover || g_hasPendingNetHandover,
					Rollback::HasBaseSnapshot(),
					HasAllPracticeQueueCapabilities(),
					alreadyStagingOrInPractice);
				if (canEnterRoomWaiting)
				{
					if (liveFid != 0xFFu)
					{
						g_hasRememberedPick = true;
						g_rememberedFighterId = liveFid;
						g_rememberedCostumeId = liveCid;
					}
					g_roomLocalReady = false;
					g_onlineCssLock = true;
					g_onlineCssTransientError.clear();
				}
			}
			if (canEnterRoomWaiting)
			{
				g_waitingRoomState.isRoomWaiting.store(true, std::memory_order_release);
				g_pendingEnterPractice.store(true, std::memory_order_release);
				g_pendingCssSfx.store(1u, std::memory_order_release);
				BumpFilterSnapEpoch();
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force,
					"[Smash4Online] Solo Public Room -> staging Waiting Room (fid={}, cid={}, cpu={}, cpuLv={})",
					static_cast<unsigned>(liveFid), static_cast<unsigned>(liveCid),
					wrCfg.SpawnCpu() ? 1 : 0, static_cast<unsigned>(wrCfg.cpuLevel));
				return;
			}
			if (activePlayingCnt < 2u)
			{
				std::lock_guard lk(g_mtx);
				SetTransientCssErrorLocked("Need 2 players", 2);
			}
			RoomSetReady(true);
			g_pendingCssSfx.store(1u, std::memory_order_release);
			{
				const std::string fields =
					std::string("{\"context\":\"room\",\"slot\":") + std::to_string(localSlot) +
					",\"is_host\":" + (rm.isHost ? "true" : "false") +
					",\"fighter\":" + std::to_string(static_cast<unsigned>(liveFid)) +
					",\"costume\":" + std::to_string(static_cast<unsigned>(liveCid)) + "}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"css_lock",
					Rollback::GetBootSwapCount(),
					GetCurrentSceneName(),
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(g_state.load(std::memory_order_acquire)),
					fields);
			}
		}
		else if (mode == BrawlOnlineCore::SearchMode::Direct)
		{
			std::string activeDirectCode;
			{
				std::lock_guard lk(g_mtx);
				activeDirectCode = g_activeConnectCode;
			}
			if (!activeDirectCode.empty())
			{
				{
					const std::string fields =
						std::string("{\"context\":\"direct\",\"slot\":") + std::to_string(localSlot) +
						",\"fighter\":" + std::to_string(static_cast<unsigned>(liveFid)) +
						",\"costume\":" + std::to_string(static_cast<unsigned>(liveCid)) + "}";
					ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
						"css_lock",
						Rollback::GetBootSwapCount(),
						GetCurrentSceneName(),
						ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
						StateToString(g_state.load(std::memory_order_acquire)),
						fields);
				}
				StartMatchmaking(BrawlOnlineCore::SearchMode::Direct, activeDirectCode);
			}
			else
			{
				{
					std::lock_guard lk(g_mtx);
					g_keypadOpenedFromCss = true;
				}
				OpenCodePrompt(CodePromptKind::DirectConnectCode);
			}
		}
		else
		{
			{
				const std::string fields =
					std::string("{\"context\":\"queue\",\"mode\":") + std::to_string(static_cast<int>(mode)) +
					",\"slot\":" + std::to_string(localSlot) +
					",\"fighter\":" + std::to_string(static_cast<unsigned>(liveFid)) +
					",\"costume\":" + std::to_string(static_cast<unsigned>(liveCid)) + "}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"css_lock",
					Rollback::GetBootSwapCount(),
					GetCurrentSceneName(),
					ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
					StateToString(g_state.load(std::memory_order_acquire)),
					fields);
			}
			StartMatchmaking(mode, {});
		}
	}

	PoyoBridge::GuestHookAction HookCssOnReadyBannerPressed(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// CharacterSelectBaseScene::onReadyBannerPressed(r3=cssThis) at 0x02051A58.
		// When P1 clicks Smash 4's flaming READY TO FIGHT! banner directly with their hand cursor on Online CSS,
		// trigger BrawlOnline matchmaking / Room Ready instead of launching offline Stage Select!
		// On Offline Local Smash / Training CSS, block pressing READY TO FIGHT! strictly while any
		// local player's Mii Specials picker is open.
		bool isOnline = false;
		bool mayLock = true;
		bool miiPickerOpen = false;
		bool offlineHideBanner = false;
		const bool pendingSssAtom = g_pendingEnterStageSelect.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			mayLock = ComputeCurrentOnlineCssMayLockLocked(pendingSssAtom);
			miiPickerOpen = IsCssMiiSpecialsPickerOpenLocked();
#if defined(ENABLE_4GLORY_PLUGIN)
			offlineHideBanner = ShouldHideOfflineCssReadyBanner(
				isOnline, g_offlineCssSceneKind, IsAnyOfflineCssMiiSpecialsPickerOpenLocked());
#endif
		}
		if (!isOnline)
			return offlineHideBanner ? PoyoBridge::GuestHookAction::Return : PoyoBridge::GuestHookAction::RunOriginal;
		if (!mayLock || miiPickerOpen)
			return PoyoBridge::GuestHookAction::Return;
		TriggerOnlineCssStart();
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssIsReadyToFight(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::isReadyToFight() at 0x0290CD88 (queried every frame by readyObj::updateDisplay at 0x028AED58).
		// In Online CSS, return 1 ONLY when the local player has placed their coin, mayLock is true,
		// and the modal Mii Specials picker is closed (never cover P1 card top while editing specials).
		// In Offline Local Smash / Training CSS, return 0 strictly while any local Mii Specials picker is open.
		bool isOnline = false;
		bool inRoom = false;
		bool coinPlaced = false;
		bool cssLock = false;
		bool roomReady = false;
		bool passThroughSss = false;
		bool mayLock = true;
		bool miiPickerOpen = false;
		bool offlineHideBanner = false;
		const bool pendingSssAtom = g_pendingEnterStageSelect.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
			coinPlaced = g_localCoinPlaced;
			cssLock = g_onlineCssLock;
			roomReady = g_roomLocalReady;
			const bool pairedPendingEntry =
				(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
				 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
			passThroughSss = IsPendingBetweenGameCssTransition(
				pendingSssAtom, g_pendingReenterStageSelectAfterCss, g_pendingBo3NextGame,
				g_postStrikeCharPick.active, pairedPendingEntry);
			mayLock = ComputeCurrentOnlineCssMayLockLocked(pendingSssAtom);
			miiPickerOpen = IsCssMiiSpecialsPickerOpenLocked();
#if defined(ENABLE_4GLORY_PLUGIN)
			offlineHideBanner = ShouldHideOfflineCssReadyBanner(
				isOnline, g_offlineCssSceneKind, IsAnyOfflineCssMiiSpecialsPickerOpenLocked());
#endif
		}
		if (!isOnline)
		{
			if (offlineHideBanner)
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}
		int roomSlot = 0;
		bool localSittingOut = false;
		bool roomJoining = false;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			roomSlot = rm.localSlot;
			roomJoining = rm.joining;
			localSittingOut = (roomSlot >= 0 && roomSlot < static_cast<int>(rm.slots.size()) &&
			                   (rm.slots[roomSlot].sittingOut || rm.slots[roomSlot].watching));
		}
		const bool wantBanner = ShouldShowOnlineCssReadyBanner(
			inRoom, roomSlot, localSittingOut, coinPlaced, cssLock || passThroughSss, roomReady, mayLock, miiPickerOpen, roomJoining);
		{
			std::lock_guard lk(g_mtx);
			g_cssReadyBannerShown = wantBanner;
		}
		ctx.gpr[3] = wantBanner ? 1u : 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookCssSetReadyBanner(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CharacterSelectBaseScene::setReadyBanner(r3=cssThis, r4=visible) at 0x02049BC0.
		// In Online CSS, show Smash 4's native flaming banner strictly when coinPlaced && mayLock && !miiPickerOpen.
		// In Offline Local Smash / Training CSS, force visible=0 strictly while any local Mii Specials picker is open.
		bool isOnline = false;
		bool inRoom = false;
		bool coinPlaced = false;
		bool cssLock = false;
		bool roomReady = false;
		bool passThroughSss = false;
		bool mayLock = true;
		bool miiPickerOpen = false;
		bool offlineHideBanner = false;
		const bool pendingSssAtom = g_pendingEnterStageSelect.load(std::memory_order_acquire);
		{
			std::lock_guard lk(g_mtx);
			isOnline = g_onlineCssSession;
			inRoom = g_inRoomSessionMode;
			coinPlaced = g_localCoinPlaced;
			cssLock = g_onlineCssLock;
			roomReady = g_roomLocalReady;
			const bool pairedPendingEntry =
				(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
				 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
			passThroughSss = IsPendingBetweenGameCssTransition(
				pendingSssAtom, g_pendingReenterStageSelectAfterCss, g_pendingBo3NextGame,
				g_postStrikeCharPick.active, pairedPendingEntry);
			mayLock = ComputeCurrentOnlineCssMayLockLocked(pendingSssAtom);
			miiPickerOpen = IsCssMiiSpecialsPickerOpenLocked();
#if defined(ENABLE_4GLORY_PLUGIN)
			offlineHideBanner = ShouldHideOfflineCssReadyBanner(
				isOnline, g_offlineCssSceneKind, IsAnyOfflineCssMiiSpecialsPickerOpenLocked());
#endif
		}
		if (isOnline)
		{
			int roomSlot = 0;
			bool localSittingOut = false;
			bool roomJoining = false;
			if (inRoom)
			{
				const auto rm = GetEffectiveRoomSnapshot();
				roomSlot = rm.localSlot;
				roomJoining = rm.joining;
				localSittingOut = (roomSlot >= 0 && roomSlot < static_cast<int>(rm.slots.size()) &&
				                   (rm.slots[roomSlot].sittingOut || rm.slots[roomSlot].watching));
			}
			const bool wantBanner = ShouldShowOnlineCssReadyBanner(
				inRoom, roomSlot, localSittingOut, coinPlaced, cssLock || passThroughSss, roomReady, mayLock, miiPickerOpen, roomJoining);
			ctx.gpr[4] = wantBanner ? 1u : 0u;
			std::lock_guard lk(g_mtx);
			g_cssReadyBannerShown = wantBanner;
		}
		else if (offlineHideBanner)
		{
			ctx.gpr[4] = 0u;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookCssUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const State entryState = g_state.load(std::memory_order_acquire);
		const bool allowCssUpdate = CanRunLiveOnlineCssUpdate(
			entryState,
			g_pendingForceLaunchGuest.load(std::memory_order_acquire),
			g_awaitingEnterState3.load(std::memory_order_acquire),
			g_awaitingPracticeLaunch.load(std::memory_order_acquire),
			g_inPracticeQueue.load(std::memory_order_acquire),
			g_inOnlineStageStrike.load(std::memory_order_acquire),
			g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u);
		const uint32_t cssThis = ctx.gpr[3];
		if (!allowCssUpdate)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			// In genuine offline mode (entryState == State::Disabled while plugin enabled),
			// still run the isolated offline CSS Mii Specials tick without touching online state.
			if (entryState == State::Disabled &&
			    g_enabled.load(std::memory_order_relaxed) &&
			    !g_inPracticeQueue.load(std::memory_order_acquire) &&
			    !g_inOnlineStageStrike.load(std::memory_order_acquire) &&
			    !g_pendingForceLaunchGuest.load(std::memory_order_acquire) &&
			    !g_awaitingEnterState3.load(std::memory_order_acquire) &&
			    !g_awaitingPracticeLaunch.load(std::memory_order_acquire) &&
			    g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == 0u)
			{
				TickOfflineCssMiiSpecialsOnCssUpdate(ctx, cssThis);
			}
#endif
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		bool isOnlineCss = false;
		bool inRoom = false;
		bool needEntryCoinProbe = false;
		bool probeInRoom = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession && (g_inRoomSessionMode == g_cssBuiltForRoom) && !g_cssAutoJoinedThisEntry)
			{
				needEntryCoinProbe = true;
				probeInRoom = g_inRoomSessionMode;
			}
		}
		CssEntryCoinState entryCoin{};
		if (needEntryCoinProbe)
		{
			int probeSlot = 0;
			bool entrySittingOut = false;
			if (probeInRoom)
			{
				const auto rmEntry = GetEffectiveRoomSnapshot();
				probeSlot = ResolveLocalCssCursorIdx(true, rmEntry.localSlot);
				entrySittingOut = (probeSlot >= 0 &&
				                   probeSlot < static_cast<int>(rmEntry.slots.size()) &&
				                   (rmEntry.slots[static_cast<size_t>(probeSlot)].sittingOut ||
				                    rmEntry.slots[static_cast<size_t>(probeSlot)].watching));
			}
			if (probeSlot >= 0 && probeSlot < 4)
			{
				const uint32_t sbEntry = kVaCssSelectionBlock + static_cast<uint32_t>(probeSlot) * kCssSlotStride;
				if (memory_isAddressRangeAccessible(sbEntry + 0x18u, 0x08u))
				{
					entryCoin = ResolveOnlineCssEntryCoinState(
						probeSlot,
						entrySittingOut,
						ReadU8(sbEntry + 0x18u + 0x06u),
						ReadU8(sbEntry + 0x18u + 0x02u),
						ReadU8(sbEntry + 0x18u + 0x03u),
						ReadU8(sbEntry + 0x18u + 0x04u));
					if (entryCoin.coinPlaced)
						ClearStaleHeldCoinIfSlotPlaced(probeSlot);
				}
			}
		}

		bool builtForRoom = false;
		bool firstFrame = false;
		bool lockedNow = false;
		bool transitionedOnCssLive = false;
		bool inCharPick = false;
		bool inBo3Transition = false;
		BrawlOnlineCore::SearchMode activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
		uint32_t cssF = 0;
		{
			std::lock_guard lk(g_mtx);
			isOnlineCss = g_onlineCssSession;
			if (isOnlineCss)
			{
				g_cssSceneThis = cssThis;
				inRoom = g_inRoomSessionMode;
				builtForRoom = g_cssBuiltForRoom;
				lockedNow = g_onlineCssLock || g_roomLocalReady;
				inCharPick = g_charPickActive;
				inBo3Transition = g_postStrikeCharPick.active ||
				                  g_pendingReenterStageSelectAfterCss ||
				                  g_pendingBo3NextGame ||
				                  g_hasActiveHandover;
				activeSearchMode = g_activeSearchMode;
				transitionedOnCssLive = !g_onCssLive;
				g_onCssLive = true;
				g_prePracticeCssPick.Reset();
				cssF = ++g_cssUpdateFrame;
				if (!g_cssAutoJoinedThisEntry)
				{
					g_cssAutoJoinedThisEntry = true;
					g_cssExitingToMenu = false;
					firstFrame = true;
					if (inRoom == builtForRoom)
					{
						// Publish entry coin state atomically with g_onCssLive = true so no
						// concurrent reader can observe g_onCssLive=true with stale coinPlaced=false.
						g_localCoinPlaced = entryCoin.coinPlaced;
						g_localLiveFighterId = entryCoin.fighterId;
						g_localLiveCostumeId = entryCoin.costumeId;
						g_currentScene = "CharacterSelectNormalScene";
						g_restoredPickThisVisit = false;
						g_restoredPickActive = false;
						g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
						g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
						g_cssVisitMiiRestore.Reset();
						g_lastRoomLocalSlot = -1;
						g_roomSlotTransitionFrame = 0;
						g_cssCoinEntrySnapPending = !entryCoin.coinPlaced;
						g_panelP1McForced = false;
						g_lastCommittedPanel.fill({});
						g_cssCoinPosSync.ResetAll();
						g_localOnlinePadState.InvalidateAppliedCssCursorEpoch();
					}
				}
				if (!g_cssExitingToMenu)
					g_cssEntryLifecycle.OnCssUpdateLive(cssF);
			}
		}
		if (transitionedOnCssLive)
			BumpFilterSnapEpoch();
		if (!isOnlineCss)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			TickOfflineCssMiiSpecialsOnCssUpdate(ctx, cssThis);
#endif
			return PoyoBridge::GuestHookAction::RunOriginal;
		}
		if (inRoom != builtForRoom)
			return PoyoBridge::GuestHookAction::RunOriginal;

		if (cssF == 1u)
		{
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_cssVisitMiiRestore.Reset();
		}

		if (firstFrame)
		{
			SeedInitialLocalPadSourceIfUnchosen();
			ApplyOnlineCssRulesAndAutoJoin(true);
			UpdateOnlineCssMsbtOverrides();
			if (inRoom && BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::RoomRequestRulesetList();
			else if (!inRoom && !inCharPick && !inBo3Transition &&
			         activeSearchMode == BrawlOnlineCore::SearchMode::Ranked &&
			         BrawlOnlineCore::IsAvailable() && g_coreInited &&
			         !BrawlOnlineCore::RankedHasUnfinishedSet())
				BrawlOnlineCore::RankedOnSearch();
		}

		// Refresh native Lumen MSBT strings whenever search timer, Ranked CharPick countdown,
		// transient error, or async room state changes!
		bool needMsbtRefresh = false;
		{
			const auto nowRefresh = std::chrono::steady_clock::now();
			std::lock_guard lk(g_mtx);
			if (g_cssMsbtRefreshPending)
				needMsbtRefresh = true;
			const bool errAlive = !g_onlineCssTransientError.empty() && nowRefresh < g_onlineCssErrorUntil;
			if (errAlive != g_cssHadTransientErrRendered)
				needMsbtRefresh = true;
			const bool pairedRematchNow = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
			if (g_charPickActive && !pairedRematchNow)
			{
				const int cpSecsNow = ComputeCharPickSecondsLeft(nowRefresh, g_charPickDeadline);
				if (ShouldRefreshCssCharPickMsbt(true, false, errAlive, cpSecsNow, g_cssLastCharPickSecRendered))
					needMsbtRefresh = true;
			}
			else if (g_cssLastCharPickSecRendered != -1)
			{
				g_cssLastCharPickSecRendered = -1;
			}
			if (!inRoom && lockedNow)
			{
				const uint32_t sec = (g_searchStartedAt.time_since_epoch().count() > 0)
					? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(nowRefresh - g_searchStartedAt).count())
					: 0u;
				if (sec != g_cssLastSearchSecRendered)
				{
					g_cssLastSearchSecRendered = sec;
					needMsbtRefresh = true;
				}
			}
		}
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			uint8_t openMask = 0u;
			for (int s = 0; s < 4 && s < static_cast<int>(rm.slots.size()); ++s)
				if (IsRoomSlotOpen(rm, s)) openMask |= static_cast<uint8_t>(1u << s);
			char rkey[256]{};
			std::snprintf(rkey, sizeof(rkey), "%d:%d:%s:%u:%u:%d:%u:%u:%u:%u:%u:%u:%u:%u:%zu",
				rm.inRoom ? 1 : 0, rm.joining ? 1 : 0, rm.code.c_str(),
				static_cast<unsigned>(rm.teamsMode), static_cast<unsigned>(rm.visibility),
				rm.inviteOnly ? 1 : 0, static_cast<unsigned>(rm.roomStatus),
				static_cast<unsigned>(rm.maxPlayers), static_cast<unsigned>(openMask),
				static_cast<unsigned>(rm.rotationPolicy), static_cast<unsigned>(rm.activeSeatCap),
				static_cast<unsigned>(rm.maxWinStreak), static_cast<unsigned>(rm.winStreakSlot),
				static_cast<unsigned>(rm.winStreakCount), rm.benchQueueSlots.size());
			bool needFreshReadyCheck = false;
			{
				std::lock_guard lk(g_mtx);
				if (rm.inRoom)
				{
					const bool hasLocalSl =
						(rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()));
					const bool localSittingOutRec = hasLocalSl && rm.slots[static_cast<size_t>(rm.localSlot)].sittingOut;
					const bool localWatchingRec = hasLocalSl && rm.slots[static_cast<size_t>(rm.localSlot)].watching;
					const bool liveBackend = (!g_mockRoomActive && BrawlOnlineCore::IsAvailable() && g_coreInited);
					const bool authLocalReady = (!liveBackend || !hasLocalSl)
						? true
						: rm.slots[static_cast<size_t>(rm.localSlot)].ready;
					if (localSittingOutRec || localWatchingRec || rm.joining)
					{
						if (ReconcileRoomLocalReadyAndCssLock(
						        true, rm.localSlot, localSittingOutRec, localWatchingRec,
						        g_charPickActive, g_roomLocalReady, g_onlineCssLock,
						        rm.joining, authLocalReady))
						{
							g_lastReportedRoomReady = false;
							g_cssLastRoomLockSig = 0u;
							lockedNow = g_onlineCssLock || g_roomLocalReady;
							BumpFilterSnapEpoch();
							needMsbtRefresh = true;
						}
					}
					else if ((g_roomLocalReady || (!g_charPickActive && g_onlineCssLock)) && !authLocalReady)
					{
						// Re-check with a fresh snapshot captured AFTER observing g_roomLocalReady
						// (outside g_mtx) so a concurrent RoomSetReady(true) can never be clobbered.
						needFreshReadyCheck = true;
					}
				}
				if (g_cssLastRoomRenderKey != rkey)
				{
					g_cssLastRoomRenderKey = rkey;
					if (rm.inRoom && !g_mockRoomActive)
					{
						if (g_roomOptHasTeams && rm.teamsMode == g_roomOptTeamsMode) g_roomOptHasTeams = false;
						if (g_roomOptHasVis && rm.visibility == g_roomOptVisibility) g_roomOptHasVis = false;
					}
					needMsbtRefresh = true;
				}
			}
			if (needFreshReadyCheck)
			{
				const auto rmFresh = GetEffectiveRoomSnapshot();
				std::lock_guard lk(g_mtx);
				if (rmFresh.inRoom && !g_mockRoomActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const bool hasLocalSl =
						(rmFresh.localSlot >= 0 && rmFresh.localSlot < static_cast<int>(rmFresh.slots.size()));
					const bool localSittingOutRec = hasLocalSl && rmFresh.slots[static_cast<size_t>(rmFresh.localSlot)].sittingOut;
					const bool localWatchingRec = hasLocalSl && rmFresh.slots[static_cast<size_t>(rmFresh.localSlot)].watching;
					const bool authLocalReady = hasLocalSl ? rmFresh.slots[static_cast<size_t>(rmFresh.localSlot)].ready : true;
					if (ReconcileRoomLocalReadyAndCssLock(
					        true, rmFresh.localSlot, localSittingOutRec, localWatchingRec,
					        g_charPickActive, g_roomLocalReady, g_onlineCssLock,
					        rmFresh.joining, authLocalReady))
					{
						g_lastReportedRoomReady = false;
						g_cssLastRoomLockSig = 0u;
						lockedNow = g_onlineCssLock || g_roomLocalReady;
						BumpFilterSnapEpoch();
						needMsbtRefresh = true;
					}
				}
			}
		}
		if (!inRoom && activeSearchMode == BrawlOnlineCore::SearchMode::Ranked &&
		    BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto rk = BrawlOnlineCore::GetRankedRankInfo();
			const int ratingRounded = (rk.state == 2u && rk.rating > 0.0f) ? static_cast<int>(rk.rating + 0.5f) : 0;
			const int changeRounded = (rk.state == 2u && rk.hasChange)
				? static_cast<int>(rk.change >= 0.0f ? rk.change + 0.5f : rk.change - 0.5f)
				: 0;
			char rkKey[64]{};
			std::snprintf(rkKey, sizeof(rkKey), "%u:%d:%d:%d:%u",
				static_cast<unsigned>(rk.state), ratingRounded, rk.hasChange ? 1 : 0, changeRounded,
				static_cast<unsigned>(rk.setsPlayed));
			std::lock_guard lk(g_mtx);
			if (g_cssLastRankedRenderKey != rkKey)
			{
				g_cssLastRankedRenderKey = rkKey;
				needMsbtRefresh = true;
			}
		}
		if (needMsbtRefresh)
			UpdateOnlineCssMsbtOverrides();

		if (const uint32_t sfx = g_pendingCssSfx.exchange(0u, std::memory_order_acq_rel); sfx != 0u)
			PlayUiSfx(ctx, sfx);
		// Fallback drain if PracticeScene exited before draining the completion cancel SE (0x02),
		// while discarding any stale mid-hold tick cue so CSS never plays leftover waiting-room clicks.
		{
			uint32_t seCode = 0u;
			int32_t pitchCents = 0;
			if (g_practiceCancelSfx.Drain(seCode, pitchCents) && seCode == 0x02u)
				PlayUiSfx(ctx, seCode);
		}

		DrainAndPollNativePopup(ctx);
		if (g_nativePopupOpen.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::Return;

		// Keep retail CSS UiInput action masks (action 1 = A 0x10, action 2 = B 0x20) intact
		// after RuleViewScene / Mii / NameEntry / Popup sub-scenes whose ScopedUiKeyAssign::dtor
		// resets action 2 to B|Y (0x120) or B|Y|L|ZL (0x5120), which makes Y unselect fighters.
		EnsureOnlineCssUiInputActionMasks(cssThis);

		if (inRoom && g_pendingOpenNativeRules.exchange(false, std::memory_order_acq_rel) &&
		    g_hasCssBtn03ClickRules && cssThis >= 0x10000000u && !g_inNativeRuleFlow.load(std::memory_order_acquire))
		{
			const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
			PrepareAndEnterNativeRules();
			PoyoBridge::CallGuest(ctx, kVaCssBtn03ClickRules, cssThis);
			ctx.gpr[3] = sr3;
			ctx.gpr[4] = sr4;
			ctx.gpr[5] = sr5;
			ctx.gpr[6] = sr6;
		}

		// Read live local selection & coin placement state from 0x1048BDCC + CursorManager (0x102F72C4)
		// In Room mode, use true room slot ordering (localSlot = rm.localSlot).
		BrawlOnlineCore::RoomSnapshot rmSlotProbe{};
		bool mockActiveTop = false;
		bool hasOptTeamsTop = false;
		BrawlOnlineCore::RoomTeamsMode optTeamsTop = BrawlOnlineCore::RoomTeamsMode::Ffa;
		if (inRoom)
		{
			rmSlotProbe = GetEffectiveRoomSnapshot();
			{
				std::lock_guard lk(g_mtx);
				mockActiveTop = g_mockRoomActive;
				hasOptTeamsTop = g_roomOptHasTeams;
				optTeamsTop = g_roomOptTeamsMode;
			}
			// Guarantee joiner (localSlot 1..3) and host (0) transition cleanly on native type_1 4-panel Room CSS.
			// Gate on cssF >= 22u (after Smash 4's CSS intro initializes CursorManager::cursors[0..3]).
			if (rmSlotProbe.inRoom && rmSlotProbe.localSlot >= 0 && rmSlotProbe.localSlot < 4 && cssF >= kRoomCssCursorReadyFrame)
			{
				int oldLocalSlot = -1;
				bool transitioned = false;
				bool hasRemPick = false;
				uint8_t remFid = 0xFFu;
				uint8_t remCid = 0u;
				uint32_t initMiiSlot = 0xFFFFFFFFu;
				{
					std::lock_guard lk(g_mtx);
					if (ShouldCommitRoomLocalSlotTransition(rmSlotProbe.inRoom, rmSlotProbe.localSlot, g_lastRoomLocalSlot, cssF))
					{
						oldLocalSlot = g_lastRoomLocalSlot;
						const uint32_t sbProbeNew = kVaCssSelectionBlock + static_cast<uint32_t>(rmSlotProbe.localSlot) * kCssSlotStride;
						const uint8_t probeKind = ReadU8(sbProbeNew + 0x18u + 0x06u);
						const uint8_t probeFid = ReadU8(sbProbeNew + 0x18u + 0x02u);
						const uint8_t probeHolder = ReadU8(sbProbeNew + 0x18u + 0x03u);
						const uint8_t probeCid = ReadU8(sbProbeNew + 0x18u + 0x04u);
						const uint8_t probeTeam = ReadU8(sbProbeNew + 0x18u + 0x05u);
						const bool nativeAlreadyPlaced = ShouldSkipRedundantRoomLocalSlotTransition(
							oldLocalSlot, rmSlotProbe.localSlot, probeKind == 2u, probeFid, probeHolder,
							IsLocalCursorActiveForSlot(rmSlotProbe.localSlot));
						g_lastRoomLocalSlot = rmSlotProbe.localSlot;
						g_roomSlotTransitionFrame = cssF;
						g_restoredPickThisVisit = false;
						g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
						g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
						g_cssVisitMiiRestore.Reset();
						g_roomLocalReady = false;
						g_lastReportedRoomReady = false;
						g_cssLastRoomLockSig = 0u;
						if (!g_charPickActive)
							g_onlineCssLock = false;
						g_panelTexts.fill({});
						g_cssLastPanelOccMask = 0xFFu;
						if (oldLocalSlot >= 0 && oldLocalSlot < 4)
						{
							g_lastCommittedPanel[oldLocalSlot] = {};
							g_cssCoinPosSync.InvalidateSlot(oldLocalSlot);
						}
						g_lastCommittedPanel[rmSlotProbe.localSlot] = {};
						g_cssCoinPosSync.InvalidateSlot(rmSlotProbe.localSlot);
						const bool restoreRoomPostMatch = g_returningFromRoomMatch;
						g_returningFromRoomMatch = false;
						if (nativeAlreadyPlaced)
						{
							g_cssCoinEntrySnapPending = false;
							g_lastCommittedPanel[rmSlotProbe.localSlot] = { 2u, probeFid, probeCid, probeTeam, g_cssMockVersion };
							transitioned = false;
							hasRemPick = true;
							remFid = probeFid;
						}
						else
						{
							g_cssCoinEntrySnapPending = true;
							// Preserve exact fighter, costume, and Mii slot for both Host and Guest when
							// returning from a completed Room match, while keeping cold Room join coin-in-hand.
							ResolveRoomSlotTransitionRememberedPick(
								restoreRoomPostMatch, g_hasRememberedPick,
								g_rememberedFighterId, g_rememberedCostumeId, g_rememberedMiiSlot,
								hasRemPick, remFid, remCid, initMiiSlot);
							if (hasRemPick && IsFighterExcludedByMissingDlcMask(remFid, GetLocalMissingDlcFighterMask()))
							{
								hasRemPick = false;
								remFid = 0xFFu;
								g_hasRememberedPick = false;
								g_rememberedFighterId = 0xFFu;
							}
							transitioned = true;
						}
					}
				}
				if (!transitioned && hasRemPick && remFid != 0xFFu)
				{
					// Native 0x0204F5A8 + 0x0204F80C already placed coin & home-panel hand; confirm
					// exact live PanelMgr tile alignment (4xM shifted tiles) without touching cursor!
					SyncPlacedCoinAndTrack(ctx, rmSlotProbe.localSlot, remFid);
				}
				if (transitioned)
				{
					const int newSlot = rmSlotProbe.localSlot;
					const uint32_t sbNew = kVaCssSelectionBlock + static_cast<uint32_t>(newSlot) * kCssSlotStride;
					uint8_t oldKind = 1u;
					uint8_t oldFid = 0xFFu;
					uint8_t oldCid = 0u;
					bool oldCoinHeld = false;
					if (oldLocalSlot >= 0 && oldLocalSlot < 4 && oldLocalSlot != newSlot)
					{
						const uint32_t sbOldRead = kVaCssSelectionBlock + static_cast<uint32_t>(oldLocalSlot) * kCssSlotStride;
						oldKind = ReadU8(sbOldRead + 0x18u + 0x06u);
						oldFid = ReadU8(sbOldRead + 0x18u + 0x02u);
						oldCid = ReadU8(sbOldRead + 0x18u + 0x04u);
						oldCoinHeld = IsLocalCoinHeldInHandForSlot(oldLocalSlot);
						if (!oldCoinHeld && oldKind == 2u && oldFid >= 1u && oldFid <= 3u &&
						    memory_isAddressRangeAccessible(sbOldRead + 0x18u + 0x40u, 4u))
						{
							initMiiSlot = ReadBE32(sbOldRead + 0x18u + 0x40u);
						}
					}
					uint8_t initFid = 0xFFu;
					uint8_t initCid = 0u;
					ResolveRoomSlotTransitionInitFighter(
						oldLocalSlot, newSlot, oldKind, oldFid, oldCid, oldCoinHeld,
						hasRemPick, remFid, remCid, mockActiveTop, initFid, initCid);
					// Initial host join (-1 -> 0): preserve live Slot 0 pick if host already dropped coin before cssF==22.
					if (oldLocalSlot < 0 && newSlot == 0 && !IsLocalCoinHeldInHandForSlot(0))
					{
						const uint8_t cur0Kind = ReadU8(sbNew + 0x18u + 0x06u);
						const uint8_t cur0Fid = ReadU8(sbNew + 0x18u + 0x02u);
						if (cur0Kind == 2u && cur0Fid != 0xFFu)
						{
							initFid = cur0Fid;
							initCid = ReadU8(sbNew + 0x18u + 0x04u);
							if (initFid >= 1u && initFid <= 3u && memory_isAddressRangeAccessible(sbNew + 0x18u + 0x40u, 4u))
								initMiiSlot = ReadBE32(sbNew + 0x18u + 0x40u);
						}
					}
					const auto activeTeamsTop = (rmSlotProbe.inRoom && !hasOptTeamsTop) ? rmSlotProbe.teamsMode
						: (hasOptTeamsTop ? optTeamsTop : rmSlotProbe.teamsMode);
					const bool wantTeamsTop = (activeTeamsTop != BrawlOnlineCore::RoomTeamsMode::Ffa);
					const uint8_t initTeam = (wantTeamsTop && newSlot < static_cast<int>(rmSlotProbe.slots.size()))
						? rmSlotProbe.slots[newSlot].team : 0u;

					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room localSlot transitioned {} -> {}",
						oldLocalSlot, newSlot);
					// 1. Deactivate ALL non-local cursors (e.g. cursors[0] on Guest join -1 -> 1, or
					// cursors[1] on Host-leave promotion 1 -> 0) while capturing the live bound pad.
					int32_t capturedPadSlot = -1;
					uint32_t capturedPadObj = 0u;
					DeactivateNonLocalRoomCursors(ctx, newSlot, capturedPadSlot, capturedPadObj);
					if (capturedPadSlot < 0)
						capturedPadSlot = ReadActiveCursorBoundPadSlot(newSlot);

					// 2. Migrate appState+0xB58+s*12+0 & GameState+0x4AC+s pad binding strictly to newSlot
					// (clearing all non-local slots to 0xFF so Guest never drives Slot 0!).
					WriteCssPadSlotsToGuestWithPad(newSlot, capturedPadSlot, true);

					// 3. Migrate local player's nametag & KeyConfig index across Room slot transition
					// (e.g. Guest -1 -> 1..3 or promotion 1 -> 0) BEFORE PrepareSlotEntry92 / CommitSlotEntry
					// so newSlot inherits appState+0xB58+newSlot*12+1 and LocalCssBlock[newSlot]+0x5C.
					if (oldLocalSlot >= 0 && oldLocalSlot < 4 && oldLocalSlot != newSlot)
					{
						bool needCaptureOld = false;
						{
							std::lock_guard lk(g_mtx);
							needCaptureOld = !g_testKeyConfigOverride &&
								g_rememberedNameTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx;
						}
						if (needCaptureOld)
						{
							uint8_t oldIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
							std::array<uint8_t, 60> oldKc{};
							std::string oldTag;
							if (ReadLocalCssKeyConfigForSlot(oldLocalSlot, oldIdx, oldKc, oldTag) &&
							    oldIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
							{
								std::lock_guard lk(g_mtx);
								g_rememberedNameTagIdx = oldIdx;
								g_hasRememberedKeyConfig = true;
								g_rememberedKeyConfig = oldKc;
								g_rememberedNameTag = oldTag;
							}
						}
						WriteU8(kVaAppState + 0xB58u + static_cast<uint32_t>(oldLocalSlot) * 12u + 1u,
							ForGloryOnline::Hygiene::kNoNameTagIdx);
						WriteLocalCssSlotNameTagUtf16Be(oldLocalSlot, {});
					}
					if (newSlot > 0 && oldLocalSlot != 0)
					{
						// T2: Harvest slot 0's tag BEFORE wiping appState+0xB58[0] so a Room Guest
						// entering Online for the first time after Local Smash keeps their slot-0 tag!
						bool needHarvestSlot0 = false;
						{
							std::lock_guard lk(g_mtx);
							needHarvestSlot0 = !g_testKeyConfigOverride &&
								g_rememberedNameTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx &&
								g_rememberedNameTag.empty();
						}
						if (needHarvestSlot0)
						{
							uint8_t s0Idx = ForGloryOnline::Hygiene::kNoNameTagIdx;
							std::array<uint8_t, 60> s0Kc{};
							std::string s0Tag;
							bool harvested = ReadLocalCssKeyConfigForSlot(0, s0Idx, s0Kc, s0Tag) &&
							                 s0Idx < ForGloryOnline::Hygiene::kNoNameTagIdx;
							if (!harvested && memory_isAddressRangeAccessible(kVaAppSecondarySlotTagTable, 4u))
							{
								const uint32_t rawS0 = ReadBE32(kVaAppSecondarySlotTagTable);
								if (rawS0 < ForGloryOnline::Hygiene::kNoNameTagIdx)
								{
									uint8_t resIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
									if (LookupSaveDataNameTagEntry(static_cast<uint8_t>(rawS0), std::string{}, resIdx, s0Kc, s0Tag) &&
									    resIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
									{
										s0Idx = resIdx;
										harvested = true;
									}
								}
							}
							if (harvested)
							{
								std::lock_guard lk(g_mtx);
								if (!g_testKeyConfigOverride &&
								    g_rememberedNameTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
								{
									g_rememberedNameTagIdx = s0Idx;
									g_hasRememberedKeyConfig = true;
									g_rememberedKeyConfig = s0Kc;
									g_rememberedNameTag = s0Tag;
								}
							}
						}
						WriteU8(kVaAppState + 0xB58u + 1u, ForGloryOnline::Hygiene::kNoNameTagIdx);
						WriteLocalCssSlotNameTagUtf16Be(0, {});
					}
					(void)RestoreRememberedNameTagToCssSlot(newSlot);

					// 4. Activate native cursors[newSlot] (P1..P4) on the local player's controller.
					const bool localSittingOnTrans =
						(newSlot < static_cast<int>(rmSlotProbe.slots.size()) &&
						 (rmSlotProbe.slots[newSlot].sittingOut || rmSlotProbe.slots[newSlot].watching));
					if (!localSittingOnTrans)
						EnsureLocalRoomCursorActive(ctx, newSlot, capturedPadSlot, capturedPadObj);

					// 5. Commit newSlot (holderSlot = newSlot if empty, 0xFF if fighter placed) and vacate old/Slot 0.
					// If rotated into an auto-benched slot < 4 (e.g. slot 2/3 in 1v1 WinnerStays), keep panel empty (kind=1).
					const uint8_t commitKind = localSittingOnTrans ? 1u : 2u;
					const bool commitHeld = localSittingOnTrans ? false : (initFid == 0xFFu);
					const uint8_t commitFid = localSittingOnTrans ? 0xFFu : initFid;
					const uint8_t commitCid = localSittingOnTrans ? 0u : initCid;
					const uint32_t commitMii = localSittingOnTrans ? 0xFFFFFFFFu : initMiiSlot;
					const uint32_t slotEntryVa = VaSlotEntry92Scratch();
					if (g_hasCommitSlotEntry && !g_inCommitSlotEntry &&
					    !ShouldDeferGuestCommitSlotEntry(HasActiveLocalCssSubWidget()) &&
					    slotEntryVa != 0u && memory_isAddressRangeAccessible(slotEntryVa, 92))
					{
						uint8_t* dst = memory_getPointerFromVirtualOffset(slotEntryVa);
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						g_inCommitSlotEntry = true;
						const int customSrcSlot = (oldLocalSlot >= 0 && oldLocalSlot < 4) ? oldLocalSlot : -1;
						PrepareSlotEntry92(dst, newSlot, commitHeld, commitKind, commitFid, commitCid, initTeam, commitMii, customSrcSlot);
						PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(newSlot), slotEntryVa);
						if (oldLocalSlot >= 0 && oldLocalSlot < 4 && oldLocalSlot != newSlot)
						{
							PrepareSlotEntry92(dst, oldLocalSlot, false, 1u, 0xFFu, 0u, 0u);
							PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(oldLocalSlot), slotEntryVa);
						}
						if (newSlot > 0 && oldLocalSlot != 0)
						{
							uint8_t s0Kind = 1u;
							uint8_t s0Fid = 0xFFu;
							uint8_t s0Cid = 0u;
							uint8_t s0Team = 0u;
							if (!rmSlotProbe.slots.empty())
							{
								const auto& sl0 = rmSlotProbe.slots[0];
								ResolveRoomPostMatchOtherSlotSeed(
									true, sl0.occupied, sl0.sittingOut, sl0.watching,
									sl0.fighterId, sl0.costumeId, rmSlotProbe.set.game, rmSlotProbe.roomStatus,
									s0Kind, s0Fid, s0Cid);
								s0Team = wantTeamsTop ? sl0.team : 0u;
							}
							PrepareSlotEntry92(dst, 0, false, s0Kind, s0Fid, s0Cid, s0Team);
							PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, 0u, slotEntryVa);
							if (s0Kind == 2u && s0Fid != 0xFFu)
								SyncPlacedCoinAndTrack(ctx, 0, s0Fid);
						}
						g_inCommitSlotEntry = false;
						if (!commitHeld && commitKind == 2u && commitFid != 0xFFu)
						{
							ClearStaleHeldCoinIfSlotPlaced(newSlot);
							SyncPlacedCoinAndTrack(ctx, newSlot, commitFid);
							ApplyLocalCursorSelectedState(newSlot);
							std::lock_guard lk(g_mtx);
							g_cssCoinEntrySnapPending = false;
						}
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
					}
					else
					{
						bool swapCustomFighters = false;
						{
							std::lock_guard lkSwap(g_mtx);
							swapCustomFighters = ResolveEffectiveRoomCustomFighters(g_inRoomSessionMode, g_roomRules.customFighters);
						}
						NonMiiCustomMoveFields migratedCustomMoves{};
						if (swapCustomFighters && oldLocalSlot >= 0 && oldLocalSlot < 4 && oldLocalSlot != newSlot &&
						    initFid != 0xFFu && !(initFid >= 1u && initFid <= 3u))
						{
							const uint32_t sbOldCustomVa = kVaCssSelectionBlock + static_cast<uint32_t>(oldLocalSlot) * kCssSlotStride + 0x18u;
							if (memory_isAddressRangeAccessible(sbOldCustomVa, 0x44u))
							{
								migratedCustomMoves = ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(
									memory_getPointerFromVirtualOffset(sbOldCustomVa), true, 2u, initFid);
							}
						}
						if (oldLocalSlot >= 0 && oldLocalSlot < 4 && oldLocalSlot != newSlot)
						{
							const uint32_t sbOld = kVaCssSelectionBlock + static_cast<uint32_t>(oldLocalSlot) * kCssSlotStride;
							WriteU8(sbOld + 0x18u + 0x02u, 0xFFu);
							WriteU8(sbOld + 0x18u + 0x03u, 0xFFu);
							WriteU8(sbOld + 0x18u + 0x06u, 1u);
							WriteU8(sbOld + 0x18u + 0x07u, 0xFFu);
							ClearNonMiiCssSlotCustomMoveFields(sbOld, 1u, 0xFFu);
						}
						if (newSlot > 0 && oldLocalSlot != 0)
							WriteU8(kVaCssSelectionBlock + 0x18u + 0x03u, 0xFFu);
						WriteU8(sbNew + 0x18u + 0x02u, commitFid);
						WriteU8(sbNew + 0x18u + 0x03u, localSittingOnTrans ? 0xFFu : ResolveSlotEntryHolderSlot(newSlot, commitHeld));
						WriteU8(sbNew + 0x18u + 0x04u, commitCid);
						WriteU8(sbNew + 0x18u + 0x05u, initTeam);
						WriteU8(sbNew + 0x18u + 0x06u, commitKind);
						WriteU8(sbNew + 0x18u + 0x07u, commitFid);
						WriteU8(sbNew + 0x18u + 0x08u, commitCid);
						WriteU8(sbNew + 0x18u + 0x09u, static_cast<uint8_t>(newSlot));
						if (migratedCustomMoves.active && IsGuestWritable(sbNew + 0x18u + 0x0Cu, 4u) &&
						    IsGuestWritable(sbNew + 0x18u + 0x38u, 12u))
						{
							for (size_t i = 0u; i < 4u; ++i)
								WriteU8(sbNew + 0x18u + 0x0Cu + static_cast<uint32_t>(i), migratedCustomMoves.specials[i]);
							std::memcpy(memory_getPointerFromVirtualOffset(sbNew + 0x18u + 0x38u),
								migratedCustomMoves.customSetIds.data(), 12u);
						}
						ClearNonMiiCssSlotCustomMoveFields(sbNew, commitKind, commitFid, swapCustomFighters);
					}
					std::lock_guard lk(g_mtx);
					g_lastCommittedPanel.fill({});
					g_lastCommittedPanel[newSlot] = { commitKind, commitFid, commitCid, initTeam, g_cssMockVersion };
				}
			}
			else if (rmSlotProbe.inRoom && rmSlotProbe.localSlot >= 4 && rmSlotProbe.localSlot < 8 && cssF >= kRoomCssCursorReadyFrame)
			{
				int oldLocalSlot = -1;
				bool movedToBench = false;
				{
					std::lock_guard lk(g_mtx);
					if (g_lastRoomLocalSlot != rmSlotProbe.localSlot)
					{
						oldLocalSlot = g_lastRoomLocalSlot;
						g_lastRoomLocalSlot = rmSlotProbe.localSlot;
						g_roomSlotTransitionFrame = cssF;
						g_roomLocalReady = false;
						g_lastReportedRoomReady = false;
						g_cssLastRoomLockSig = 0u;
						if (!g_charPickActive)
							g_onlineCssLock = false;
						g_panelTexts.fill({});
						g_cssLastPanelOccMask = 0xFFu;
						g_lastCommittedPanel.fill({});
						g_cssCoinPosSync.ResetAll();
						movedToBench = true;
					}
				}
				if (movedToBench)
				{
					cemuLog_log(LogType::Force, "[Smash4OnlineUI] Room localSlot rotated onto bench {} -> {}",
						oldLocalSlot, rmSlotProbe.localSlot);
					if (oldLocalSlot >= 0 && oldLocalSlot < 4)
					{
						uint8_t oldIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
						std::array<uint8_t, 60> oldKc{};
						std::string oldTag;
						if (ReadLocalCssKeyConfigForSlot(oldLocalSlot, oldIdx, oldKc, oldTag) &&
						    oldIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
						{
							std::lock_guard lk(g_mtx);
							g_rememberedNameTagIdx = oldIdx;
							g_hasRememberedKeyConfig = true;
							g_rememberedKeyConfig = oldKc;
							g_rememberedNameTag = oldTag;
						}
						WriteU8(kVaAppState + 0xB58u + static_cast<uint32_t>(oldLocalSlot) * 12u + 1u,
							ForGloryOnline::Hygiene::kNoNameTagIdx);
						WriteLocalCssSlotNameTagUtf16Be(oldLocalSlot, {});
					}
					int32_t ignoredPad = -1;
					uint32_t ignoredObj = 0u;
					DeactivateNonLocalRoomCursors(ctx, -1, ignoredPad, ignoredObj);
					BumpFilterSnapEpoch();
				}
			}
		}
		const int localSlotIdx = ResolveLocalCssCursorIdx(inRoom, rmSlotProbe.localSlot);
		if (!IsCliReplayModeEnabled() && !Smash4Spectate::IsEnabled() &&
		    localSlotIdx >= 0 && localSlotIdx < 4)
		{
			const uint64_t livePadEpoch = g_localOnlinePadState.bindingEpoch.load(std::memory_order_acquire);
			const uint64_t appliedPadEpoch = g_localOnlinePadState.appliedCssCursorEpoch.load(std::memory_order_acquire);
			const LocalOnlinePadBinding activePad = LoadLocalOnlinePadBinding();
			const int32_t wantPadSlot = static_cast<int32_t>(ResolveRetailPadSlot(activePad));
			const uint32_t cur = ReadCursorPtrForSlot(localSlotIdx);
			const bool cursorActive = (cur >= 0x10000000u && memory_isAddressRangeAccessible(cur, 0x40u) &&
			                           ReadBE32(cur + 0x04u) != 0u);
			const int32_t guestCursorPadSlot = cursorActive ? static_cast<int32_t>(ReadBE32(cur + 0x38u)) : -1;
			if (ShouldRebindLiveOnlineCssCursor(
			        localSlotIdx, cursorActive, guestCursorPadSlot, wantPadSlot, livePadEpoch, appliedPadEpoch))
			{
				if (RebindLocalOnlineCssCursorToActivePad(ctx, localSlotIdx, activePad) &&
				    static_cast<int32_t>(ReadBE32(cur + 0x38u)) == wantPadSlot)
				{
					g_localOnlinePadState.appliedCssCursorEpoch.store(livePadEpoch, std::memory_order_release);
				}
			}
		}

		// Preserve mod CSS port color (e.g. LaunchMelee 0x02177310 port-color patch _pcrCol[slot])
		// across BaseSnapshot restores so non-team online matches keep the player's chosen port color.
		// On CSS re-entry, unconditionally clear non-local slots to 0xFF and restore remCol to
		// localSlotIdx regardless of prior byte; immediately poll every frame thereafter.
		if (localSlotIdx >= 0 && localSlotIdx < 8)
		{
			uint8_t patchMaxCol = ForGloryOnline::Hygiene::kS4msMaxPortColor;
			const uint32_t pcrColVa = ResolvePatchPortColorTableVaAndMax(patchMaxCol);
			if (pcrColVa != 0u && memory_isAddressRangeAccessible(pcrColVa, 8u))
			{
				std::array<uint8_t, 8> table{};
				for (uint32_t i = 0u; i < 8u; ++i)
					table[i] = ReadU8(pcrColVa + i);
				bool restoredThisVisit = g_restoredPortColorThisCssVisit.load(std::memory_order_acquire);
				uint8_t remCol = GetRememberedLocalPortColor();
				const bool wroteTable = ForGloryOnline::Hygiene::SyncCssPortColorFrame(
					table.data(), localSlotIdx, cssF, restoredThisVisit, remCol, patchMaxCol);
				if (wroteTable)
				{
					for (uint32_t i = 0u; i < 8u; ++i)
						WriteU8(pcrColVa + i, table[i]);
				}
				g_restoredPortColorThisCssVisit.store(restoredThisVisit, std::memory_order_release);
				SetRememberedLocalPortColor(remCol);
			}
		}

		// Preserve and restore remembered Smash 4 nametag + KeyConfig across BaseSnapshot
		// restores, Waiting Room cancel, post-match CSS return, and Room localSlot transitions.
		// Runs 1-shot restore at cssF >= 2 BEFORE allowing explicit user "No Name" (120) clears,
		// and NEVER runs outside active interactive CSS/search/char-pick states or during transitions.
		if (localSlotIdx >= 0 && localSlotIdx < 8)
		{
			const State syncState = g_state.load(std::memory_order_acquire);
			const bool inPracticeNow = g_inPracticeQueue.load(std::memory_order_acquire);
			bool canSyncNameTag = false;
			bool testOverride = false;
			uint32_t roomTransFrame = 0u;
			ForGloryOnline::Hygiene::RememberedNameTagState remTag{};
			{
				std::lock_guard lk(g_mtx);
				canSyncNameTag = g_onCssLive &&
				                 IsInteractiveCssNameTagState(syncState) &&
				                 !inPracticeNow &&
				                 !IsCssNameTagTransitionPendingLocked();
				testOverride = g_testKeyConfigOverride;
				roomTransFrame = g_inRoomSessionMode ? g_roomSlotTransitionFrame : 0u;
				remTag.idx = g_rememberedNameTagIdx;
				remTag.hasKeyConfig = g_hasRememberedKeyConfig;
				remTag.keyConfig = g_rememberedKeyConfig;
				remTag.nameTag = g_rememberedNameTag;
			}
			const uint32_t padEntry = kVaAppState + 0xB58u + static_cast<uint32_t>(localSlotIdx) * 12u;
			if (canSyncNameTag && memory_isAddressRangeAccessible(padEntry, 2u))
			{
				uint8_t liveTagIdx = ReadU8(padEntry + 1u);
				remTag.restoredThisCssVisit = g_restoredNameTagThisCssVisit.load(std::memory_order_acquire);
				const uint32_t effSettleFrame = ForGloryOnline::Hygiene::ComputeEffectiveCssNameTagSettleFrame(
					ForGloryOnline::Hygiene::kCssNameTagSettleFrame, roomTransFrame);
				const bool allowPassiveNoNameClear = !g_hasCssSetNameTagIdxHook.load(std::memory_order_acquire);
				const bool restoredNow = ForGloryOnline::Hygiene::SyncCssNameTagFrame(
					liveTagIdx,
					cssF,
					remTag,
					testOverride,
					[](uint8_t prefIdx, const std::string& expName, uint8_t& outIdx,
					   std::array<uint8_t, 60>& outKc, std::string& outName) noexcept {
						return LookupSaveDataNameTagEntry(prefIdx, expName, outIdx, outKc, outName);
					},
					effSettleFrame,
					allowPassiveNoNameClear);
				bool allowCommit = false;
				bool resyncLockedS4cp = false;
				{
					std::lock_guard lk(g_mtx);
					const State commitState = g_state.load(std::memory_order_acquire);
					allowCommit = g_onCssLive &&
					              IsInteractiveCssNameTagState(commitState) &&
					              !g_inPracticeQueue.load(std::memory_order_acquire) &&
					              !IsCssNameTagTransitionPendingLocked();
					if (ForGloryOnline::Hygiene::ShouldCommitCssNameTagSync(
					        allowCommit,
					        testOverride,
					        remTag.restoredThisCssVisit,
					        restoredNow,
					        liveTagIdx,
					        remTag.idx))
					{
						const bool tagChanged =
							(g_rememberedNameTagIdx != remTag.idx) ||
							(g_hasRememberedKeyConfig != remTag.hasKeyConfig) ||
							(g_rememberedNameTag != remTag.nameTag) ||
							(remTag.hasKeyConfig && g_rememberedKeyConfig != remTag.keyConfig);
						g_rememberedNameTagIdx = remTag.idx;
						g_hasRememberedKeyConfig = remTag.hasKeyConfig;
						g_rememberedKeyConfig = remTag.keyConfig;
						g_rememberedNameTag = remTag.nameTag;
						if (restoredNow || tagChanged)
							g_cssMsbtRefreshPending = true;
						resyncLockedS4cp = ShouldResyncS4cpOnLockedNameTagChange(
							g_charPickActive,
							g_pairedRematchState == PairedRematchState::ActiveOnCss,
							g_charPickMyLocked,
							tagChanged);
					}
				}
				if (allowCommit)
				{
					if (restoredNow)
					{
						WriteU8(padEntry + 1u, liveTagIdx);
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
								if (s == static_cast<uint32_t>(localSlotIdx))
									WriteBE32(entryVa, liveTagIdx);
								else if (ReadBE32(entryVa) == liveTagIdx)
									WriteBE32(entryVa, ForGloryOnline::Hygiene::kNoNameTagIdx);
							}
						}
						WriteLocalCssSlotNameTagUtf16Be(localSlotIdx, remTag.nameTag);
					}
					g_restoredNameTagThisCssVisit.store(remTag.restoredThisCssVisit, std::memory_order_release);
					if (resyncLockedS4cp)
					{
						bool lockedHasKc = false;
						std::array<uint8_t, 60> lockedKc{};
						std::string lockedTag;
						SnapshotLocalKeyConfigAndNameTagForMatch(localSlotIdx, /*projectForNetplay=*/true, lockedHasKc, lockedKc, lockedTag);
#if defined(ENABLE_4GLORY_PLUGIN)
						lockedTag = smash4_online::filter_synced_custom_nametag(lockedTag);
#endif
						bool sendNow = false;
						{
							std::lock_guard lk(g_mtx);
							if (g_charPickMyLocked &&
							    (g_charPickActive || g_pairedRematchState == PairedRematchState::ActiveOnCss))
							{
								const int cpMySlot = std::clamp(g_charPickHandover.localSlot, 0, 7);
								auto& dst = g_activeSetup.players[cpMySlot];
								dst.hasKeyConfig = lockedHasKc;
								dst.keyConfig = lockedHasKc ? lockedKc : std::array<uint8_t, 60>{};
								dst.nametag = lockedTag;
								sendNow = true;
							}
						}
						if (sendNow)
						{
							NotifyS4cpLocalPayloadChanged();
							SendS4cpPacket();
						}
					}
				}
			}
		}

		// Execute any queued local kVaCommitSlotEntry (e.g. START auto-drop or X/Y team-shade cycle).
		// Defer while any native CSS sub-dialog (MiiSelectWindow / CustomSelectWindow) is open (#395).
		if (!ShouldDeferGuestCommitSlotEntry(HasActiveLocalCssSubWidget()))
		{
			bool doCommit = false;
			int cSlot = 0;
			uint8_t cFid = 0xFFu, cCid = 0u, cTeam = 0u;
			uint32_t cMiiSlot = 0xFFFFFFFFu;
			{
				std::lock_guard lk(g_mtx);
				if (g_pendingLocalCommit)
				{
					g_pendingLocalCommit = false;
					doCommit = true;
					cSlot = g_pendingLocalCommitSlot;
					cFid = g_pendingLocalCommitFid;
					cCid = g_pendingLocalCommitCid;
					cTeam = g_pendingLocalCommitTeam;
					cMiiSlot = g_rememberedMiiSlot;
				}
			}
			const uint32_t slotEntryVa = VaSlotEntry92Scratch();
			if (doCommit && cSlot >= 0 && cSlot < 4 && g_hasCommitSlotEntry && !g_inCommitSlotEntry &&
			    slotEntryVa != 0u && memory_isAddressRangeAccessible(slotEntryVa, 92))
			{
				uint8_t* dst = memory_getPointerFromVirtualOffset(slotEntryVa);
				PrepareSlotEntry92(dst, cSlot, false, 2u, cFid, cCid, cTeam, cMiiSlot);
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				g_inCommitSlotEntry = true;
				PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(cSlot), slotEntryVa);
				g_inCommitSlotEntry = false;
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				if (cFid != 0xFFu)
				{
					ClearStaleHeldCoinIfSlotPlaced(cSlot);
					SyncPlacedCoinAndTrack(ctx, cSlot, cFid);
				}
				if (cSlot == localSlotIdx && cFid != 0xFFu)
					ApplyLocalCursorSelectedState(localSlotIdx);
				std::lock_guard lk(g_mtx);
				g_lastCommittedPanel[cSlot] = { 2u, cFid, cCid, cTeam, g_cssMockVersion };
			}
		}

		// While awaiting RoomReply (localSlotIdx < 0), keep every cursor deactivated so Guest
		// never touches Slot 0 before their true Room slot (1..3) arrives.
		if (inRoom && localSlotIdx < 0 && cssF >= kRoomCssCursorReadyFrame)
		{
			int32_t unusedPad = -1;
			uint32_t unusedObj = 0u;
			DeactivateNonLocalRoomCursors(ctx, -1, unusedPad, unusedObj);
		}

		const uint32_t sb0 = (localSlotIdx >= 0)
			? (kVaCssSelectionBlock + static_cast<uint32_t>(localSlotIdx) * kCssSlotStride)
			: 0u;
		uint8_t kind0 = (sb0 != 0u) ? ReadU8(sb0 + 0x18u + 0x06u) : 1u;
		uint8_t liveFid = (sb0 != 0u) ? ReadU8(sb0 + 0x18u + 0x02u) : 0xFFu;
		uint8_t liveHolder0 = (sb0 != 0u) ? ReadU8(sb0 + 0x18u + 0x03u) : 0xFFu;
		uint8_t liveCid = (sb0 != 0u) ? ReadU8(sb0 + 0x18u + 0x04u) : 0u;
		if (localSlotIdx >= 0 && IsCssSlotRememberedPlaced(kind0, liveFid, liveHolder0))
			ClearStaleHeldCoinIfSlotPlaced(localSlotIdx);
		bool coinHeld = (localSlotIdx >= 0) ? IsLocalHeldCoinMatchedForSlot(localSlotIdx) : false;
		bool coinVisible = (localSlotIdx >= 0) ? IsLocalCoinVisibleForSlot(localSlotIdx) : false;
		bool padSlotBound = (localSlotIdx >= 0) ? IsLocalPadSlotBoundForSlot(localSlotIdx) : false;
		const bool localCursorActive = (localSlotIdx >= 0) ? IsLocalCursorActiveForSlot(localSlotIdx) : false;
		const bool localSittingOut =
			(inRoom && localSlotIdx >= 0 && localSlotIdx < static_cast<int>(rmSlotProbe.slots.size()) &&
			 (rmSlotProbe.slots[localSlotIdx].sittingOut || rmSlotProbe.slots[localSlotIdx].watching));

		bool anyNonLocalCursorActive = false;
		if (inRoom && !mockActiveTop && cssF >= kRoomCssCursorReadyFrame)
		{
			for (int s = 0; s < 4; ++s)
			{
				if (s != localSlotIdx && IsLocalCursorActiveForSlot(s))
				{
					anyNonLocalCursorActive = true;
					break;
				}
			}
		}
		if (anyNonLocalCursorActive)
		{
			int32_t unusedPad = -1;
			uint32_t unusedObj = 0u;
			DeactivateNonLocalRoomCursors(ctx, localSlotIdx, unusedPad, unusedObj);
		}

		// INVARIANT-OWNERSHIP(room-guest-cursor): Room slots 1..3 have no native tryJoinAllPads
		// binding on late RoomReply, Sit-Out return, RoomWatch exit, or controller reconnect;
		// re-bind if inactive or if an empty Human slot has a detached/hidden/unbound CssCoin.
		// Never overwrite an already-selected fighter (liveFid != 0xFF) with CommitSlotEntry(0xFF)!
		const bool needCursorRebind = (localSlotIdx >= 0) &&
			ShouldRebindInactiveRoomLocalCursor(
				inRoom, localSlotIdx, localSittingOut, kind0, localCursorActive, mockActiveTop, cssF);
		const bool needEmptyCoinHeal = (localSlotIdx >= 0) &&
			ShouldRecoverUnheldEmptyRoomCoin(
				inRoom, localSlotIdx, localSittingOut, kind0, liveFid, coinHeld, mockActiveTop, cssF,
				coinVisible, padSlotBound);
		if ((needCursorRebind || needEmptyCoinHeal) && g_hasCommitSlotEntry && !g_inCommitSlotEntry &&
		    !ShouldDeferGuestCommitSlotEntry(HasActiveLocalCssSubWidget()))
		{
			if (needEmptyCoinHeal && liveFid == 0xFFu)
			{
				const uint8_t healTeam = (localSlotIdx < static_cast<int>(rmSlotProbe.slots.size()))
					? rmSlotProbe.slots[localSlotIdx].team : 0u;
				AttachLocalRoomSlotHeldCoin(
					ctx, localSlotIdx, healTeam, kind0, liveFid, liveCid,
					coinHeld, coinVisible, padSlotBound);
			}
			else
			{
				const int32_t existingBoundPad = ReadActiveCursorBoundPadSlot(localSlotIdx);
				int32_t healPadSlot = -1;
				uint32_t healPadObj = 0u;
				DeactivateNonLocalRoomCursors(ctx, localSlotIdx, healPadSlot, healPadObj);
				const int32_t targetPadSlot = (existingBoundPad >= 0) ? existingBoundPad : healPadSlot;
				const uint32_t targetPadObj = (existingBoundPad >= 0) ? 0u : healPadObj;
				WriteCssPadSlotsToGuestWithPad(localSlotIdx, targetPadSlot, true);
				EnsureLocalRoomCursorActive(ctx, localSlotIdx, targetPadSlot, targetPadObj);
				padSlotBound = IsLocalPadSlotBoundForSlot(localSlotIdx);
			}
		}

		// Retail Smash 4 natural CSS flow: NEVER auto-prefill or auto-select a remembered character
		// on Online CSS (1v1 Unranked, Ranked, Direct, or Rooms). Coin starts in hand (coinHeld=1)
		// so B/picking work cleanly on every visit with zero ghost-restored fighter or stuck input.
		if (localSlotIdx >= 0 && !localSittingOut && coinHeld)
		{
			SnapLocalHeldCoinToHandIfNeeded(ctx, localSlotIdx);
		}
		const bool coinPlaced = (localSlotIdx >= 0 && !localSittingOut && kind0 == 2u && liveFid != 0xFFu && !coinHeld);

		const bool pendingEnterSssNow = g_pendingEnterStageSelect.load(std::memory_order_acquire);
		bool passThroughSssNow = false;
		bool roomLocalReadyNow = false;
		bool mayLockNow = true;
		{
			std::lock_guard lk(g_mtx);
			const bool pairedPendingEntryNow =
				(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
				 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
			passThroughSssNow = IsPendingBetweenGameCssTransition(
				pendingEnterSssNow, g_pendingReenterStageSelectAfterCss, g_pendingBo3NextGame,
				g_postStrikeCharPick.active, pairedPendingEntryNow);
			roomLocalReadyNow = g_roomLocalReady;
			mayLockNow = ComputeCurrentOnlineCssMayLockLocked(pendingEnterSssNow);
		}
		bool needBannerSync = false;
		std::vector<BoundLumenText> textsToFlush;
		bool restoreCustomMiiInGuestNow = false;
		uint32_t restoreCustomMiiSlotNow = ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
		bool markCustomMiiRestoredAfterSettle = false;
		const bool miiRestoredThisVisit = g_cssVisitMiiRestore.IsRestored();
		const bool userPickedMiiThisVisit = g_cssVisitMiiRestore.HasUserSelected();
		{
			std::lock_guard lk(g_mtx);
			g_localCoinPlaced = coinPlaced;
			g_localLiveFighterId = liveFid;
			g_localLiveCostumeId = liveCid;
			if (coinPlaced)
				g_cssCoinEntrySnapPending = false;
			if (coinPlaced && sb0 != 0u)
			{
				const uint32_t liveMiiSlot = (liveFid >= 1u && liveFid <= 3u && memory_isAddressRangeAccessible(sb0 + 0x18u + 0x40u, 4u))
					? ReadBE32(sb0 + 0x18u + 0x40u) : 0xFFFFFFFFu;
				const uint32_t resolvedRemMiiSlot = ForGloryOnline::Hygiene::ResolveObservedCssRememberedMiiSlot(
					liveFid, liveMiiSlot, g_rememberedFighterId, g_rememberedMiiSlot, cssF,
					ForGloryOnline::Hygiene::kCssNameTagSettleFrame, miiRestoredThisVisit, userPickedMiiThisVisit);
				if (liveFid < 1u || liveFid > 3u)
				{
					g_cssVisitMiiRestore.Reset();
				}
				else if (ForGloryOnline::Hygiene::ShouldRestoreCustomMiiOnCssFrame(
				             liveFid, liveMiiSlot, resolvedRemMiiSlot, cssF, miiRestoredThisVisit,
				             ForGloryOnline::Hygiene::kCssNameTagSettleFrame, userPickedMiiThisVisit))
				{
					restoreCustomMiiInGuestNow = true;
					restoreCustomMiiSlotNow = resolvedRemMiiSlot;
				}
				else if (resolvedRemMiiSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots &&
				         liveMiiSlot == resolvedRemMiiSlot &&
				         cssF >= ForGloryOnline::Hygiene::kCssNameTagSettleFrame)
				{
					markCustomMiiRestoredAfterSettle = true;
				}
				g_hasRememberedPick = true;
				g_rememberedFighterId = liveFid;
				g_rememberedCostumeId = liveCid;
				g_rememberedMiiSlot = resolvedRemMiiSlot;
			}
			if (g_cssLumenTextDirty && !g_cssBoundLumenTexts.empty())
			{
				g_cssLumenTextDirty = false;
				textsToFlush = g_cssBoundLumenTexts;
			}
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (restoreCustomMiiInGuestNow && localSlotIdx >= 0 && localSlotIdx < 8)
		{
			const smash4_online::CssMiiSpecialsOverride miiSpecSnap = SnapshotCssMiiSpecialsOverride();
			const uint32_t restoredSlot = ForGloryOnline::Extensions::RestoreCustomMiiToGuestCssSlot(
				static_cast<uint32_t>(localSlotIdx),
				liveFid,
				restoreCustomMiiSlotNow,
				GetActiveOnlineCustomMiiSize(),
				/*injectGuestMiiManager=*/true,
				miiSpecSnap.active ? &miiSpecSnap : nullptr);
			if (restoredSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots &&
			    cssF >= ForGloryOnline::Hygiene::kCssNameTagSettleFrame)
			{
				g_cssVisitMiiRestore.MarkRestored();
			}
		}
		else if (markCustomMiiRestoredAfterSettle)
		{
			g_cssVisitMiiRestore.MarkRestored();
		}
		{
			uint32_t syncedMiiSlot = kMiiSlotInvalid;
			{
				std::lock_guard lk(g_mtx);
				syncedMiiSlot = g_rememberedMiiSlot;
			}
			SyncCssMiiSpecialsStateOnCss(localSlotIdx, coinPlaced, liveFid, syncedMiiSlot);
			DrainPendingCssMiiSpecialsEventsOnCss(
				localSlotIdx, inRoom, localSittingOut, kind0, coinPlaced, liveFid,
				lockedNow, roomLocalReadyNow, passThroughSssNow);
		}
#else
		if (markCustomMiiRestoredAfterSettle)
			g_cssVisitMiiRestore.MarkRestored();
#endif
		// Evaluate READY TO FIGHT! banner AFTER draining Mii Specials picker events so both
		// controller AND mouse open/close hide/restore the banner on the exact same frame.
		{
			std::lock_guard lk(g_mtx);
			const bool miiPickerOpenNow = IsCssMiiSpecialsPickerOpenLocked();
			const bool wantBanner = ShouldShowOnlineCssReadyBanner(
				inRoom, localSlotIdx, localSittingOut, coinPlaced, lockedNow || passThroughSssNow,
				roomLocalReadyNow, mayLockNow, miiPickerOpenNow, inRoom && rmSlotProbe.joining);
			if (ShouldSyncCssReadyBannerNow(wantBanner, g_cssReadyBannerShown, cssF))
			{
				g_cssReadyBannerShown = wantBanner;
				needBannerSync = true;
			}
		}

		// Keep decided slots synced when coin is placed
		if (coinPlaced && sb0 != 0u)
		{
			WriteU8(sb0 + 0x18u + 0x07u, liveFid);
			WriteU8(sb0 + 0x18u + 0x08u, liveCid);
		}

		// Preserve the local player's Room handicap across CSS fighter swaps / coin drops
		// (retail 0x02049C70 reads [0x103393F3] on coin drop and resets to 0 unless kept synced)
		// while still honoring intentional dial edits back to 0% and enforcing 0% outside Rooms.
		// Surface clear match-wide Input Buffer notice whenever 4xM 10%/20%/30% Handicap is selected on CSS.
		{
			static uint8_t s_lastWarnedHandicapIdx = 0u;
			const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
			const bool modHcActive = (hcPol.handicapMode == 2u && hcPol.maxHandicapPct > 0u);
			const uint8_t rawLiveHcIdx = (sb0 != 0u) ? ReadU8(sb0 + 0x18u + 0x00u) : 0u;
			uint8_t prevRemHc = 0u;
			uint8_t prevFid = 0xFFu;
			bool prevHeld = true;
			{
				std::lock_guard lk(g_mtx);
				prevRemHc = g_rememberedRoomHandicapIdx;
				prevFid = g_roomHandicapCssTracker.observedFid;
				prevHeld = g_roomHandicapCssTracker.observedCoinHeld;
			}
			const RoomCssHandicapStepResult hcStep = ResolveRoomCssHandicapStep(
				inRoom, hcPol, rawLiveHcIdx, prevRemHc, liveFid, prevFid, coinHeld, prevHeld);
			{
				std::lock_guard lk(g_mtx);
				g_rememberedRoomHandicapIdx = hcStep.nextRememberedIdx;
				g_roomHandicapCssTracker.observedFid = liveFid;
				g_roomHandicapCssTracker.observedCoinHeld = coinHeld;
			}
			if (sb0 != 0u && localSlotIdx >= 0 && localSlotIdx < 8 && hcStep.writeToGuestSlot)
			{
				WriteU8(sb0 + 0x18u + 0x00u, hcStep.effectiveIdx);
				const uint16_t hcDmg = RetailHandicapDamageForIdx(hcStep.effectiveIdx);
				if (IsGuestWritable(kVaCssSelectionBlock + 0x448u + static_cast<uint32_t>(localSlotIdx) * 2u, 2u))
					WriteBE16(kVaCssSelectionBlock + 0x448u + static_cast<uint32_t>(localSlotIdx) * 2u, hcDmg);
			}
			if (hcStep.writeGlobalCache && IsGuestWritable(kVaCssGlobalHandicapIdx, 4u))
			{
				WriteBE32(kVaCssGlobalHandicapIdx, static_cast<uint32_t>(hcStep.effectiveIdx));
			}
			const uint8_t curHcIdx = modHcActive ? hcStep.effectiveIdx : 0u;
			if (curHcIdx != s_lastWarnedHandicapIdx)
			{
				s_lastWarnedHandicapIdx = curHcIdx;
				const std::string warn = FormatFourXmInputBufferWarning(modHcActive, curHcIdx);
				if (!warn.empty())
				{
					std::lock_guard lk(g_mtx);
					g_roomRulesToast = warn;
					g_roomRulesToastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(6);
				}
			}
		}

		if (cssF == 40u)
		{
			size_t boundCount = 0;
			{
				std::lock_guard lk(g_mtx);
				boundCount = g_cssBoundLumenTexts.size();
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] CSS frame 40: kind0={}, liveFid={}, coinHeld={}, coinPlaced={}, boundLumenTexts={}",
				static_cast<unsigned>(kind0), static_cast<unsigned>(liveFid), coinHeld ? 1 : 0, coinPlaced ? 1 : 0, boundCount);
		}

		// Trigger readyObj->vtable[9]() (0x028AED58), which queries our hooked CSS::isReadyToFight (0x0290CD88)
		// and natively slides Smash 4's flaming READY TO FIGHT! banner IN when coin is placed and OUT when searching!
		if (needBannerSync && cssThis >= 0x10000000u && memory_isAddressRangeAccessible(cssThis + 468u, 4))
		{
			const uint32_t readyObj = ReadBE32(cssThis + 468u);
			if (readyObj >= 0x10000000u && memory_isAddressRangeAccessible(readyObj + 20u, 4))
			{
				const uint32_t vtbl = ReadBE32(readyObj + 20u);
				const uint32_t updateVisFn = (vtbl >= 0x10000000u && memory_isAddressRangeAccessible(vtbl + 36u, 4))
					? ReadBE32(vtbl + 36u)
					: 0u;
				if (updateVisFn >= 0x02000000u && updateVisFn < 0x05000000u)
					PoyoBridge::CallGuest(ctx, updateVisFn, readyObj, 0u);
			}
		}
		for (const auto& b : textsToFlush)
		{
			if (b.lumenDoc >= 0x10000000u && memory_isAddressRangeAccessible(b.lumenDoc, 16))
				PoyoBridge::CallGuest(ctx, 0x028954F4u, b.lumenDoc, b.textId, b.poolVa);
		}

		// Enforce P2..P4 slots: empty in 1v1 modes; native Smash 4 fighter portraits via sub_0290ADA4,
		// team colors, grey SIT OUT/WATCHING cards (CPU dial hidden!), and per-slot nameplates in 4-panel Room CSS!
		if (inRoom)
		{
			const auto room = GetEffectiveRoomSnapshot();
			bool hasOptTeams = false;
			BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
			int lastTeamApplied = -1;
			bool mockActive = false;
			uint32_t mockVer = 0;
			uint32_t lastMockVer = 0;
			bool localReadyCopy = false;
			bool roomCpActive = false;
			int roomCpWinSlot = -1;
			BrawlOnlineCore::MatchHandover roomCpHandover{};
			std::array<bool, 8> roomCpPeerLockedArr{};
			std::array<uint8_t, 8> roomCpPeerFidArr{};
			roomCpPeerFidArr.fill(0xFFu);
			std::array<uint8_t, 8> roomCpPeerCidArr{};
			uint32_t panelDoc = 0u;
			std::array<uint32_t, 4> panelObjs{};
			std::array<bool, 4> prevOcc{};
			// Mirror server-pushed rules/ruleset onto guests automatically (with toast on change).
			SyncGuestRulesFromRoomSnapshot(room, true);
			{
				std::lock_guard lk(g_mtx);
				hasOptTeams = g_roomOptHasTeams;
				optTeams = g_roomOptTeamsMode;
				lastTeamApplied = g_cssLastTeamModeApplied;
				mockActive = g_mockRoomActive;
				mockVer = g_cssMockVersion;
				lastMockVer = g_cssLastMockVersionApplied;
				localReadyCopy = g_roomLocalReady;
				roomCpActive = g_charPickActive;
				roomCpWinSlot = g_charPickWinnerSlot;
				if (roomCpActive && roomCpWinSlot >= 0)
				{
					roomCpHandover = g_charPickHandover;
					for (size_t i = 0; i < 8u; ++i)
					{
						roomCpPeerLockedArr[i] = g_charPickPeerSlots[i].locked;
						roomCpPeerFidArr[i] = g_charPickPeerSlots[i].fighterId;
						roomCpPeerCidArr[i] = g_charPickPeerSlots[i].costumeId;
					}
				}
				panelDoc = g_panelLumenDoc;
				panelObjs = g_panelNametagObj;
				prevOcc = g_prevRoomOccupied;
			}
			// Play join/leave SFX when room occupancy transitions.
			if (room.inRoom && cssF >= 20u)
			{
				for (int s = 0; s < 4 && s < static_cast<int>(room.slots.size()); ++s)
				{
					const bool occ = room.slots[s].occupied;
					if (occ != prevOcc[s])
					{
						if (s != room.localSlot)
							g_pendingCssSfx.store(occ ? 1u : 2u, std::memory_order_release);
						std::lock_guard lk(g_mtx);
						g_prevRoomOccupied[s] = occ;
					}
				}
			}

			const auto activeTeams = (room.inRoom && !hasOptTeams) ? room.teamsMode : (hasOptTeams ? optTeams : room.teamsMode);
			const bool wantTeams = (activeTeams != BrawlOnlineCore::RoomTeamsMode::Ffa);
			const int localRoomSlot = ResolveLocalCssCursorIdx(true, room.localSlot);

			// Commit panel state natively via CSS::commitSlotEntry (0x0290ADA4) ONLY when changed!
			// Defer while any native CSS sub-dialog (MiiSelectWindow / CustomSelectWindow) is open
			// so CursorManager::syncFromCssSelectionBlock never zeroes cursor->heldCoin (#395).
			bool roomCustomFightersNow = false;
			{
				std::lock_guard lk(g_mtx);
				roomCustomFightersNow = g_roomRules.customFighters;
			}
			auto commitRoomPanel = [&](int slotIdx, uint8_t kind, uint8_t fid, uint8_t cid, uint8_t team) {
				if (slotIdx < 0 || slotIdx >= 4)
					return;
				if (ShouldDeferGuestCommitSlotEntry(HasActiveLocalCssSubWidget()))
					return;
				{
					std::lock_guard lk(g_mtx);
					g_panelPortraits[slotIdx] = (kind == 2u) ? fid : 0xFFu;
					auto& prev = g_lastCommittedPanel[slotIdx];
					if (prev.kind == kind && prev.fid == fid && prev.cid == cid && prev.team == team && prev.mockVer == mockVer)
						return;
					prev = { kind, fid, cid, team, mockVer };
					g_cssCoinPosSync.InvalidateSlot(slotIdx);
				}
				const uint32_t slotEntryVa = VaSlotEntry92Scratch();
				if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && slotEntryVa != 0u && memory_isAddressRangeAccessible(slotEntryVa, 92))
				{
					uint32_t panelMiiSlot = 0xFFFFFFFFu;
					if (localRoomSlot >= 0 && slotIdx == localRoomSlot && fid >= 1u && fid <= 3u)
					{
						std::lock_guard lk(g_mtx);
						panelMiiSlot = g_rememberedMiiSlot;
					}
					uint8_t* dst = memory_getPointerFromVirtualOffset(slotEntryVa);
					PrepareSlotEntry92(dst, slotIdx, false, kind, fid, cid, team, panelMiiSlot);
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					g_inCommitSlotEntry = true;
					PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, static_cast<uint32_t>(slotIdx), slotEntryVa);
					g_inCommitSlotEntry = false;
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					if (kind == 2u && fid != 0xFFu)
						SyncPlacedCoinAndTrack(ctx, slotIdx, fid);
				}
				else
				{
					const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride;
					WriteU8(sb + 0x18u + 0x02u, fid);
					WriteU8(sb + 0x18u + 0x03u, 0xFFu);
					WriteU8(sb + 0x18u + 0x04u, cid);
					WriteU8(sb + 0x18u + 0x05u, team);
					WriteU8(sb + 0x18u + 0x06u, kind);
					WriteU8(sb + 0x18u + 0x07u, fid);
					WriteU8(sb + 0x18u + 0x08u, cid);
					WriteU8(sb + 0x18u + 0x09u, static_cast<uint8_t>(slotIdx));
					ClearNonMiiCssSlotCustomMoveFields(sb, kind, fid, roomCustomFightersNow);
				}
			};

			if (cssF >= 18u)
			{
				int roomActiveRemoteCount = 0;
				for (int s = 0; s < 4 && s < static_cast<int>(room.slots.size()); ++s)
				{
					if (s != localRoomSlot && room.slots[s].occupied && !room.slots[s].sittingOut && !room.slots[s].watching)
						++roomActiveRemoteCount;
				}
				for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
				{
					if (slotIdx >= static_cast<int>(room.slots.size()))
					{
						commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, 0u);
						continue;
					}
					const auto& sl = room.slots[slotIdx];
					const uint8_t t = wantTeams ? sl.team : 0u;
					if (sl.occupied && (sl.sittingOut || sl.watching))
					{
						commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, t); // Clean neutral card (NO CPU badge or split!)
					}
					else if (localRoomSlot >= 0 && slotIdx == localRoomSlot)
					{
						if (sl.occupied && mockActive && sl.fighterId != 0xFFu && !coinPlaced)
							commitRoomPanel(slotIdx, 2u, sl.fighterId, sl.costumeId, t);
						else if (coinPlaced && sb0 != 0u)
						{
							WriteU8(sb0 + 0x18u + 0x05u, t);
							std::lock_guard lk(g_mtx);
							g_panelPortraits[slotIdx] = liveFid;
						}
						else
						{
							uint8_t lastCommittedKind = 0u;
							{
								std::lock_guard lk(g_mtx);
								if (localRoomSlot >= 0 && localRoomSlot < 4)
									lastCommittedKind = g_lastCommittedPanel[localRoomSlot].kind;
							}
							if (!ShouldDeferGuestCommitSlotEntry(HasActiveLocalCssSubWidget()) &&
							    ShouldRebindLocalRoomSlotAfterSitOut(
								    cssF, mockActive, false, coinPlaced, kind0, liveFid, coinHeld, lastCommittedKind,
								    coinVisible, padSlotBound))
							{
								AttachLocalRoomSlotHeldCoin(
									ctx, localRoomSlot, t, kind0, liveFid, liveCid,
									coinHeld, coinVisible, padSlotBound);
								std::lock_guard lk(g_mtx);
								g_lastCommittedPanel[localRoomSlot] = { 2u, 0xFFu, 0u, t, mockVer };
								g_panelPortraits[slotIdx] = 0xFFu;
							}
							else
							{
								if (sb0 != 0u)
									WriteU8(sb0 + 0x18u + 0x05u, t);
								std::lock_guard lk(g_mtx);
								g_panelPortraits[slotIdx] = 0xFFu;
							}
						}
					}
					else
					{
						RoomCharPickPanelResolution cpRes{};
						if (roomCpActive && roomCpWinSlot >= 0 && sl.occupied && !sl.sittingOut && !sl.watching)
						{
							cpRes = ResolveRoomCharPickPanelState(
								sl,
								roomCpHandover,
								roomCpPeerLockedArr,
								roomCpPeerFidArr,
								roomCpPeerCidArr,
								roomActiveRemoteCount);
						}
						if (cpRes.inCharPickMatch)
						{
							if (cpRes.locked && cpRes.fighterId != 0xFFu)
								commitRoomPanel(slotIdx, 2u, cpRes.fighterId, cpRes.costumeId, t);
							else
								commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, t);
						}
						else if (ShouldRenderRemoteRoomSlotFighter(
							         sl.occupied, sl.sittingOut, sl.watching, sl.fighterId, room.gameNumber, room.roomStatus))
						{
							commitRoomPanel(slotIdx, 2u, sl.fighterId, sl.costumeId, t);
						}
						else
						{
							commitRoomPanel(slotIdx, 1u, 0xFFu, 0u, t);
						}
					}
				}
			}

			// Trigger native sub_0290D068 repaint whenever team mode, room rules, or mock version changes!
			RoomRulesConfig curRoomRules{};
			uint64_t lastRulesSig = 0u;
			int lastHeaderCanEdit = -1;
			{
				std::lock_guard lk(g_mtx);
				curRoomRules = g_roomRules;
				lastRulesSig = g_cssLastRulesSyncSig;
				lastHeaderCanEdit = g_cssLastHeaderCanEdit;
			}
			const EffectiveHandicapPolicy hcSigPol = GetActiveOnlineHandicapPolicy();
			const uint64_t curRulesSig = ComputeCssNativeRulesSyncSig(
				wantTeams,
				curRoomRules.style,
				curRoomRules.stocks,
				curRoomRules.timeMinutes,
				curRoomRules.damageRatio,
				curRoomRules.customFighters,
				curRoomRules.teamAttack,
				curRoomRules.pauseNormal,
				curRoomRules.scoreDisplay,
				curRoomRules.damageGauge,
				ClampRetailItemFrequency(curRoomRules.itemFrequency),
				hcSigPol.handicapMode,
				hcSigPol.maxHandicapPct,
				mockVer);
			const bool rulesDirty = g_cssNativeRulesDirty.exchange(false, std::memory_order_acq_rel);
			const bool wantNativeRulesSync =
				cssF >= 1u &&
				(rulesDirty || curRulesSig != lastRulesSig || (wantTeams ? 1 : 0) != lastTeamApplied || mockVer != lastMockVer);
			bool syncedRulesThisFrame = false;
			if (wantNativeRulesSync && HasActiveLocalCssSubWidget())
			{
				// Defer kVaSetTeamRules while MiiSelectWindow/CustomSelectWindow is open so
				// active sub-dialog cursor/coin state is never disturbed; re-arm dirty flag.
				if (rulesDirty)
					g_cssNativeRulesDirty.store(true, std::memory_order_release);
			}
			else if (wantNativeRulesSync)
			{
				SyncNativeRules(ctx, wantTeams, curRoomRules);
				RefreshBtn02EmblemNative(ctx, cssThis);
				syncedRulesThisFrame = true;
				std::lock_guard lk(g_mtx);
				g_cssLastTeamModeApplied = wantTeams ? 1 : 0;
				g_cssLastMockVersionApplied = mockVer;
				g_cssLastRulesSyncSig = curRulesSig;
				// FFA <-> Team Battle / rule rebuilds reset native CSS coin visuals; re-sync all placed coins.
				g_cssCoinPosSync.ResetAll();
			}
			// Retry any placed Room coins whose early PanelMgr::getFighterIconPos returned (-1,-1)/(0,0)
			// or that were invalidated by a rules/FFA<->Teams rebuild or intro settle checkpoint.
			if (cssF >= 1u)
			{
				const bool settleOrRules = syncedRulesThisFrame || IsCssIntroSettleCheckpoint(cssF);
				RetryUnsyncedPlacedCoinsOnCssFrame(
					ctx, localRoomSlot, coinHeld,
					settleOrRules,
					settleOrRules);
			}
			const bool canEditNow = (!room.inRoom || room.isHost) && (room.roomStatus == 0u);
			const int canEditVal = canEditNow ? 1 : 0;
			if (cssF >= 1u && (cssF == 1u || cssF == 20u || syncedRulesThisFrame || canEditVal != lastHeaderCanEdit))
			{
				SyncCssHeaderRuleControls(ctx, cssThis, canEditNow, true);
				std::lock_guard lk(g_mtx);
				g_cssLastHeaderCanEdit = canEditVal;
			}

			// Push per-panel nameplates into g_panelLumenDoc textIdx = 11..14 AND force nameplate MC visible!
			const bool panelSettleFrame = (cssF == 1u || cssF == 20u || cssF == 45u || mockVer != lastMockVer);
			if (cssF >= 1u && panelDoc >= 0x10000000u && memory_isAddressRangeAccessible(panelDoc, 16))
			{
				for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
				{
					const std::string wantTxt = BuildPanelDisplayName(room, slotIdx, localReadyCopy);
					bool changed = false;
					{
						std::lock_guard lk(g_mtx);
						if (g_panelTexts[slotIdx] != wantTxt || panelSettleFrame)
						{
							g_panelTexts[slotIdx] = wantTxt;
							changed = true;
						}
					}
					if (changed)
					{
						const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slotIdx), wantTxt);
						if (poolVa != 0u)
						{
							const uint32_t savedR3 = ctx.gpr[3];
							const uint32_t savedR4 = ctx.gpr[4];
							const uint32_t savedR5 = ctx.gpr[5];
							g_inPanelTextWrite = true;
							PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, panelDoc, static_cast<uint32_t>(11 + slotIdx), poolVa);
							g_inPanelTextWrite = false;
							if (g_hasLumenMcSetVisible && panelObjs[slotIdx] >= 0x10000000u &&
							    memory_isAddressRangeAccessible(panelObjs[slotIdx] + 0x34u, 8))
							{
								// Keep nameplate MovieClip visible for all 4 Room slots so unoccupied
								// slots show "OPEN" / dimmed "CLOSED" and hosts can click P3/P4 to toggle capacity.
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObjs[slotIdx] + 0x34u, 1u);
							}
							ctx.gpr[3] = savedR3;
							ctx.gpr[4] = savedR4;
							ctx.gpr[5] = savedR5;
						}
					}
				}
			}

			if (cssF >= 1u && g_hasLumenMcSetVisible)
			{
				std::string line2Copy;
				{
					std::lock_guard lk(g_mtx);
					line2Copy = g_cssHeaderLine2;
				}
				ApplyNativeBtn08Repurpose(ctx, ResolveBtn08WidgetFromCssScene(cssThis), line2Copy);
			}

			// Native Lumen polish on Room CSS (strictly change-driven after initial settle frames to avoid 60 Hz PPC stalls!)
			if (cssF >= 1u && g_hasLumenMcSetVisible)
			{
				std::array<uint32_t, 4> nothingWidgets{};
				std::array<uint32_t, 4> winWidgets{};
				std::array<uint16_t, 4> lastWins{};
				uint8_t prevOccMask = 0xFFu;
				uint8_t prevHideMask = 0xFFu;
				uint8_t prevWinMask = 0xFFu;
				uint8_t prevClosedMask = 0xFFu;
				std::array<uint16_t, 4> roomEffWins{};
				{
					std::lock_guard lk(g_mtx);
					nothingWidgets = g_panelNothingCtrWidgets;
					winWidgets = g_panelWinWidgets;
					lastWins = g_panelLastWins;
					prevOccMask = g_cssLastPanelOccMask;
					prevHideMask = g_cssLastPanelHidePromptMask;
					prevWinMask = g_cssLastPanelWinVisMask;
					prevClosedMask = g_cssLastPanelClosedMask;
					if (room.inRoom && room.code != g_roomLocalSessionWinsCode)
					{
						g_roomLocalSessionWins.fill(0u);
						g_roomLocalSessionWinNames.fill({});
						g_roomLocalSessionWinsCode = room.code;
					}
					for (int s = 0; s < 4; ++s)
					{
						const bool occS = (s < static_cast<int>(room.slots.size()) && room.slots[s].occupied);
						const std::string occName = occS ? room.slots[s].name : std::string{};
						if (!occS || occName != g_roomLocalSessionWinNames[s])
						{
							g_roomLocalSessionWins[s] = 0u;
							g_roomLocalSessionWinNames[s] = occName;
						}
						roomEffWins[s] = occS
							? std::max<uint16_t>(room.slots[s].wins, g_roomLocalSessionWins[s])
							: 0u;
					}
				}
				const bool settlePass = (cssF == 1u || cssF == 20u || cssF == 45u || mockVer != lastMockVer);
				uint8_t curOccMask = 0u;
				uint8_t curHideMask = 0u;
				uint8_t curWinMask = 0u;
				uint8_t curClosedMask = 0u;
				bool anyWinChanged = false;
				for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
				{
					const bool occ = (slotIdx < static_cast<int>(room.slots.size()) && room.slots[slotIdx].occupied);
					const bool isClosed = !occ && !IsRoomSlotOpen(room, slotIdx);
					const bool isSitOutOrWatch = occ && (room.slots[slotIdx].sittingOut || room.slots[slotIdx].watching);
					const bool isDimmed = isClosed || isSitOutOrWatch;
					if (occ) curOccMask |= static_cast<uint8_t>(1u << slotIdx);
					if (isDimmed) curClosedMask |= static_cast<uint8_t>(1u << slotIdx);
					if (ShouldHidePanelPrompt(slotIdx, true)) curHideMask |= static_cast<uint8_t>(1u << slotIdx);
					const uint16_t wins = roomEffWins[slotIdx];
					if (wins > 0u) curWinMask |= static_cast<uint8_t>(1u << slotIdx);
					if (wins != lastWins[slotIdx]) anyWinChanged = true;
				}

				if (settlePass || curOccMask != prevOccMask || curHideMask != prevHideMask ||
				    curWinMask != prevWinMask || curClosedMask != prevClosedMask || anyWinChanged)
				{
					const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
					for (int slotIdx = 0; slotIdx < 4; ++slotIdx)
					{
						const uint8_t bit = static_cast<uint8_t>(1u << slotIdx);
						const bool occ = (curOccMask & bit) != 0u;
						const bool isClosed = (curClosedMask & bit) != 0u;
						const bool hidePrompt = (curHideMask & bit) != 0u;
						const uint16_t wins = roomEffWins[slotIdx];

						if ((ShouldRefreshRoomPanelSlot(settlePass, prevOccMask, curOccMask, slotIdx) ||
						     ShouldRefreshRoomPanelSlot(settlePass, prevClosedMask, curClosedMask, slotIdx)) &&
						    panelObjs[slotIdx] >= 0x10000000u && memory_isAddressRangeAccessible(panelObjs[slotIdx] + 0x34u, 8u))
						{
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObjs[slotIdx] + 0x34u, 1u);
						}
						if (ShouldRefreshRoomPanelSlot(settlePass, prevClosedMask, curClosedMask, slotIdx) &&
						    panelObjs[slotIdx] >= 0x10000000u)
						{
							ApplyPanelClosedDimmingNative(ctx, panelObjs[slotIdx], isClosed);
						}
						if (ShouldRefreshRoomPanelSlot(settlePass, prevHideMask, curHideMask, slotIdx) &&
						    nothingWidgets[slotIdx] >= 0x10000000u)
						{
							SetPanelNothingCtrVisibleNative(ctx, nothingWidgets[slotIdx], !hidePrompt);
						}
						const uint32_t winWidget = ResolvePanelWinWidgetForSlot(winWidgets, slotIdx);
						if ((ShouldRefreshRoomPanelSlot(settlePass, prevWinMask, curWinMask, slotIdx) || wins != lastWins[slotIdx]) &&
						    winWidget >= 0x10000000u)
						{
							SyncCssPanelWinStarsSlotNative(ctx, winWidget, slotIdx, wins, lastWins[slotIdx], settlePass);
						}
					}
					ctx.gpr[3] = sr3;
					ctx.gpr[4] = sr4;
					ctx.gpr[5] = sr5;
					ctx.gpr[6] = sr6;
					{
						std::lock_guard lk(g_mtx);
						g_cssLastPanelOccMask = curOccMask;
						g_cssLastPanelHidePromptMask = curHideMask;
						g_cssLastPanelWinVisMask = curWinMask;
						g_cssLastPanelClosedMask = curClosedMask;
					}
				}
			}

			// Single-source live coin-drop / unselect / ready broadcast on Room CSS so peers
			// see our authoritative pick and ready state without any cross-thread swap-loop race.
			if (room.inRoom && localRoomSlot >= 0 && !mockActive && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const uint8_t canonCid = coinPlaced
					? CanonicalizeLocalWireCostumeId(liveFid, liveCid, GetLocalRandomWireByte())
					: 0u;
				RoomCssLockBroadcastDecision bcast{};
				uint8_t stocksCopy = 2u;
				{
					std::lock_guard lk(g_mtx);
					stocksCopy = g_roomRules.stocks;
					bcast = ResolveRoomCssLockBroadcast(
						room.inRoom,
						localRoomSlot,
						mockActive,
						coinPlaced,
						liveFid,
						canonCid,
						localReadyCopy,
						room.gameNumber,
						stocksCopy,
						g_lastReportedRoomCoinPlaced,
						g_lastReportedRoomCoinFid,
						g_lastReportedRoomCoinCid,
						g_lastReportedRoomReady,
						g_cssLastRoomLockSig);
					if (bcast.shouldSend)
					{
						g_lastReportedRoomCoinPlaced = coinPlaced;
						g_lastReportedRoomCoinFid = bcast.reportFid;
						g_lastReportedRoomCoinCid = bcast.reportCid;
						g_lastReportedRoomReady = localReadyCopy;
						g_cssLastRoomLockSig = bcast.lockSig;
					}
				}
				if (bcast.shouldSend)
				{
					BrawlOnlineCore::RoomSetLocalLock(
						localReadyCopy, room.gameNumber, bcast.reportFid, bcast.reportCid, stocksCopy);
				}
			}
		}
		else
		{
			bool pairedNow = false;
			bool cpActiveNow = false;
			int cpWinSlotNow = -1;
			bool cpPeerLockedNow = false;
			uint8_t pairedFid = 0xFFu;
			uint8_t pairedCid = 0u;
			uint32_t panelDocReady = 0u;
			{
				std::lock_guard lk(g_mtx);
				pairedNow = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
				cpActiveNow = g_charPickActive;
				cpWinSlotNow = g_charPickWinnerSlot;
				cpPeerLockedNow = g_charPickPeerLocked;
				pairedFid = g_charPickPeerFighter;
				pairedCid = g_charPickPeerCostume;
				panelDocReady = g_panelLumenDoc;
			}
			const bool showOppCard = ShouldShow1v1CssOpponentCard(
				pairedNow, cpActiveNow, cpWinSlotNow, cpPeerLockedNow, pairedFid);
			const bool cssPanelsReady = (cssThis >= 0x10000000u && panelDocReady >= 0x10000000u);
			// Keep P3..P4 always empty in 1v1; populate native P2 chara_base card with live opponent
			// fighter portrait when paired in Unranked/Direct rematch OR when the Ranked Bo3 winner has
			// locked their character for Game 2+ counterpick (strictly post-Init, zero pad-slot writes!).
			for (uint32_t slot = showOppCard ? 2u : 1u; slot < 4u; ++slot)
			{
				const uint32_t sb = kVaCssSelectionBlock + slot * kCssSlotStride;
				WriteU8(sb + 0x18u + 0x06u, 1u); // Empty (blocked from local join)
				WriteU8(sb + 0x18u + 0x02u, 0xFFu);
				WriteU8(sb + 0x18u + 0x07u, 0xFFu);
				ClearNonMiiCssSlotCustomMoveFields(sb, 1u, 0xFFu);
			}
			if (!showOppCard && cssPanelsReady && !ShouldDeferGuestCommitSlotEntry(HasActiveLocalCssSubWidget()))
			{
				const uint32_t sb1 = kVaCssSelectionBlock + 1u * kCssSlotStride;
				const uint8_t liveSb1Kind = memory_isAddressRangeAccessible(sb1 + 0x18u + 0x06u, 1u)
					? ReadU8(sb1 + 0x18u + 0x06u) : 1u;
				const uint8_t liveSb1Fid = memory_isAddressRangeAccessible(sb1 + 0x18u + 0x02u, 1u)
					? ReadU8(sb1 + 0x18u + 0x02u) : 0xFFu;
				const bool forceClearP2 = g_forceClear1v1P2Panel.load(std::memory_order_acquire);
				bool needClearP2 = false;
				{
					std::lock_guard lk(g_mtx);
					if (ShouldClear1v1P2PanelOnUnpairedCss(
					        forceClearP2, g_lastCommittedPanel[1].kind, liveSb1Kind, liveSb1Fid))
					{
						g_lastCommittedPanel[1] = { 1u, 0xFFu, 0u, 0u, 0u };
						needClearP2 = true;
					}
				}
				if (needClearP2)
				{
					const uint32_t slotEntryVa = VaSlotEntry92Scratch();
					if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && slotEntryVa != 0u && memory_isAddressRangeAccessible(slotEntryVa, 92))
					{
						uint8_t* dst = memory_getPointerFromVirtualOffset(slotEntryVa);
						PrepareSlotEntry92(dst, 1, false, 1u, 0xFFu, 0u, 0u);
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						g_inCommitSlotEntry = true;
						PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, 1u, slotEntryVa);
						g_inCommitSlotEntry = false;
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
						ClearNonMiiCssSlotCustomMoveFields(sb1, 1u, 0xFFu);
						g_forceClear1v1P2Panel.store(false, std::memory_order_release);
					}
					else
					{
						ClearNonMiiCssSlotCustomMoveFields(sb1, 1u, 0xFFu);
					}
				}
			}
			if (showOppCard && cssPanelsReady && !ShouldDeferGuestCommitSlotEntry(HasActiveLocalCssSubWidget()))
			{
				const uint8_t wantKind = (pairedFid != 0xFFu) ? 2u : 1u;
				bool needP2Commit = false;
				{
					std::lock_guard lk(g_mtx);
					auto& prev = g_lastCommittedPanel[1];
					if (prev.kind != wantKind || prev.fid != pairedFid || prev.cid != pairedCid)
					{
						prev = { wantKind, pairedFid, pairedCid, 0u, 0u };
						needP2Commit = true;
					}
				}
				if (needP2Commit)
				{
					g_forceClear1v1P2Panel.store(false, std::memory_order_release);
					const uint32_t slotEntryVa = VaSlotEntry92Scratch();
					if (g_hasCommitSlotEntry && !g_inCommitSlotEntry && slotEntryVa != 0u && memory_isAddressRangeAccessible(slotEntryVa, 92))
					{
						uint8_t* dst = memory_getPointerFromVirtualOffset(slotEntryVa);
						PrepareSlotEntry92(dst, 1, false, wantKind, pairedFid, pairedCid, 0u);
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						g_inCommitSlotEntry = true;
						PoyoBridge::CallGuest(ctx, kVaCommitSlotEntry, 1u, slotEntryVa);
						g_inCommitSlotEntry = false;
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
						if (wantKind == 2u && pairedFid != 0xFFu)
							SyncPlacedCoinAndTrack(ctx, 1, pairedFid);
					}
					else
					{
						const uint32_t sb1 = kVaCssSelectionBlock + 1u * kCssSlotStride;
						WriteU8(sb1 + 0x18u + 0x02u, pairedFid);
						WriteU8(sb1 + 0x18u + 0x03u, 0xFFu);
						WriteU8(sb1 + 0x18u + 0x04u, pairedCid);
						WriteU8(sb1 + 0x18u + 0x05u, 0u);
						WriteU8(sb1 + 0x18u + 0x06u, wantKind);
						WriteU8(sb1 + 0x18u + 0x07u, pairedFid);
						WriteU8(sb1 + 0x18u + 0x08u, pairedCid);
						WriteU8(sb1 + 0x18u + 0x09u, 1u);
						ClearNonMiiCssSlotCustomMoveFields(sb1, wantKind, pairedFid);
					}
				}
			}

			// Push real P1 display name onto 1v1 CSS nameplate (textIdx 11) and hide unused P2 prompt/nameplate when idle.
			uint32_t panelDoc = 0u;
			uint32_t panelObj0 = 0u;
			uint32_t panelObj1 = 0u;
			uint32_t nothingWidget1 = 0u;
			bool needMcForce = false;
			{
				std::lock_guard lk(g_mtx);
				panelDoc = g_panelLumenDoc;
				panelObj0 = g_panelNametagObj[0];
				panelObj1 = g_panelNametagObj[1];
				nothingWidget1 = g_panelNothingCtrWidgets[1];
				needMcForce = !g_panelP1McForced;
			}
			if (cssF >= 1u && g_hasLumenMcSetVisible)
			{
				std::string line2Copy;
				{
					std::lock_guard lk(g_mtx);
					line2Copy = g_cssHeaderLine2;
				}
				ApplyNativeBtn08Repurpose(ctx, ResolveBtn08WidgetFromCssScene(cssThis), line2Copy);
			}
			bool isTwosLive = false;
			int lastTeamNonRoom = -1;
			{
				std::lock_guard lk(g_mtx);
				isTwosLive = g_inTwosPartyMode || (g_activeSearchMode == BrawlOnlineCore::SearchMode::Twos);
				lastTeamNonRoom = g_cssLastTeamModeApplied;
			}
			if (isTwosLive)
			{
				// Strictly enforce Red (0) vs Blue (1) on 2v2 Unranked queue (zero Green team!).
				WriteU8(kVaCssSelectionBlock + 0u * kCssSlotStride + 0x18u + 0x05u, 0u);
				WriteU8(kVaCssSelectionBlock + 1u * kCssSlotStride + 0x18u + 0x05u, 1u);
			}
			else if (lastTeamNonRoom == 1)
			{
				WriteU8(kVaCssSelectionBlock + 0u * kCssSlotStride + 0x18u + 0x05u, 0u);
				WriteU8(kVaCssSelectionBlock + 1u * kCssSlotStride + 0x18u + 0x05u, 0u);
			}
			const RoomRulesConfig effRules = Effective1v1Rules();
			const uint8_t effHandicapMode = GetActiveOnlineHandicapPolicy().handicapMode;
			const uint64_t curNonRoomRulesSig = ComputeNonRoomCssRulesSyncSig(
				isTwosLive,
				effRules.style,
				effRules.stocks,
				effRules.timeMinutes,
				effRules.damageRatio,
				effRules.teamAttack,
				effRules.pauseNormal,
				effHandicapMode);
			uint64_t lastNonRoomRulesSig = 0u;
			{
				std::lock_guard lk(g_mtx);
				lastNonRoomRulesSig = g_cssLastRulesSyncSig;
			}
			const bool nonRoomRulesDirty = g_cssNativeRulesDirty.exchange(false, std::memory_order_acq_rel);
			if (ShouldRefreshNonRoomCssRules(
			        cssF, isTwosLive, lastTeamNonRoom, curNonRoomRulesSig, lastNonRoomRulesSig, nonRoomRulesDirty))
			{
				ApplyOnlineCssRulesAndAutoJoin(false);
				SyncNativeRules(ctx, isTwosLive, effRules);
				RefreshBtn02EmblemNative(ctx, cssThis);
				SyncCssHeaderRuleControls(ctx, cssThis, false, false);
				std::lock_guard lk(g_mtx);
				g_cssLastTeamModeApplied = isTwosLive ? 1 : 0;
				g_cssLastRulesSyncSig = curNonRoomRulesSig;
				g_cssCoinPosSync.ResetAll();
			}
			if (cssF >= 1u)
			{
				const bool settleCheckpoint = IsCssIntroSettleCheckpoint(cssF);
				RetryUnsyncedPlacedCoinsOnCssFrame(ctx, localSlotIdx, coinHeld, settleCheckpoint, settleCheckpoint);
			}
			if (cssF >= 1u && g_hasLumenMcSetVisible)
			{
				const bool hideP2 = ShouldHidePanelPrompt(1, false);
				const int8_t hideP2Val = hideP2 ? 1 : 0;
				int8_t prevHideP2 = -1;
				{
					std::lock_guard lk(g_mtx);
					prevHideP2 = g_cssLast1v1HideP2;
				}
				if (IsCssIntroSettleCheckpoint(cssF) || hideP2Val != prevHideP2)
				{
					const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
					if (hideP2)
					{
						if (nothingWidget1 >= 0x10000000u)
							HidePanelNothingCtrNative(ctx, nothingWidget1);
						if (panelObj1 >= 0x10000000u)
						{
							if (memory_isAddressRangeAccessible(panelObj1 + 0x34u, 8u))
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj1 + 0x34u, 0u);
							const uint32_t vaNothingTmp = VaNothingTmpScratch();
							if (g_hasLumenMcCopyHandle && g_hasLumenMcReleaseHandle &&
							    memory_isAddressRangeAccessible(panelObj1 + 0x24u, 8u) &&
							    vaNothingTmp != 0u && memory_isAddressRangeAccessible(vaNothingTmp, 8u))
							{
								std::memset(memory_getPointerFromVirtualOffset(vaNothingTmp), 0, 8u);
								PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, vaNothingTmp, panelObj1 + 0x24u);
								if (ReadBE32(vaNothingTmp) != 0u)
									PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, vaNothingTmp, 0u);
								PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, vaNothingTmp, 2u);
							}
						}
					}
					else
					{
						const uint32_t vaNothingTmp = VaNothingTmpScratch();
						if (panelObj1 >= 0x10000000u && g_hasLumenMcCopyHandle && g_hasLumenMcReleaseHandle &&
						    memory_isAddressRangeAccessible(panelObj1 + 0x24u, 8u) &&
						    vaNothingTmp != 0u && memory_isAddressRangeAccessible(vaNothingTmp, 8u))
						{
							std::memset(memory_getPointerFromVirtualOffset(vaNothingTmp), 0, 8u);
							PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, vaNothingTmp, panelObj1 + 0x24u);
							if (ReadBE32(vaNothingTmp) != 0u)
								PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, vaNothingTmp, 1u);
							PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, vaNothingTmp, 2u);
						}
					}
					ctx.gpr[3] = sr3;
					ctx.gpr[4] = sr4;
					ctx.gpr[5] = sr5;
					ctx.gpr[6] = sr6;
					{
						std::lock_guard lk(g_mtx);
						g_cssLast1v1HideP2 = hideP2Val;
					}
				}
			}
			// 0.3.21 CSS Win Stars for 1v1 Unranked / Direct / Ranked: drive native win_mc per panel
			// with current pairing games won (Panel 0 = local player, Panel 1 = opponent; 0 when unpaired).
			if (cssF >= 1u && g_hasLumenMcSetVisible)
			{
				std::array<uint32_t, 4> winWidgets{};
				std::array<uint16_t, 4> lastWins{};
				uint8_t prevWinMask = 0xFFu;
				bool pairedOrSetActive = false;
				int localMatchSlot = 0;
				uint16_t sw0 = 0u;
				uint16_t sw1 = 0u;
				{
					std::lock_guard lk(g_mtx);
					winWidgets = g_panelWinWidgets;
					lastWins = g_panelLastWins;
					prevWinMask = g_cssLastPanelWinVisMask;
					const bool pendingTrans1v1 =
						(ResolveCssPendingTransitionDisplay(
							g_pendingReenterStageSelectAfterCss,
							g_pendingBo3NextGame,
							g_postStrikeCharPick.active,
							g_pairedRematchState == PairedRematchState::PendingCssEntry ||
								g_pairedRematchState == PairedRematchState::StayAfterGameEnd) != CssBo3TransitionDisplay::None);
					pairedOrSetActive = pairedNow || cpActiveNow || g_pairedCssPeerActive ||
					                    g_directPeerConnected || pendingTrans1v1;
					if (g_charPickActive)
						localMatchSlot = std::clamp(g_charPickHandover.localSlot, 0, 1);
					else if (g_postStrikeCharPick.active)
						localMatchSlot = std::clamp(g_postStrikeCharPick.handover.localSlot, 0, 1);
					else if (g_hasActiveHandover)
						localMatchSlot = std::clamp(g_activeHandover.localSlot, 0, 1);
					sw0 = g_setWins[0];
					sw1 = g_setWins[1];
				}
				std::array<uint16_t, 2> panelWins{};
				Compute1v1CssWinStars(pairedOrSetActive, localMatchSlot, sw0, sw1, panelWins[0], panelWins[1]);
				uint8_t curWinMask = 0u;
				if (panelWins[0] > 0u) curWinMask |= 0x01u;
				if (panelWins[1] > 0u) curWinMask |= 0x02u;
				const bool anyWinChanged = (panelWins[0] != lastWins[0]) || (panelWins[1] != lastWins[1]);
				const bool winSettlePass = IsCssIntroSettleCheckpoint(cssF);
				if (winSettlePass || curWinMask != prevWinMask || anyWinChanged)
				{
					const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
					bool allReady = true;
					for (int s = 0; s < 2; ++s)
					{
						const uint32_t winWidget = ResolvePanelWinWidgetForSlot(winWidgets, s);
						if (winWidget < 0x10000000u)
						{
							allReady = false;
							continue;
						}
						if (winSettlePass || curWinMask != prevWinMask || panelWins[s] != lastWins[s])
							SyncCssPanelWinStarsSlotNative(ctx, winWidget, s, panelWins[s], lastWins[s], winSettlePass);
					}
					ctx.gpr[3] = sr3;
					ctx.gpr[4] = sr4;
					ctx.gpr[5] = sr5;
					ctx.gpr[6] = sr6;
					if (allReady)
					{
						std::lock_guard lk(g_mtx);
						g_cssLastPanelWinVisMask = curWinMask;
					}
				}
			}
			if (cssF >= 1u && panelDoc >= 0x10000000u && memory_isAddressRangeAccessible(panelDoc, 16))
			{
				const bool panelSettleFrame = IsCssIntroSettleCheckpoint(cssF);
				std::string wantP1 = BuildNonRoomPanelDisplayName(0);
				std::string wantP2 = "1v1 Opponent";
				const bool rankedBlindCss = IsRankedOpponentNameMasked();
				{
					std::lock_guard lk(g_mtx);
					const CssBo3TransitionDisplay pendingTransP2 = ResolveCssPendingTransitionDisplay(
						g_pendingReenterStageSelectAfterCss,
						g_pendingBo3NextGame,
						g_postStrikeCharPick.active,
						g_pairedRematchState == PairedRematchState::PendingCssEntry ||
							g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
					if (g_pairedRematchState == PairedRematchState::ActiveOnCss && !g_pairedOpponentName.empty())
						wantP2 = g_pairedOpponentName;
					else if (g_charPickActive && (!g_charPickPeerName.empty() || (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked && rankedBlindCss)))
					{
						const bool cpRanked = (g_charPickHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
						wantP2 = ResolveMaskedRankedPeerName(cpRanked, rankedBlindCss, g_charPickPeerName, "Opponent");
					}
					else if (pendingTransP2 != CssBo3TransitionDisplay::None)
					{
						const bool transRanked = (g_activeSearchMode == BrawlOnlineCore::SearchMode::Ranked) ||
							(g_postStrikeCharPick.active && g_postStrikeCharPick.handover.mode == BrawlOnlineCore::SearchMode::Ranked);
						const std::string& rawOpp = !g_pairedOpponentName.empty() ? g_pairedOpponentName
							: (!g_rankedOpponentName.empty() ? g_rankedOpponentName : g_charPickPeerName);
						wantP2 = ResolveMaskedRankedPeerName(transRanked, rankedBlindCss, rawOpp, "Opponent");
					}
					else if (g_onlineCssLock)
						wantP2 = "Searching...";
					else if (g_inTwosPartyMode)
						wantP2 = "A: Enter Code";
					else if (g_activeSearchMode == BrawlOnlineCore::SearchMode::Twos)
						wantP2 = "2v2 Queue";
					else if (g_directPeerConnected && !g_directOpponentName.empty())
						wantP2 = g_directOpponentName;
					else if (g_activeSearchMode == BrawlOnlineCore::SearchMode::Direct)
						wantP2 = !g_activeConnectCode.empty() ? g_activeConnectCode : "Direct 1v1";
				}
				bool changed0 = false;
				bool changed1 = false;
				{
					std::lock_guard lk(g_mtx);
					if (g_panelTexts[0] != wantP1 || panelSettleFrame)
					{
						g_panelTexts[0] = wantP1;
						changed0 = true;
					}
					if (g_panelTexts[1] != wantP2 || panelSettleFrame)
					{
						g_panelTexts[1] = wantP2;
						changed1 = true;
					}
				}
				if (changed0)
				{
					const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + 0u, wantP1);
					if (poolVa != 0u)
					{
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						const uint32_t savedR5 = ctx.gpr[5];
						g_inPanelTextWrite = true;
						PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, panelDoc, 11u, poolVa);
						g_inPanelTextWrite = false;
						if (g_hasLumenMcSetVisible && panelObj0 >= 0x10000000u &&
						    memory_isAddressRangeAccessible(panelObj0 + 0x34u, 8))
						{
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj0 + 0x34u, 1u);
							std::lock_guard lk(g_mtx);
							g_panelP1McForced = true;
						}
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
						ctx.gpr[5] = savedR5;
					}
				}
				else if (needMcForce && g_hasLumenMcSetVisible && panelObj0 >= 0x10000000u &&
				         memory_isAddressRangeAccessible(panelObj0 + 0x34u, 8))
				{
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj0 + 0x34u, 1u);
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					std::lock_guard lk(g_mtx);
					g_panelP1McForced = true;
				}
				if (changed1)
				{
					const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + 1u, wantP2);
					if (poolVa != 0u)
					{
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						const uint32_t savedR5 = ctx.gpr[5];
						g_inPanelTextWrite = true;
						PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, panelDoc, 12u, poolVa);
						g_inPanelTextWrite = false;
						if (g_hasLumenMcSetVisible && panelObj1 >= 0x10000000u &&
						    memory_isAddressRangeAccessible(panelObj1 + 0x34u, 8))
						{
							PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, panelObj1 + 0x34u, 1u);
						}
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
						ctx.gpr[5] = savedR5;
					}
				}
			}
		}

		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	bool ReadLocalCssPick(uint8_t& fighterIdOut, uint8_t& costumeIdOut)
	{
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
		}
		int localSlot = 0;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			localSlot = ResolveLocalCssCursorIdx(true, rm.localSlot);
			if (localSlot < 0)
				return false;
		}
		const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
		if (!memory_isAddressRangeAccessible(sb, kCssSlotStride))
			return false;
		// Prefer live CSS selection (+0x18+0x02 / +0x18+0x04); fall back to decided (+0x18+0x07 / +0x18+0x08).
		const uint8_t kind = ReadU8(sb + 0x18u + 0x06u);
		if (kind == 1u)
			return false;
		uint8_t fid = ReadU8(sb + 0x18u + 0x02u);
		uint8_t cid = ReadU8(sb + 0x18u + 0x04u);
		if (fid == 0xFFu)
		{
			fid = ReadU8(sb + 0x18u + 0x07u);
			cid = ReadU8(sb + 0x18u + 0x08u);
		}
		if (fid == 0xFFu)
			return false;
		fighterIdOut = fid;
		costumeIdOut = cid;
		return true;
	}

	bool EnqueueCssMiiSpecialsUiEvent(CssMiiSpecialsUiEventKind kind, uint8_t rowIdx, int delta) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		// Invoked from the Latte GPU render thread: enqueue only under g_mtx (zero guest RAM
		// reads/writes and zero blocking disk I/O); drained on the 60 Hz PPC CSS thread.
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (kind == CssMiiSpecialsUiEventKind::CycleRow && (rowIdx >= 4u || delta == 0))
			return false;
		if (kind == CssMiiSpecialsUiEventKind::SelectRow && rowIdx >= 12u)
			return false;
		if (Rollback::IsSessionRunning() || Rollback::IsResimulating())
			return false;
		if (g_bootJoinCurtainActive.load(std::memory_order_acquire) ||
		    g_quickChatOpen.load(std::memory_order_acquire) ||
		    g_inPracticeQueue.load(std::memory_order_acquire) ||
		    g_inOnlineStageStrike.load(std::memory_order_acquire) ||
		    g_nativePopupOpen.load(std::memory_order_acquire))
		{
			return false;
		}
		const bool isModdedGame = IsActiveSmash4GameModded();
		const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		const bool inRuleFlow = g_inNativeRuleFlow.load(std::memory_order_acquire);
		const bool inMelee = g_inMeleeScene.load(std::memory_order_acquire);
		std::lock_guard lk(g_mtx);
		const bool onOnlineCss = !inRuleFlow &&
			CanRouteOnlineCssInput(curPhase, g_onlineCssSession, g_onCssLive, inMelee);
		const bool cssSceneVisible = g_onlineCssSession && g_onCssLive && !inRuleFlow && !inMelee;
		const bool locked = g_onlineCssLock || (MatchLifecyclePhaseToState(curPhase) == State::Searching) ||
			g_roomLocalReady || g_pairedCssLocalReady || g_charPickMyLocked;
		const bool roomAllFighterOk = g_inRoomSessionMode &&
			smash4_online::CssFighterLoadoutOverride::is_editor_visible(
				true, g_roomRules.customFighters, g_roomRules.casual, g_localLiveFighterId, isModdedGame);
		if (!onOnlineCss || !cssSceneVisible || locked || !g_localCoinPlaced ||
		    (!IsMiiUiFighter(g_localLiveFighterId) && !roomAllFighterOk) ||
		    g_codePrompt != CodePromptKind::None ||
		    g_roomBarFocused)
		{
			return false;
		}
		if (g_pendingCssMiiSpecialsEvents.size() >= kMaxPendingCssMiiSpecialsEvents)
			return false;
		const int8_t clampedDelta = (delta > 0) ? int8_t{ +1 } : ((delta < 0) ? int8_t{ -1 } : int8_t{ 0 });
		g_pendingCssMiiSpecialsEvents.push_back(
			PendingCssMiiSpecialsUiEvent{ kind, rowIdx, clampedDelta });
		SyncCssMiiSpecialsActiveFlagLocked();
		return true;
#else
		(void)kind;
		(void)rowIdx;
		(void)delta;
		return false;
#endif
	}

	bool HandleCssMiiSpecialsClick(uint8_t slotIdx, int delta) noexcept
	{
		return EnqueueCssMiiSpecialsUiEvent(CssMiiSpecialsUiEventKind::CycleRow, slotIdx, delta);
	}

	bool EnqueueOfflineCssMiiSpecialsUiEvent(int slotIdx, CssMiiSpecialsUiEventKind kind, uint8_t rowIdx, int delta) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= kMaxOfflineMiiSpecialsSlots)
			return false;
		if (kind == CssMiiSpecialsUiEventKind::CycleRow && (rowIdx >= 4u || delta == 0))
			return false;
		if (kind == CssMiiSpecialsUiEventKind::SelectRow && rowIdx >= 4u)
			return false;
		if (Rollback::IsSessionRunning() || Rollback::IsResimulating() ||
		    Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled())
		{
			return false;
		}
		if (!g_offlineCssMiiActive.load(std::memory_order_acquire))
			return false;
		const bool inMelee = g_inMeleeScene.load(std::memory_order_acquire);
		const bool inRuleFlow = g_inNativeRuleFlow.load(std::memory_order_acquire);
		const bool nativePopup = g_nativePopupOpen.load(std::memory_order_acquire);
		std::lock_guard lk(g_mtx);
		auto& sl = g_offlineCssMiiSlots[static_cast<size_t>(slotIdx)];
		if (!CanProcessOfflineCssMiiSpecialsInput(
		        g_offlineCssSceneKind, slotIdx, g_onlineCssSession, inMelee, inRuleFlow,
		        nativePopup, g_codePrompt, sl.liveSlotKind, sl.coinPlaced, sl.liveFighterId,
		        sl.subDialogOpen, false, false))
		{
			return false;
		}
		if (sl.pendingEvents.size() >= kMaxPendingCssMiiSpecialsEvents)
			return false;
		const int8_t clampedDelta = (delta > 0) ? int8_t{ +1 } : ((delta < 0) ? int8_t{ -1 } : int8_t{ 0 });
		sl.pendingEvents.push_back(
			PendingCssMiiSpecialsUiEvent{ kind, static_cast<uint8_t>(rowIdx & 3u), clampedDelta });
		return true;
#else
		(void)slotIdx;
		(void)kind;
		(void)rowIdx;
		(void)delta;
		return false;
#endif
	}

} // namespace Smash4Online
