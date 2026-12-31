#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/TerminateDiagnostics.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

namespace Smash4Online::Detail
{
	void PlayUiSfxPitched(PoyoBridge::GuestHookContext& ctx, uint32_t seCode, int32_t pitchCents) noexcept
	{
		if (!g_hasUiSfxPlay || !g_hasUiSfxRelease)
			return;
		const uint32_t sfxHandleVa = VaSfxHandleScratch();
		constexpr uint32_t kSoundHandleBytes = 0x30u; // Retail SoundHandle size (48 B)
		if (!memory_isAddressRangeAccessible(kVaUiSfxGlobalPtr, 4) ||
		    sfxHandleVa == 0u || !memory_isAddressRangeAccessible(sfxHandleVa, kSoundHandleBytes))
			return;
		const uint32_t mgr = ReadBE32(kVaUiSfxGlobalPtr);
		if (mgr < 0x10000000u)
			return;
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		const double savedF1 = PoyoBridge::ReadGuestFprPs0(ctx, 1u);
		std::memset(memory_getPointerFromVirtualOffset(sfxHandleVa), 0, kSoundHandleBytes);
		PoyoBridge::CallGuest(ctx, kVaUiSfxPlay, mgr, sfxHandleVa, seCode);
		if (pitchCents != 0 && g_hasUiSfxSetPitch)
		{
			const uint32_t gprArgs[1] = { sfxHandleVa };
			const double fprArgs[1] = { static_cast<double>(std::clamp<int32_t>(pitchCents, -9000, 9000)) };
			(void)PoyoBridge::CallGuestFull(ctx, kVaUiSfxSetPitch, gprArgs, 1u, fprArgs, 1u);
		}
		PoyoBridge::CallGuest(ctx, kVaUiSfxRelease, sfxHandleVa, 2u);
		PoyoBridge::WriteGuestFprPs0(ctx, 1u, savedF1);
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
	}

	void PlayUiSfx(PoyoBridge::GuestHookContext& ctx, uint32_t seCode) noexcept
	{
		PlayUiSfxPitched(ctx, seCode, 0);
	}


	void WriteRawUtf16Be(uint32_t dstVa, std::string_view utf8, size_t maxChars) noexcept
	{
		if (!memory_isAddressRangeAccessible(dstVa, static_cast<uint32_t>((maxChars + 1u) * 2u)))
			return;
		uint8_t* dst = memory_getPointerFromVirtualOffset(dstVa);
		size_t outIdx = 0;
		for (size_t i = 0; i < utf8.size() && outIdx < maxChars; )
		{
			uint32_t cp = static_cast<unsigned char>(utf8[i]);
			if (cp < 0x80u)
			{
				++i;
			}
			else if ((cp & 0xE0u) == 0xC0u && i + 1 < utf8.size())
			{
				cp = ((cp & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
				i += 2;
			}
			else if ((cp & 0xF0u) == 0xE0u && i + 2 < utf8.size())
			{
				cp = ((cp & 0x0Fu) << 12) |
				     ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
				     (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
				i += 3;
			}
			else
			{
				cp = '?';
				++i;
			}
			dst[outIdx * 2u] = static_cast<uint8_t>((cp >> 8) & 0xFFu);
			dst[outIdx * 2u + 1u] = static_cast<uint8_t>(cp & 0xFFu);
			++outIdx;
		}
		dst[outIdx * 2u] = 0u;
		dst[outIdx * 2u + 1u] = 0u;
	}

	// Prepare 92-byte payload for CSS::commitSlotEntry (0x0290ADA4).
	// Selection entries stay 1:1 with visual panels (entry[slot].field9 = slot = roomSlot 0..3).
	// entry92[3] (sb + 0x1B) is holderSlot: 0xFF = placed on grid / empty / remote; slotIdx = held by cursors[slotIdx].
	// CursorManager (0x0289FF88) maps holderSlot -> cursors[sub_02909BB4(holderSlot)], so holderSlot=slotIdx puts
	// coin[slotIdx] directly into cursors[slotIdx]'s hand (P1..P4)!
	void PrepareSlotEntry92(uint8_t* dst, int slotIdx, bool isLocalHeldEmpty, uint8_t kind, uint8_t fid, uint8_t cid, uint8_t team, uint32_t miiSlot, int customSourceSlot) noexcept
	{
		uint8_t preservedHandicap = 0u;
		if (kind == 2u && slotIdx >= 0 && slotIdx < 8)
		{
			const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
			if (hcPol.handicapMode == 2u && hcPol.maxHandicapPct > 0u)
			{
				const uint32_t hcVa = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride + 0x18u;
				if (memory_isAddressRangeAccessible(hcVa, 1u))
					preservedHandicap = ClampHandicapIdxForPolicy(ReadU8(hcVa), hcPol);
			}
		}
		bool roomCustomFightersOn = false;
		{
			std::lock_guard lk(g_mtx);
			roomCustomFightersOn = ResolveEffectiveRoomCustomFighters(g_inRoomSessionMode, g_roomRules.customFighters);
		}
		NonMiiCustomMoveFields preservedCustomMoves{};
		const int srcCustomSlot = (customSourceSlot >= 0 && customSourceSlot < 8) ? customSourceSlot : slotIdx;
		if (roomCustomFightersOn && kind == 2u && fid != 0xFFu && !(fid >= 1u && fid <= 3u) &&
		    srcCustomSlot >= 0 && srcCustomSlot < 8)
		{
			const uint32_t srcEntryVa = kVaCssSelectionBlock + static_cast<uint32_t>(srcCustomSlot) * kCssSlotStride + 0x18u;
			if (memory_isAddressRangeAccessible(srcEntryVa, 0x44u))
			{
				preservedCustomMoves = ExtractPreservedNonMiiCustomMoveFieldsFromEntry92(
					memory_getPointerFromVirtualOffset(srcEntryVa), true, kind, fid);
			}
		}
		InitSlotEntry92Base(dst, slotIdx, isLocalHeldEmpty, kind, fid, cid, team, preservedHandicap, &preservedCustomMoves);
		if (kind != 1u && fid >= 1u && fid <= 3u)
		{
#if defined(ENABLE_4GLORY_PLUGIN)
			uint32_t liveMiiSlot = ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
			if (slotIdx >= 0 && slotIdx < 8)
			{
				const uint32_t liveSlotVa = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride + 0x18u + 0x40u;
				if (memory_isAddressRangeAccessible(liveSlotVa, 4u))
					liveMiiSlot = ReadBE32(liveSlotVa);
			}
			int localMiiCssSlot = 0;
			smash4_online::CssMiiSpecialsOverride localMiiSpecOv{};
			{
				std::lock_guard lk(g_mtx);
				if (g_inRoomSessionMode && g_lastRoomLocalSlot >= 0 && g_lastRoomLocalSlot < 4)
					localMiiCssSlot = g_lastRoomLocalSlot;
				localMiiSpecOv = g_cssMiiSpecialsOverride;
			}
			const smash4_online::CssMiiSpecialsOverride* miiSpecPtr =
				(slotIdx == localMiiCssSlot && localMiiSpecOv.active) ? &localMiiSpecOv : nullptr;
			(void)ForGloryOnline::Extensions::PopulateEntry92MiiFieldsFromSystemData(
				dst,
				static_cast<uint32_t>(std::max(slotIdx, 0)),
				fid,
				miiSlot,
				liveMiiSlot,
				GetActiveOnlineCustomMiiSize(),
				/*injectGuestMiiManager=*/true,
				miiSpecPtr);
#else
			const uint32_t resolvedMii = (miiSlot < 99u) ? miiSlot : static_cast<uint32_t>(fid - 1u);
			const uint32_t slotId = (slotIdx >= 0 && slotIdx < 4) ? static_cast<uint32_t>(slotIdx) : 0xFFu;
			dst[0x3Cu] = static_cast<uint8_t>((slotId >> 24) & 0xFFu);
			dst[0x3Du] = static_cast<uint8_t>((slotId >> 16) & 0xFFu);
			dst[0x3Eu] = static_cast<uint8_t>((slotId >> 8) & 0xFFu);
			dst[0x3Fu] = static_cast<uint8_t>(slotId & 0xFFu);
			dst[0x40u] = static_cast<uint8_t>((resolvedMii >> 24) & 0xFFu);
			dst[0x41u] = static_cast<uint8_t>((resolvedMii >> 16) & 0xFFu);
			dst[0x42u] = static_cast<uint8_t>((resolvedMii >> 8) & 0xFFu);
			dst[0x43u] = static_cast<uint8_t>(resolvedMii & 0xFFu);
#endif
		}
		else if (!preservedCustomMoves.active)
		{
			// Retail cross_f.rpx (0x028BA340..0x028BA3D4) renders the grey O custom-moves ring
			// ("equip_mc") if *(int32_t*)(entry92 + 0x40) != -1 OR (customMovesFlag != 0 &&
			// *(int32_t*)(entry92 + 0x38) != 0x40). Clear all 3 fields for non-Mii / Empty slots
			// unless Room Custom Fighters is enabled and preserving live custom moves (#393).
			ClearNonMiiCssSelectionCustomMoveFields(dst, kind, fid);
		}
		// Preserve/repopulate entry92[0x44..0x59] (22B UTF-16BE nametag = LocalCssBlock[slot]+0x5C)
		// strictly for the active local human slot so CSS::commitSlotEntry (0x0290ADA4) never wipes
		// the local player's nametag and never leaves duplicate tags on non-local slots (#45 RC 2B).
		if (kind == 2u && slotIdx >= 0 && slotIdx < 8)
		{
			int localCssSlot = 0;
			bool testOverride = false;
			uint8_t remTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
			std::string remTag;
			{
				std::lock_guard lk(g_mtx);
				if (g_inRoomSessionMode && g_lastRoomLocalSlot >= 0 && g_lastRoomLocalSlot < 4)
					localCssSlot = g_lastRoomLocalSlot;
				testOverride = g_testKeyConfigOverride;
				remTagIdx = g_rememberedNameTagIdx;
				remTag = g_rememberedNameTag;
			}
			if (slotIdx == localCssSlot)
			{
				if (!testOverride && remTagIdx < ForGloryOnline::Hygiene::kNoNameTagIdx && !remTag.empty())
				{
					WriteUtf16BeNameTagToEntry92(dst, remTag);
				}
				else
				{
					const uint32_t tagVa = kVaCssSelectionBlock + static_cast<uint32_t>(slotIdx) * kCssSlotStride + 0x5Cu;
					if (memory_isAddressRangeAccessible(tagVa, 22u))
						std::memcpy(dst + 0x44u, memory_getPointerFromVirtualOffset(tagVa), 22u);
				}
			}
		}
	}

	void ClearNonMiiCssSlotCustomMoveFields(uint32_t sb, uint8_t kind, uint8_t fid,
	                                        bool customFightersEnabled) noexcept
	{
		if (!ShouldClearNonMiiCssSlotCustomMoves(kind, fid, customFightersEnabled))
			return;
		if (IsGuestWritable(sb + 0x18u + 0x38u, 12u))
		{
			WriteBE32(sb + 0x18u + 0x38u, 0x00000040u);
			WriteBE32(sb + 0x18u + 0x3Cu, 0xFFFFFFFFu);
			WriteBE32(sb + 0x18u + 0x40u, 0xFFFFFFFFu);
		}
	}


	void QueueNativePopup(uint32_t kind, const std::string& bodyUtf8, uint32_t focusBtn, NativePopupPurpose purpose)
	{
		std::string sceneSnap;
		{
			std::lock_guard lk(g_mtx);
			g_pendingNativePopup = { true, kind, focusBtn, bodyUtf8, purpose };
			sceneSnap = g_currentScene;
		}
		if (purpose == NativePopupPurpose::OnlineMenuNotice)
		{
			const std::string fields =
				std::string("{\"action\":\"blocked_popup\",\"notice\":") +
				ForGloryOnline::Hygiene::JsonEscapeString(bodyUtf8) + "}";
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
				"menu_click",
				Rollback::GetBootSwapCount(),
				sceneSnap,
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode(),
				StateToString(g_state.load(std::memory_order_acquire)),
				fields);
		}
	}

	void DrainAndPollNativePopup(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		if (!g_hasNativePopup || !memory_isAddressRangeAccessible(kVaPopupManagerPtr, 4u))
			return;
		const uint32_t mgr = ReadBE32(kVaPopupManagerPtr);
		if (mgr < 0x10000000u || !memory_isAddressRangeAccessible(mgr, 0xAE4u))
			return;

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		const uint32_t savedR6 = ctx.gpr[6];

		if (g_pendingCloseNativePopup.exchange(false, std::memory_order_acq_rel))
		{
			if (g_nativePopupOpen.exchange(false, std::memory_order_acq_rel))
			{
				PoyoBridge::CallGuest(ctx, kVaPopupManagerClose, mgr);
				NativePopupPurpose prevPurpose = NativePopupPurpose::None;
				{
					std::lock_guard lk(g_mtx);
					prevPurpose = g_activeNativePopupPurpose;
					g_activeNativePopupPurpose = NativePopupPurpose::None;
					if (prevPurpose == NativePopupPurpose::OnlineMenuNotice)
						g_onlineMenuBlockedNotice = false;
				}
				if (prevPurpose == NativePopupPurpose::RankedPingCheck)
				{
					ClearMsbtOverride("MmenPopup_button_1");
					ClearMsbtOverride("MmenPopup_button_2");
				}
				else
				{
					// Always clear popup button label overrides on popup close so offline Yes/No
					// popups can never inherit stale "Play"/"Cancel" strings.
					ClearMsbtOverride("MmenPopup_button_1");
					ClearMsbtOverride("MmenPopup_button_2");
				}
			}
		}

		if (g_nativePopupOpen.load(std::memory_order_acquire))
		{
			const uint32_t res = PoyoBridge::CallGuest(ctx, kVaPopupManagerGetResult, mgr);
			if (res == 4u)
			{
				std::lock_guard lk(g_mtx);
				if (g_activeNativePopupPurpose == NativePopupPurpose::OnlineMenuNotice)
				{
					g_onlineMenuBlockedNotice = true;
					g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				}
			}
			else
			{
				g_nativePopupOpen.store(false, std::memory_order_release);
				g_nativePopupDrainRelease.store(true, std::memory_order_release);
				NativePopupPurpose purpose = NativePopupPurpose::None;
				{
					std::lock_guard lk(g_mtx);
					purpose = g_activeNativePopupPurpose;
					g_activeNativePopupPurpose = NativePopupPurpose::None;
					if (purpose == NativePopupPurpose::OnlineMenuNotice)
						g_onlineMenuBlockedNotice = false;
				}
				ClearMsbtOverride("MmenPopup_button_1");
				ClearMsbtOverride("MmenPopup_button_2");
				if (purpose == NativePopupPurpose::RankedPingCheck)
				{
					if (res == 0u)
						RespondRankedPingCheck(true);
					else
						RespondRankedPingCheck(false);
				}
				else if (purpose == NativePopupPurpose::ConnectOnlineConfirm)
				{
					const ConnectOnlinePopupOutcome outcome = ResolveConnectOnlinePopupOutcome(res);
					const bool openOnline = (outcome == ConnectOnlinePopupOutcome::OpenOnlineMenu);
					bool blockedByFollowup = false;
					if (openOnline)
					{
						EnsureBrawlOnlineCoreInit();
						blockedByFollowup =
							MaybePromptMaintenanceIfBlocked(/*allowRefresh=*/true) ||
							MaybePromptUpdateRequiredIfBlocked(/*allowRefresh=*/true);
						if (blockedByFollowup)
						{
							ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(false);
							g_onlineMenuTransitionState.ClearMainMenuOpenFlow();
							cemuLog_log(LogType::Force, "[Smash4OnlineUI] 'Connect to {}?' confirmed (res=0) -> blocked by native maintenance/update popup",
								BrandName());
						}
						else
						{
							ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
							g_onlineMenuTransitionState.openOnlineMenuFromMain.store(true, std::memory_order_release);
							cemuLog_log(LogType::Force, "[Smash4OnlineUI] 'Connect to {}?' confirmed (res=0) -> opening MenuViewWifiScene",
								BrandName());
						}
					}
					else
					{
						ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(false);
						g_onlineMenuTransitionState.ClearMainMenuOpenFlow();
						cemuLog_log(LogType::Force, "[Smash4OnlineUI] 'Connect to {}?' declined (res={}) -> staying on Main Menu",
							BrandName(), res);
					}
					if (ResolveConnectOnlineDismissFadeAction(openOnline, blockedByFollowup) ==
					    ConnectOnlineDismissFadeAction::FadeInFastToMainMenu)
					{
						StartRetailFadeInFastIfDark(ctx);
					}
				}
#if defined(ENABLE_4GLORY_PLUGIN)
				else if (purpose == NativePopupPurpose::UpdateRequiredConfirm)
				{
					std::string reqVer;
					{
						std::lock_guard lk(g_mtx);
						reqVer = g_pendingUpdateRequiredVersion;
						g_pendingUpdateRequiredVersion.clear();
					}
					if (res == 0u)
					{
						(void)ForGloryOnline::CoreBackend::TriggerUpdateAndRequestClose(reqVer);
					}
				}
				else if (purpose == NativePopupPurpose::UpdateRequiredNotice)
				{
					std::lock_guard lk(g_mtx);
					g_pendingUpdateRequiredVersion.clear();
				}
#endif
			}
		}

		bool hasReq = false;
		PendingNativePopup req{};
		{
			std::lock_guard lk(g_mtx);
			if (g_pendingNativePopup.valid)
			{
				hasReq = true;
				req = g_pendingNativePopup;
			}
		}
		const uint32_t popupParamVa = VaPopupParamScratch();
		if (hasReq && !g_nativePopupOpen.load(std::memory_order_acquire) &&
		    popupParamVa != 0u && memory_isAddressRangeAccessible(popupParamVa, 0xAD0u) &&
		    PoyoBridge::CallGuest(ctx, kVaPopupManagerIsBusy, mgr) == 0u)
		{
			{
				std::lock_guard lk(g_mtx);
				if (!g_pendingNativePopup.valid)
					hasReq = false;
				else
					g_pendingNativePopup.valid = false;
			}
			if (hasReq)
			{
				if (req.purpose == NativePopupPurpose::RankedPingCheck)
				{
					SetMsbtOverride("MmenPopup_button_2", "Play");
					SetMsbtOverride("MmenPopup_button_1", "Cancel");
				}
				else
				{
					// Restore authentic native button labels ("No" / "OK") for ConnectOnlineConfirm,
					// UpdateRequiredConfirm/Notice, and OnlineMenuNotice popups.
					ClearMsbtOverride("MmenPopup_button_1");
					ClearMsbtOverride("MmenPopup_button_2");
				}
				uint8_t* p = memory_getPointerFromVirtualOffset(popupParamVa);
				std::memset(p, 0, 0xAC4u);
				PoyoBridge::CallGuest(ctx, kVaPopupParamCtor, popupParamVa);
				WriteRawUtf16Be(popupParamVa + 0x430u, req.bodyUtf8, 510u);
				p[0x52] = 1u;
				// PopupManager::open (0x02880E10) reads initial focusBtn from mgr+0x28 = param+0x14
				// (do NOT overwrite param+0x1C..+0x24 which PopupParam::ctor initializes via 0x03360290).
				p[0x14] = static_cast<uint8_t>((req.focusBtn >> 24) & 0xFFu);
				p[0x15] = static_cast<uint8_t>((req.focusBtn >> 16) & 0xFFu);
				p[0x16] = static_cast<uint8_t>((req.focusBtn >> 8) & 0xFFu);
				p[0x17] = static_cast<uint8_t>(req.focusBtn & 0xFFu);
				p[0x50] = 1u; // TV screen (matches vanilla WifiViewTopScene 0x022BD294)
				p[0x51] = 0u;
				p[0x58] = 0u; // 0 = accept controller input (1 disables PopupManager pad loop at 0x0287FAFC!)
				p[0x59] = 0u;
				PoyoBridge::CallGuest(ctx, kVaPopupManagerOpen, mgr, req.kind, popupParamVa);
				PoyoBridge::CallGuest(ctx, kVaPopupManagerShow, mgr);
				static constexpr uint32_t kFixedStrOffsets[8] = {
					0xA30u, 0x394u, 0x30Cu, 0x284u, 0x1FCu, 0x174u, 0xECu, 0x64u
				};
				for (uint32_t off : kFixedStrOffsets)
					PoyoBridge::CallGuest(ctx, kVaFixedStrDtor, popupParamVa + off, 2u);
				{
					std::lock_guard lk(g_mtx);
					g_activeNativePopupPurpose = req.purpose;
					if (req.purpose == NativePopupPurpose::OnlineMenuNotice)
					{
						g_onlineMenuBlockedNotice = true;
						g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
					}
				}
				g_nativePopupOpen.store(true, std::memory_order_release);
			}
		}

		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
		ctx.gpr[6] = savedR6;
	}


	uint32_t WriteMsbtPoolUtf16Be(uint32_t slotIdx, std::string_view utf8) noexcept
	{
		if (slotIdx >= kMsbtPoolMaxSlots)
			return 0;
		const uint32_t poolBase = VaMsbtPoolBase();
		if (poolBase == 0u)
			return 0;
		const uint32_t dstVa = poolBase + slotIdx * kMsbtPoolSlotBytes;
		if (!memory_isAddressRangeAccessible(dstVa, kMsbtPoolSlotBytes))
			return 0;
		uint8_t* dst = memory_getPointerFromVirtualOffset(dstVa);
		const size_t maxChars = (kMsbtPoolSlotBytes / 2u) - 1u;
		size_t outIdx = 0;
		// Simple UTF-8 -> UTF-16BE decoder (handles ASCII + 2/3-byte BMP)
		for (size_t i = 0; i < utf8.size() && outIdx < maxChars; )
		{
			uint32_t cp = static_cast<unsigned char>(utf8[i]);
			if (cp < 0x80u)
			{
				++i;
			}
			else if ((cp & 0xE0u) == 0xC0u && i + 1 < utf8.size())
			{
				cp = ((cp & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
				i += 2;
			}
			else if ((cp & 0xF0u) == 0xE0u && i + 2 < utf8.size())
			{
				cp = ((cp & 0x0Fu) << 12) |
				     ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
				     (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
				i += 3;
			}
			else
			{
				cp = '?';
				++i;
			}
			dst[outIdx * 2]     = static_cast<uint8_t>((cp >> 8) & 0xFFu);
			dst[outIdx * 2 + 1] = static_cast<uint8_t>(cp & 0xFFu);
			++outIdx;
		}
		dst[outIdx * 2] = 0;
		dst[outIdx * 2 + 1] = 0;
		return dstVa;
	}

	uint32_t LookupMsbtOverrideGuestVa(uint32_t labelPtr) noexcept
	{
		if (labelPtr < 0x02000000u || !memory_isAddressRangeAccessible(labelPtr, 4))
			return 0;
		const char* raw = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(labelPtr));
		char buf[96]{};
		size_t len = 0;
		for (; len + 1 < sizeof(buf); ++len)
		{
			const char c = raw[len];
			if (c == '\0')
				break;
			if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F)
				return 0;
			buf[len] = c;
		}
		if (len == 0)
			return 0;
		std::string key(buf, len);
		std::lock_guard lk(g_msbtMtx);
		if (g_logMsbtLabels && g_loggedMsbtLabels.insert(key).second)
		{
			cemuLog_log(LogType::Force, "[Smash4Msbt] label='{}' (scene='{}')", key, g_currentScene);
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		// Fast-return before locking CoreBackend::g_mtx for non-Mmen* labels on the hot MSBT lookup path.
		if (IsForGloryMode() && len >= 4 && std::memcmp(buf, "Mmen", 4) == 0)
		{
			const uint32_t viewIdx = ForGloryOnline::Extensions::ResolveOnlineMenuViewIdx(
				g_activeMenuViewVtbl.load(std::memory_order_acquire),
				g_activeMenuViewId.load(std::memory_order_acquire));
			const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
			const auto acc = (BrawlOnlineCore::IsAvailable() && g_coreInited.load(std::memory_order_acquire))
				? BrawlOnlineCore::GetAccountInfo()
				: BrawlOnlineCore::AccountInfo{};
			if (auto fgText = ForGloryOnline::Extensions::ResolveOnlineMenuOverrideText(
				    key, viewIdx, acc.displayName, acc.connectCode, pol))
			{
				auto it = g_msbtOverrides.find(key);
				uint32_t slotIdx = 0u;
				if (it != g_msbtOverrides.end())
				{
					slotIdx = it->second.slotIdx;
					it->second.utf8 = *fgText;
				}
				else if (g_msbtNextSlot < kMsbtPoolMaxSlots)
				{
					slotIdx = g_msbtNextSlot++;
					g_msbtOverrides[key] = MsbtSlot{ slotIdx, *fgText };
				}
				else
				{
					return 0u;
				}
				return WriteMsbtPoolUtf16Be(slotIdx, *fgText);
			}
		}
#endif
		auto it = g_msbtOverrides.find(key);
		if (it == g_msbtOverrides.end())
			return 0;
		return WriteMsbtPoolUtf16Be(it->second.slotIdx, it->second.utf8);
	}

	void SeedDefaultBrawlOnlineMsbtOverrides()
	{
		const auto acc = BrawlOnlineCore::GetAccountInfo();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
			static constexpr const char* kOnlineMenuLabels[] = {
				"MmenMain_2h",
				"MmenPopup_159",
				"MmenPopup_37",
				"MmenWifi_0",
				"MmenWifi_1h",
				"MmenWifi_2h",
				"MmenWifi_3h",
				"MmenWifi_4h",
				"MmenWifi_5h",
				"MmenWifi_6h",
				"MmenWifi_7h",
				"MmenWifi_other_0",
				"MmenWifi_other_1",
				"MmenWifi_other_1h",
				"MmenWifi_other_2",
				"MmenWifi_other_2h",
				"MmenWifi_friend_3h",
				"MmenWifi_friend_4h",
			};
			for (const char* lbl : kOnlineMenuLabels)
			{
				if (auto text = ForGloryOnline::Extensions::ResolveOnlineMenuOverrideText(
					    lbl, smash4_online::guest_layout::kMenuViewWifiTop,
					    acc.displayName, acc.connectCode, pol))
				{
					SetMsbtOverride(lbl, *text);
				}
			}
			return;
		}
#endif
		const std::string brand = BrandName();
		const std::string idTag = acc.loggedIn && !acc.connectCode.empty()
			? (brand + " [" + acc.connectCode + "]")
			: (brand + " Rollback");
		// Main menu Online tile description (verified live: MmenMain_2h)
		SetMsbtOverride("MmenMain_2h", idTag + " - Unranked, Ranked, Direct & Rooms with rollback netcode.");
		SetMsbtOverride("MmenPopup_159", "Connect to " + brand + "?");
		SetMsbtOverride("MmenPopup_37", "Connecting to " + brand + "...");
		// Native MenuViewWifiScene overrides (verified live in online_ui7.log)
		SetMsbtOverride("MmenWifi_0", idTag);
		SetMsbtOverride("MmenWifi_1h", "Direct 1v1, Create Room, or Join Room (2-4P " + brand + " rollback).");
		SetMsbtOverride("MmenWifi_2h", "For Fun (Unranked 1v1) or For Glory (Ranked Bo3 + Stage Striking).");
		SetMsbtOverride("MmenWifi_3h", "Unavailable in " + brand + ".");
		SetMsbtOverride("MmenWifi_4", "Disabled");
		SetMsbtOverride("MmenWifi_5", "Disabled");
		SetMsbtOverride("MmenWifi_6", "Disabled");
		SetMsbtOverride("MmenWifi_7h", "Unavailable in " + brand + ".");
		// Native With Anyone (For Fun -> Unranked CSS directly; For Glory -> Ranked CSS directly)
		SetMsbtOverride("MmenWifi_other_0", "Matchmaking");
		SetMsbtOverride("MmenWifi_other_1h", "Go straight into Unranked 1v1 CSS with gameplay-only rollback (no Elo change).");
		SetMsbtOverride("MmenWifi_other_2h", "Go straight into Ranked 1v1 CSS (Bo3 sets, Stage Striking & Elo rating).");
	}


	void ArmSceneLoadSyncCompileWindow(const char* sceneName, size_t len) noexcept;

	void UpdateSceneNameFromGuestArg(uint32_t strPtr) noexcept
	{
		if (strPtr < 0x02000000u || !memory_isAddressRangeAccessible(strPtr, 4))
			return;
		const char* s = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(strPtr));
		char buf[96]{};
		size_t len = 0;
		for (; len + 1 < sizeof(buf); ++len)
		{
			const char c = s[len];
			if (c == '\0')
				break;
			if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F)
				return;
			buf[len] = c;
		}
		if (len < 4)
			return;
		ArmSceneLoadSyncCompileWindow(buf, len);
		ForGloryOnline::TerminateDiagnostics::UpdateScene(buf, len);
		g_currentSceneIsResult.store(
			IsResultSceneForOutputShader(std::string_view(buf, len)),
			std::memory_order_release);
		std::lock_guard lk(g_mtx);
		g_currentScene.assign(buf, len);
	}

	// ---- Guest Poyo hooks ----
	PoyoBridge::GuestHookAction HookReturnZero(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		ctx.gpr[3] = 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookReturnOne(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		ctx.gpr[3] = 1u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookReturnVoid(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookMsbtGetTextByLabel(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const bool onlineMode = ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode();
		const bool popupOpen = g_nativePopupOpen.load(std::memory_order_acquire);
		const int32_t viewId = g_activeMenuViewId.load(std::memory_order_acquire);
		const uint32_t viewVtbl = g_activeMenuViewVtbl.load(std::memory_order_acquire);
		const bool onlineMenuView = (viewId == 2) || (viewVtbl == 0x1010F20Cu) || (viewVtbl == 0x1010F05Cu);
		const bool onlineSss = g_inOnlineStageStrike.load(std::memory_order_acquire);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode() && (onlineMode || onlineSss) &&
		    ForGloryOnline::Extensions::TryHandleRankedSssMsbt(ctx))
			return PoyoBridge::GuestHookAction::Return;
#endif
		if (!onlineMode && !popupOpen && !onlineMenuView && !onlineSss)
			return PoyoBridge::GuestHookAction::RunOriginal;
		char labelBuf[96]{};
		size_t labelLen = 0u;
		if (ctx.gpr[4] >= 0x01000000u && memory_isAddressRangeAccessible(ctx.gpr[4], 1u))
		{
			for (; labelLen + 1u < sizeof(labelBuf); ++labelLen)
			{
				if (!memory_isAddressRangeAccessible(ctx.gpr[4] + static_cast<uint32_t>(labelLen), 1u))
					break;
				const char c = static_cast<char>(ReadU8(ctx.gpr[4] + static_cast<uint32_t>(labelLen)));
				if (c == '\0')
					break;
				labelBuf[labelLen] = c;
			}
		}
		if (!ForGloryOnline::Hygiene::ShouldApplyMsbtOverrideInContext(
		        onlineMode, popupOpen, onlineMenuView, onlineSss, std::string_view(labelBuf, labelLen)))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t overrideVa = LookupMsbtOverrideGuestVa(ctx.gpr[4]);
		if (overrideVa != 0)
		{
			ctx.gpr[3] = overrideVa;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookLumenSetTextUtf16BySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// leaf=true: NEVER call CallGuest here - substitute ctx.gpr[5] in place!
		// Intercept during onSetupLayout (g_cssSceneThis != 0) as well as live CSS so
		// stale match nametags never flash on Game 2+ CSS re-entry!
		if (g_inPanelTextWrite || !g_onlineCssSession)
			return PoyoBridge::GuestHookAction::RunOriginal;
		bool inRoom = false;
		uint32_t panelDoc = 0u;
		bool cssActive = false;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
			panelDoc = g_panelLumenDoc;
			cssActive = g_onCssLive || (g_cssSceneThis != 0u);
		}
		if (!cssActive || panelDoc == 0u || ctx.gpr[3] != panelDoc || ctx.gpr[4] < 11u || ctx.gpr[4] > 14u)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const int slot = static_cast<int>(ctx.gpr[4] - 11u);
		if (!inRoom && slot >= 2)
			return PoyoBridge::GuestHookAction::RunOriginal;
		std::string want;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			bool localReady = false;
			{
				std::lock_guard lk(g_mtx);
				localReady = g_roomLocalReady;
			}
			want = BuildPanelDisplayName(rm, slot, localReady);
		}
		else
		{
			want = BuildNonRoomPanelDisplayName(slot);
		}
		const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
		if (poolVa != 0u)
		{
			ctx.gpr[5] = poolVa;
			std::lock_guard lk(g_mtx);
			g_panelTexts[slot] = want;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookLumenSetTextByLabelFmtBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// leaf=false: safe to call 0x02895AB4 to override panel nameplate (textIdx 11..14)
		if (g_inPanelTextWrite || !g_onlineCssSession)
			return PoyoBridge::GuestHookAction::RunOriginal;
		bool inRoom = false;
		uint32_t panelDoc = 0u;
		bool cssActive = false;
		{
			std::lock_guard lk(g_mtx);
			inRoom = g_inRoomSessionMode;
			panelDoc = g_panelLumenDoc;
			cssActive = g_onCssLive || (g_cssSceneThis != 0u);
		}
		if (!cssActive || panelDoc == 0u || ctx.gpr[3] != panelDoc || ctx.gpr[4] < 11u || ctx.gpr[4] > 14u)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const int slot = static_cast<int>(ctx.gpr[4] - 11u);
		if (!inRoom && slot >= 2)
			return PoyoBridge::GuestHookAction::RunOriginal;
		std::string want;
		if (inRoom)
		{
			const auto rm = GetEffectiveRoomSnapshot();
			bool localReady = false;
			{
				std::lock_guard lk(g_mtx);
				localReady = g_roomLocalReady;
			}
			want = BuildPanelDisplayName(rm, slot, localReady);
		}
		else
		{
			want = BuildNonRoomPanelDisplayName(slot);
		}
		const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
		if (poolVa != 0u)
		{
			g_inPanelTextWrite = true;
			PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, ctx.gpr[3], ctx.gpr[4], poolVa);
			g_inPanelTextWrite = false;
			std::lock_guard lk(g_mtx);
			g_panelTexts[slot] = want;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookLumenSetTextByLabelBySlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// leaf=false: override panel nameplate (textIdx 11..14) on Room/1v1/2v2 CSS (even during onSetupLayout!);
		// strictly gated on g_cssSceneThis != 0 so Menu/StageSelect Lumen docs can never pollute g_panelLumenDoc!
		if (!g_inPanelTextWrite && g_onlineCssSession && ctx.gpr[4] >= 11u && ctx.gpr[4] <= 14u)
		{
			bool isCssLabel = false;
			const uint32_t lblPtrCheck = ctx.gpr[5];
			if (lblPtrCheck >= 0x02000000u && memory_isAddressRangeAccessible(lblPtrCheck, 10u))
			{
				const char* lblStr = reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(lblPtrCheck));
				isCssLabel = (std::strncmp(lblStr, "MmelChara_", 10u) == 0);
			}
			bool inRoom = false;
			uint32_t panelDoc = 0u;
			uint32_t cssThisNow = 0u;
			{
				std::lock_guard lk(g_mtx);
				inRoom = g_inRoomSessionMode;
				cssThisNow = g_cssSceneThis;
				if (cssThisNow != 0u && isCssLabel && g_panelLumenDoc == 0u && ctx.gpr[3] >= 0x10000000u)
					g_panelLumenDoc = ctx.gpr[3];
				panelDoc = g_panelLumenDoc;
			}
			if (cssThisNow != 0u && panelDoc != 0u && ctx.gpr[3] == panelDoc)
			{
				const int slot = static_cast<int>(ctx.gpr[4] - 11u);
				if (inRoom || slot < 2)
				{
					std::string want;
					if (inRoom)
					{
						const auto rm = GetEffectiveRoomSnapshot();
						bool localReady = false;
						{
							std::lock_guard lk(g_mtx);
							localReady = g_roomLocalReady;
						}
						want = BuildPanelDisplayName(rm, slot, localReady);
					}
					else
					{
						want = BuildNonRoomPanelDisplayName(slot);
					}
					const uint32_t poolVa = WriteMsbtPoolUtf16Be(kPanelNamePoolSlotBase + static_cast<uint32_t>(slot), want);
					if (poolVa != 0u)
					{
						g_inPanelTextWrite = true;
						PoyoBridge::CallGuest(ctx, kVaLumenSetTextUtf16BySlot, ctx.gpr[3], ctx.gpr[4], poolVa);
						g_inPanelTextWrite = false;
						std::lock_guard lk(g_mtx);
						g_panelTexts[slot] = want;
						return PoyoBridge::GuestHookAction::Return;
					}
				}
			}
		}
		if (!g_inOnlineStageStrike.load(std::memory_order_acquire) || !g_logMsbtLabels)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t lumen = ctx.gpr[3];
		const uint32_t slot = ctx.gpr[4];
		const uint32_t lblPtr = ctx.gpr[5];
		if (lblPtr >= 0x02000000u && memory_isAddressRangeAccessible(lblPtr, 4))
		{
			char lbuf[64]{};
			std::strncpy(lbuf, reinterpret_cast<const char*>(memory_getPointerFromVirtualOffset(lblPtr)), sizeof(lbuf) - 1);
			std::string key = std::to_string(lumen) + ":" + std::to_string(slot) + ":" + lbuf;
			std::lock_guard lk(g_mtx);
			if (g_sssLoggedTitleTexts.size() < 48 && g_sssLoggedTitleTexts.insert(key).second)
				cemuLog_log(LogType::Force, "[Smash4SssText] lumen=0x{:08x} slot={} label='{}'", lumen, slot, lbuf);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookPanelNametagRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// CSS::panelNametag_refresh(widgetThis) at 0x028B7430.
		const uint32_t widgetThis = ctx.gpr[3];
		if (widgetThis >= 0x10000000u && memory_isAddressRangeAccessible(widgetThis + 0x38u, 4))
		{
			const uint8_t panelSlot = ReadU8(widgetThis + 0x18u);
			const uint32_t node = ReadBE32(widgetThis + 0x30u);
			const uint32_t doc = (node >= 0x10000000u && memory_isAddressRangeAccessible(node + 0x2Cu, 4))
				? ReadBE32(node + 0x2Cu) : 0u;
			std::lock_guard lk(g_mtx);
			if (panelSlot < 4u)
				g_panelNametagObj[panelSlot] = widgetThis;
			if (doc >= 0x10000000u)
				g_panelLumenDoc = doc;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCpuDialRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// leaf=false: hide "CPU Lv. 3" dial completely on Online CSS so SIT OUT / WATCHING cards stay clean grey.
		bool hide = false;
		{
			std::lock_guard lk(g_mtx);
			hide = g_onlineCssSession && g_onCssLive;
		}
		if (!hide || !g_hasLumenMcCopyHandle || !g_hasLumenMcSetVisible || !g_hasLumenMcReleaseHandle)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t dialThis = ctx.gpr[3];
		const uint32_t cpuDialVa = VaCpuDialHandleScratch();
		if (dialThis >= 0x10000000u && memory_isAddressRangeAccessible(dialThis + 0x24u, 8) &&
		    cpuDialVa != 0u && memory_isAddressRangeAccessible(cpuDialVa, 8))
		{
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, cpuDialVa, dialThis + 0x24u);
			PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, cpuDialVa, 0u);
			PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, cpuDialVa, 2u);
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCpuDialHitTest(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession && g_onCssLive)
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// ---- Native CSS Lumen polish hooks (btn_08 wrench, panel nothing/ctr, win counter) ----
	int FindPanelWidgetSlot(const std::array<uint32_t, 4>& arr, uint32_t widgetPtr) noexcept
	{
		for (int i = 0; i < 4; ++i)
		{
			if (arr[i] != 0u && arr[i] == widgetPtr)
				return i;
		}
		return -1;
	}

	bool ShouldHidePanelPrompt(int slotIdx, bool inRoom)
	{
		if (slotIdx < 0 || slotIdx >= 4)
			return false;
		if (!inRoom)
		{
			// Keep Smash 4's native right-hand P2 opponent card visible in 1v1 modes so it cleanly displays
			// "PRESS START TO SEARCH" / "1v1 Opponent" (or live searching / opponent status) with no orphaned pill.
			return false;
		}
		const auto rm = GetEffectiveRoomSnapshot();
		if (slotIdx >= static_cast<int>(rm.slots.size()))
			return true;
		const auto& sl = rm.slots[slotIdx];
		if (!sl.occupied && !IsRoomSlotOpen(rm, slotIdx))
			return true; // CLOSED
		if (sl.occupied && (sl.sittingOut || sl.watching))
			return true; // SIT OUT / WATCHING
		const int localRoomSlot = (rm.localSlot >= 0 && rm.localSlot < 4) ? rm.localSlot : 0;
		if (sl.occupied && slotIdx != localRoomSlot)
			return true; // occupied remote panel
		if (sl.occupied && slotIdx == localRoomSlot)
		{
			std::lock_guard lk(g_mtx);
			return g_localCoinPlaced || g_roomLocalReady;
		}
		return false;
	}

	PoyoBridge::GuestHookAction HookBtn08CustomWidgetRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (IsCssVisualRefreshSuppressedDuringTransition())
			return PoyoBridge::GuestHookAction::Return;
		const uint32_t w = ctx.gpr[3];
		if (w >= 0x10000000u)
		{
			g_btn08Widget.store(w, std::memory_order_release);
			g_btn08RefreshEpoch.fetch_add(1u, std::memory_order_acq_rel);
			bool isOnlineCss = false;
			std::string line2Copy;
			{
				std::lock_guard lk(g_mtx);
				isOnlineCss = g_onlineCssSession;
				line2Copy = g_cssHeaderLine2;
			}
			if (isOnlineCss && Smash4Theme::GetCssChromePlan().useNativeBtn08)
			{
				if (memory_isAddressRangeAccessible(w + 0x20u, 1u))
					WriteU8(w + 0x20u, 0u); // keep bright white btn_07 active
				ApplyNativeBtn08Repurpose(ctx, w, line2Copy);
				// Suppress vanilla gotoAndStop("custom_%d") so Lumen never queues a deferred
				// timeline rebuild that resurrects the wrench on Frame 0, rule changes, or hover!
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	uint32_t ResolveBtn08WidgetFromCssScene(uint32_t cssThis) noexcept
	{
		const uint32_t cached = g_btn08Widget.load(std::memory_order_acquire);
		if (cached >= 0x10000000u && memory_isAddressRangeAccessible(cached + 0x14u, 20u) &&
		    ReadBE32(cached + 0x14u) == kVaVtableBtn08CustomWidget)
			return cached;
		if (cssThis < 0x10000000u || !memory_isAddressRangeAccessible(cssThis + 0x180u, 8u))
			return 0u;
		const uint32_t begin = ReadBE32(cssThis + 0x180u);
		const uint32_t end = ReadBE32(cssThis + 0x184u);
		if (begin < 0x10000000u || end < begin + 4u || (end - begin) > 1024u)
			return 0u;
		for (uint32_t p = end; p > begin; p -= 4u)
		{
			const uint32_t w = ReadBE32(p - 4u);
			if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x14u, 20u) &&
			    ReadBE32(w + 0x14u) == kVaVtableBtn08CustomWidget)
			{
				g_btn08Widget.store(w, std::memory_order_release);
				g_btn08RefreshEpoch.fetch_add(1u, std::memory_order_acq_rel);
				return w;
			}
		}
		return 0u;
	}

	// Repurposes Vanilla-compatible btn_07 / btn_08 ("Custom Fighters: [Wrench] ON/OFF") cleanly:
	//   1. Inspects LIVE timeline child DisplayObjects directly in guest RAM (~40 ns, 0 PPC calls
	//      when already applied) so deferred Lumen MovieClip::update() timeline rebuilds (e.g.
	//      from Btn08CustomWidget::refresh gotoAndStop "custom_%d" or hover frames) can NEVER
	//      re-expose the wrench or snap Line-2 back to its squashed x=+10 default.
	//   2. Hides ANY non-DynamicText child at depth >= 1 (covering Shape 0x1018CD30, StaticShape
	//      0x1018CE00, Button 0x1018CFA0, and MovieClip 0x1018D070) via SetVisible(0) +
	//      SetScaleX/Y(0) + SetX/Y(-9999), clearing +0xDB and marking +0xDC dirty.
	//   3. Expands and centers the d=1 Line-2 DynamicText via shared ComputeBtn08Line2Transform()
	//      across the freed interior width with near-1:1 natural glyph proportions.
	void ApplyNativeBtn08Repurpose(PoyoBridge::GuestHookContext& ctx, uint32_t widgetVa, const std::string& line2Utf8) noexcept
	{
		if (widgetVa < 0x10000000u || !g_hasLumenTimelineTransform || !g_hasLumenMcSetVisible)
			return;
		const auto plan = Smash4Theme::GetCssChromePlan();
		if (!plan.useNativeBtn08 || (!plan.hideNativeBtn08Wrench && !plan.expandNativeBtn08Line2))
			return;

		const uint32_t childHandleVa = VaBtn08ChildHandleScratch();
		if (childHandleVa == 0u || !memory_isAddressRangeAccessible(childHandleVa, 8u) ||
		    !memory_isAddressRangeAccessible(widgetVa + 0x24u, 8u))
			return;

		const uint32_t customMc = ReadBE32(widgetVa + 0x24u);
		if (customMc < 0x10000000u)
			return;
		const uint32_t dlVa = customMc + kMovieClipDisplayListOff;
		if (!memory_isAddressRangeAccessible(dlVa + kDisplayListTimelineVecOff, 4u))
			return;
		// Flush any queued Lumen deferred timeline rebuild synchronously (exact MovieClip::update
		// 0x0325F850..0x0325F860 sequence) so our wrench-hide and Line-2 transform apply to the
		// final children BEFORE Lumen renders even Frame 0.
		if (g_hasLumenTimelineFlush &&
		    memory_isAddressRangeAccessible(customMc + kMovieClipNeedsTimelineSyncOff, 1u) &&
		    ReadU8(customMc + kMovieClipNeedsTimelineSyncOff) != 0u)
		{
			const uint32_t fsr3 = ctx.gpr[3];
			WriteU8(customMc + kMovieClipNeedsTimelineSyncOff, 0u);
			PoyoBridge::CallGuest(ctx, kVaDisplayListClear, dlVa);
			PoyoBridge::CallGuest(ctx, kVaMovieClipRebuildFrame, customMc);
			ctx.gpr[3] = fsr3;
		}
		const uint32_t vecVa = ReadBE32(dlVa + kDisplayListTimelineVecOff);
		if (vecVa < 0x10000000u || !memory_isAddressRangeAccessible(vecVa, 12u))
			return;
		const uint32_t begin = ReadBE32(vecVa + 4u);
		const uint32_t end = ReadBE32(vecVa + 8u);
		if (begin < 0x10000000u || end <= begin)
			return;
		const uint32_t childCount = std::min<uint32_t>((end - begin) / 4u, 16u);
		if (childCount <= 1u || !memory_isAddressRangeAccessible(begin, childCount * 4u))
			return;

		auto readBeF32 = [](uint32_t va) noexcept -> float {
			const uint32_t bits = ReadBE32(va);
			float f = 0.0f;
			std::memcpy(&f, &bits, sizeof(f));
			return std::isfinite(f) ? f : 0.0f;
		};

		const CssHeaderLayoutMetrics m = Smash4Theme::GetCssHeaderLayoutMetrics();
		const Btn08Line2Transform xf = ComputeBtn08Line2Transform(m, line2Utf8);
		const float targetM00 = xf.scaleXPct * 0.01f;
		const float targetM11 = xf.scaleYPct * 0.01f;

		// Fast RAM-only check: skip all guest PPC calls whenever every child is already in target state!
		bool needsWork = false;
		for (uint32_t depth = 1u; depth < childCount; ++depth)
		{
			const uint32_t childObj = ReadBE32(begin + depth * 4u);
			if (childObj < 0x10000000u || !memory_isAddressRangeAccessible(childObj, 0xE0u))
				continue;
			const uint32_t vt = ReadBE32(childObj + 0x08u);
			const bool isWrenchCandidate =
				(vt == kVaLumenVtableShape || vt == kVaLumenVtableStaticShape ||
				 vt == kVaLumenVtableButton || vt == kVaLumenVtableMovieClip);
			if (plan.hideNativeBtn08Wrench && isWrenchCandidate)
			{
				const uint8_t vis = ReadU8(childObj + 0xDAu);
				const uint8_t tlCtrl = ReadU8(childObj + 0xDBu);
				const float m00 = readBeF32(childObj + 0x34u);
				const float m11 = readBeF32(childObj + 0x40u);
				const float lx = readBeF32(childObj + 0x44u);
				const float ly = readBeF32(childObj + 0x48u);
				if (vis != 0u || tlCtrl != 0u || std::fabs(m00) > 1e-4f || std::fabs(m11) > 1e-4f ||
				    lx > -5000.0f || ly > -5000.0f)
				{
					needsWork = true;
					break;
				}
			}
			else if (plan.expandNativeBtn08Line2 && vt == kVaLumenVtableDynText && depth == 1u)
			{
				const uint8_t tlCtrl = ReadU8(childObj + 0xDBu);
				const float m00 = readBeF32(childObj + 0x34u);
				const float m11 = readBeF32(childObj + 0x40u);
				const float lx = readBeF32(childObj + 0x44u);
				const float ly = readBeF32(childObj + 0x48u);
				if (ly > -25.0f &&
				    (tlCtrl != 0u || std::fabs(lx - xf.posX) > 0.35f || std::fabs(ly - xf.posY) > 0.35f ||
				     std::fabs(m00 - targetM00) > 0.015f || std::fabs(m11 - targetM11) > 0.015f))
				{
					needsWork = true;
					break;
				}
			}
		}
		if (!needsWork)
			return;

		const uint32_t curEpoch = g_btn08RefreshEpoch.load(std::memory_order_acquire);
		const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5];
		const double sf1 = PoyoBridge::ReadGuestFprPs0(ctx, 1u);

		uint32_t hiddenWrenchCount = 0u;
		bool updatedLine2 = false;
		uint32_t wrenchVt = 0u;
		float postLine2X = 0.0f, postLine2Y = 0.0f, postLine2M00 = 0.0f, postLine2M11 = 0.0f;
		float postWrenchX = 0.0f, postWrenchM00 = 0.0f;
		for (uint32_t depth = 1u; depth < childCount; ++depth)
		{
			WriteBE32(childHandleVa, 0u);
			WriteBE32(childHandleVa + 4u, 0u);
			PoyoBridge::CallGuest(ctx, kVaDisplayListGetChildAtTimelineDepth, dlVa, childHandleVa, depth);
			const uint32_t childObj = ReadBE32(childHandleVa);
			if (childObj < 0x10000000u)
				continue;

			const uint32_t vt = memory_isAddressRangeAccessible(childObj + 0x08u, 4u)
				? ReadBE32(childObj + 0x08u) : 0u;
			const uint32_t gpr1[1] = { childHandleVa };
			const bool isWrenchCandidate =
				(vt == kVaLumenVtableShape || vt == kVaLumenVtableStaticShape ||
				 vt == kVaLumenVtableButton || vt == kVaLumenVtableMovieClip);

			if (plan.hideNativeBtn08Wrench && isWrenchCandidate)
			{
				const double zero[1] = { 0.0 };
				const double offscreen[1] = { -9999.0 };
				PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, childHandleVa, 0u);
				(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetScaleX, gpr1, 1u, zero, 1u);
				(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetScaleY, gpr1, 1u, zero, 1u);
				(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetX, gpr1, 1u, offscreen, 1u);
				(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetY, gpr1, 1u, offscreen, 1u);
				wrenchVt = vt;
				if (memory_isAddressRangeAccessible(childObj + 0x34u, 0x18u))
				{
					postWrenchM00 = readBeF32(childObj + 0x34u);
					postWrenchX = readBeF32(childObj + 0x44u);
				}
				++hiddenWrenchCount;
			}
			else if (plan.expandNativeBtn08Line2 && vt == kVaLumenVtableDynText && depth == 1u)
			{
				const float curLocalY = memory_isAddressRangeAccessible(childObj + 0x48u, 4u)
					? readBeF32(childObj + 0x48u) : 0.0f;
				if (curLocalY > -25.0f)
				{
					const double fx[1] = { static_cast<double>(xf.posX) };
					const double fy[1] = { static_cast<double>(xf.posY) };
					const double fsx[1] = { static_cast<double>(xf.scaleXPct) };
					const double fsy[1] = { static_cast<double>(xf.scaleYPct) };
					(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetX, gpr1, 1u, fx, 1u);
					(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetY, gpr1, 1u, fy, 1u);
					(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetScaleX, gpr1, 1u, fsx, 1u);
					(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetScaleY, gpr1, 1u, fsy, 1u);
					if (memory_isAddressRangeAccessible(childObj + 0x34u, 0x18u))
					{
						postLine2M00 = readBeF32(childObj + 0x34u);
						postLine2M11 = readBeF32(childObj + 0x40u);
						postLine2X = readBeF32(childObj + 0x44u);
						postLine2Y = readBeF32(childObj + 0x48u);
					}
					updatedLine2 = true;
				}
			}

			// Pair DisplayList::GetChildAtTimelineDepth strictly with strong release 0x03266FC4.
			PoyoBridge::CallGuest(ctx, kVaLumenStrongRelease, childObj);
		}

		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		PoyoBridge::WriteGuestFprPs0(ctx, 1u, sf1);

		if (hiddenWrenchCount > 0u || updatedLine2)
		{
			bool shouldLog = false;
			{
				std::lock_guard lk(g_mtx);
				shouldLog = (g_btn08LastRepurposedWidget != widgetVa ||
				             g_btn08LastRepurposedEpoch != curEpoch ||
				             g_btn08LastRepurposedLine2 != line2Utf8);
				g_btn08LastRepurposedWidget = widgetVa;
				g_btn08LastRepurposedEpoch = curEpoch;
				g_btn08LastRepurposedLine2 = line2Utf8;
			}
			if (shouldLog)
			{
				const uint8_t syncFlag = memory_isAddressRangeAccessible(customMc + kMovieClipNeedsTimelineSyncOff, 1u)
					? ReadU8(customMc + kMovieClipNeedsTimelineSyncOff) : 0u;
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] Native btn_07 repurposed: widget=0x{:08x} customMc=0x{:08x} sync={} children={} hiddenWrench={}(vt=0x{:08x},x={:.0f},m00={:.3f}) line2='{}' want=({:.1f},{:.1f},{:.1f}%,{:.1f}%) live=({:.1f},{:.1f},{:.3f},{:.3f})",
					widgetVa, customMc, static_cast<unsigned>(syncFlag), childCount,
					hiddenWrenchCount, wrenchVt, postWrenchX, postWrenchM00,
					line2Utf8, xf.posX, xf.posY, xf.scaleXPct, xf.scaleYPct,
					postLine2X, postLine2Y, postLine2M00, postLine2M11);
			}
		}
	}

	PoyoBridge::GuestHookAction HookPanelNothingCtrCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t w = ctx.gpr[3];
		if (w >= 0x10000000u)
		{
			std::lock_guard lk(g_mtx);
			if (FindPanelWidgetSlot(g_panelNothingCtrWidgets, w) < 0 && g_panelNothingCtrCount < 4u)
				g_panelNothingCtrWidgets[g_panelNothingCtrCount++] = w;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void SetPanelNothingCtrVisibleNative(PoyoBridge::GuestHookContext& ctx, uint32_t w, bool visible) noexcept
	{
		if (w < 0x10000000u || !g_hasLumenMcSetVisible)
			return;
		const uint32_t visArg = visible ? 1u : 0u;
		const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4], sr5 = ctx.gpr[5], sr6 = ctx.gpr[6];
		const uint32_t tmpVa = VaNothingTmpScratch();
		const uint32_t childVa = VaNothingChildScratch();
		const uint32_t nameVa = VaNothingNameScratch();
		if (g_hasLumenMcCopyHandle && g_hasLumenMcGetChildByPath && g_hasLumenMcReleaseHandle &&
		    memory_isAddressRangeAccessible(w + 0x1Cu, 8u) &&
		    tmpVa != 0u && memory_isAddressRangeAccessible(tmpVa, 8u) &&
		    childVa != 0u && memory_isAddressRangeAccessible(childVa, 8u) &&
		    nameVa != 0u && memory_isAddressRangeAccessible(nameVa, 16u))
		{
			char* nmDst = reinterpret_cast<char*>(memory_getPointerFromVirtualOffset(nameVa));
			std::memcpy(nmDst, "nothing_mc\0", 11u);
			std::memset(memory_getPointerFromVirtualOffset(tmpVa), 0, 8u);
			std::memset(memory_getPointerFromVirtualOffset(childVa), 0, 8u);
			PoyoBridge::CallGuest(ctx, kVaLumenMcCopyHandle, tmpVa, w + 0x1Cu);
			if (ReadBE32(tmpVa) != 0u)
			{
				PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, childVa, tmpVa, nameVa);
				if (ReadBE32(childVa) != 0u)
					PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, childVa, visArg);
				PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, childVa, 2u);
			}
			PoyoBridge::CallGuest(ctx, kVaLumenMcReleaseHandle, tmpVa, 2u);
		}
		if (memory_isAddressRangeAccessible(w + 0x48u, 8u))
			PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, w + 0x48u, visArg);
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
	}

	void HidePanelNothingCtrNative(PoyoBridge::GuestHookContext& ctx, uint32_t w) noexcept
	{
		SetPanelNothingCtrVisibleNative(ctx, w, false);
	}

	// Natively dims a CLOSED Room CSS slot's card + bottom nameplate pill via Lumen::SetAlpha
	// (works identically on both Vanilla and modded 4xM chara_base.lm!).
	void ApplyPanelClosedDimmingNative(PoyoBridge::GuestHookContext& ctx, uint32_t nametagWidgetVa, bool closed) noexcept
	{
		if (nametagWidgetVa < 0x10000000u || !g_hasLumenSetAlpha)
			return;
		const uint32_t sr3 = ctx.gpr[3], sr4 = ctx.gpr[4];
		const double sf1 = PoyoBridge::ReadGuestFprPs0(ctx, 1u);
		const double alphaPct[1] = { closed ? 38.0 : 100.0 };
		if (memory_isAddressRangeAccessible(nametagWidgetVa + 0x24u, 8u) &&
		    ReadBE32(nametagWidgetVa + 0x24u) >= 0x10000000u)
		{
			const uint32_t gpr1[1] = { nametagWidgetVa + 0x24u };
			(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetAlpha, gpr1, 1u, alphaPct, 1u);
		}
		if (memory_isAddressRangeAccessible(nametagWidgetVa + 0x34u, 8u) &&
		    ReadBE32(nametagWidgetVa + 0x34u) >= 0x10000000u)
		{
			const uint32_t gpr1[1] = { nametagWidgetVa + 0x34u };
			(void)PoyoBridge::CallGuestFull(ctx, kVaLumenSetAlpha, gpr1, 1u, alphaPct, 1u);
		}
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		PoyoBridge::WriteGuestFprPs0(ctx, 1u, sf1);
	}

	PoyoBridge::GuestHookAction HookPanelNothingSetVisible(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (IsCssVisualRefreshSuppressedDuringTransition())
			return PoyoBridge::GuestHookAction::Return;
		const uint32_t w = ctx.gpr[3];
		int slotIdx = -1;
		if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x18u, 1u))
		{
			const uint8_t s = ReadU8(w + 0x18u);
			if (s < 4u)
				slotIdx = static_cast<int>(s);
		}
		bool active = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			active = g_onlineCssSession && g_onCssLive;
			inRoom = g_inRoomSessionMode;
			if (slotIdx >= 0 && slotIdx < 4)
				g_panelNothingCtrWidgets[slotIdx] = w;
			else
				slotIdx = FindPanelWidgetSlot(g_panelNothingCtrWidgets, w);
		}
		if (active && slotIdx >= 0 && ShouldHidePanelPrompt(slotIdx, inRoom))
		{
			HidePanelNothingCtrNative(ctx, w);
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPanelCtrRefresh(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (IsCssVisualRefreshSuppressedDuringTransition())
			return PoyoBridge::GuestHookAction::Return;
		const uint32_t w = ctx.gpr[3];
		int slotIdx = -1;
		if (w >= 0x10000000u && memory_isAddressRangeAccessible(w + 0x18u, 1u))
		{
			const uint8_t s = ReadU8(w + 0x18u);
			if (s < 4u)
				slotIdx = static_cast<int>(s);
		}
		bool active = false;
		bool inRoom = false;
		{
			std::lock_guard lk(g_mtx);
			active = g_onlineCssSession && g_onCssLive;
			inRoom = g_inRoomSessionMode;
			if (slotIdx >= 0 && slotIdx < 4)
				g_panelNothingCtrWidgets[slotIdx] = w;
			else
				slotIdx = FindPanelWidgetSlot(g_panelNothingCtrWidgets, w);
		}
		if (!active || slotIdx < 0 || !g_hasLumenMcSetVisible)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!ShouldHidePanelPrompt(slotIdx, inRoom))
			return PoyoBridge::GuestHookAction::RunOriginal;
		HidePanelNothingCtrNative(ctx, w);
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookPanelWinCtor(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t w = ctx.gpr[3];
		if (w >= 0x10000000u)
		{
			std::lock_guard lk(g_mtx);
			if (FindPanelWidgetSlot(g_panelWinWidgets, w) < 0 && g_panelWinCount < 4u)
				g_panelWinWidgets[g_panelWinCount++] = w;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPanelWinRefresh(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		std::lock_guard lk(g_mtx);
		if (g_onlineCssSession && g_inRoomSessionMode && g_onCssLive)
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookLumenSetTextUtf16(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Lumen::SetTextUtf16(r3=lumenDoc, r4=textId, r5=utf16Ptr) at 0x028954F4.
		// Track every CSS Lumen text box bound to our runtime MSBT override pool so we can live-update it at 60fps!
		const uint32_t doc = ctx.gpr[3];
		const uint32_t textId = ctx.gpr[4];
		const uint32_t ptr = ctx.gpr[5];
		const uint32_t poolBase = VaMsbtPoolBase();
		if (poolBase == 0u)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t poolEnd = poolBase + kMsbtPoolMaxSlots * kMsbtPoolSlotBytes;
		// Bind the wide "Stage Select" header bar (MmelStage_55) live in StageSelectScene!
		if (g_inOnlineStageStrike.load(std::memory_order_acquire) && doc >= 0x10000000u &&
		    ptr >= poolBase && ptr < poolEnd)
		{
			const uint32_t poolSlot = (ptr - poolBase) / kMsbtPoolSlotBytes;
			std::lock_guard lk(g_mtx);
			if (poolSlot == g_sssHeaderPoolSlot && g_sssHeaderPoolSlot != UINT32_MAX)
			{
				g_sssHeaderDoc = doc;
				g_sssHeaderTextId = textId;
				g_sssLastHeaderText.clear();
			}
		}
		// Log Lumen::SetTextUtf16 calls for our MSBT pool strings & panel slot docs when CEMU_SMASH4_LOG_MSBT=1
		if (g_logMsbtLabels && doc >= 0x10000000u && ptr >= poolBase && ptr < poolEnd)
		{
			const uint32_t poolSlot = (ptr - poolBase) / kMsbtPoolSlotBytes;
			std::string key = "utf16:" + std::to_string(doc) + ":" + std::to_string(textId) + ":" + std::to_string(poolSlot);
			if (g_loggedCssTextCalls.size() < 96 && g_loggedCssTextCalls.insert(key).second)
				cemuLog_log(LogType::Force, "[Smash4CssUtf16] doc=0x{:08x} textId={} poolSlot={}", doc, textId, poolSlot);
		}
		if (doc >= 0x10000000u && ptr >= poolBase && ptr < poolEnd)
		{
			std::lock_guard lk(g_mtx);
			if (g_onlineCssSession)
			{
				bool found = false;
				for (auto& b : g_cssBoundLumenTexts)
				{
					if (b.lumenDoc == doc && b.textId == textId)
					{
						b.poolVa = ptr;
						found = true;
						break;
					}
				}
				if (!found && g_cssBoundLumenTexts.size() < 64)
				{
					g_cssBoundLumenTexts.push_back({ doc, textId, ptr });
				}
				// Record exact textId for any bound Room CSS panel nameplate/status doc!
				for (auto& pb : g_panelLumenBindings)
				{
					if (pb.lumenDoc == doc && pb.textId == 0u)
					{
						pb.textId = textId;
						pb.poolVa = ptr;
						break;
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

	void SetMsbtOverride(const std::string& label, const std::string& utf8Text)
	{
		std::lock_guard lk(g_msbtMtx);
		auto it = g_msbtOverrides.find(label);
		if (it != g_msbtOverrides.end())
		{
			it->second.utf8 = utf8Text;
			WriteMsbtPoolUtf16Be(it->second.slotIdx, utf8Text);
			return;
		}
		if (g_msbtNextSlot >= kMsbtPoolMaxSlots)
			return;
		const uint32_t slot = g_msbtNextSlot++;
		g_msbtOverrides.emplace(label, MsbtSlot{ slot, utf8Text });
		WriteMsbtPoolUtf16Be(slot, utf8Text);
	}

	void ClearMsbtOverride(const std::string& label)
	{
		std::lock_guard lk(g_msbtMtx);
		g_msbtOverrides.erase(label);
	}


} // namespace Smash4Online
