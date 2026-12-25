#include "Cafe/Online/Smash4/Smash4Internal.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

namespace Smash4Online::Detail
{
	bool ShouldBlockOnlineMenuAction(std::string& bannerOut)
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return false;
		const auto acc = BrawlOnlineCore::GetAccountInfo();
		const char* req = std::getenv("CEMU_BRAWL_ONLINE_REQUIRE_LOGIN");
		const bool requireLogin = (req && req[0] && req[0] != '0');
		if (acc.updateRequired)
		{
			bannerOut = std::string("Update required - open ") + BrandName() + " Launcher.";
			return true;
		}
		if (!acc.loggedIn && requireLogin)
		{
			bannerOut = std::string("Sign in to ") + BrandName() + " via the launcher to play online.";
			return true;
		}
		return false;
	}


	PoyoBridge::GuestHookAction HookFriendListCtor(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		std::lock_guard lk(g_mtx);
		++g_friendListCtorHits;
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] WifiViewFriendListScene::ctor (0x0231811C) entered - {} Rooms ready (hits={})",
			BrandName(), g_friendListCtorHits);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	bool IsDisabledOnlineButtonId(uint32_t btnId) noexcept
	{
		// Verified USA v304 MenuViewWifiScene unsupported Nintendo Online tiles (0x02C8CDDC..0x02C8CE40):
		// 15=Conquest/Events, 16=Tourney, 17=Spectate, 18/19=Internet Options, 20=Share.
		return btnId >= 15u && btnId <= 20u;
	}

	PoyoBridge::GuestHookAction HookIsMenuButtonEnabled(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// In 4Glory mode, keep the full retail Online Menu mosaic visible (zero hidden tiles;
		// unimplemented tiles show "Coming soon!" tickers and clean native popups on click).
		if (IsForGloryMode())
			return PoyoBridge::GuestHookAction::RunOriginal;
		// sub_0293B030(r3=menuTable, r4=btnId, r5=layoutVariant) -> returns 0 to disable/hide button
		const uint32_t btnId = ctx.gpr[4];
		if (IsDisabledOnlineButtonId(btnId))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMenuBtnSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Track clean return from Online CSS back to MenuButtonSequenceScene (e.g. via Go Back Hold-B)
		// even when SceneManager pops back without calling replaceScene.
		// Never overwrite g_currentScene back to MenuButtonSequenceScene while a newer Online CSS
		// entry transition (pending replace / menu exit / mode=35 handoff) is in flight or live!
		{
			std::lock_guard lk(g_mtx);
			const bool hasPendingReplace =
				(g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) != 0u);
			if (ShouldMenuBtnSeqMarkMenuScene(
			        g_wasOnCss,
			        g_onCssLive,
			        g_hasCssBaseFinalize,
			        g_cssEntryLifecycle,
			        Rollback::GetBootSwapCount(),
			        hasPendingReplace,
			        g_pendingMenuSeqToCss.load(std::memory_order_acquire),
			        g_pendingMenuViewExit.load(std::memory_order_acquire)))
			{
				g_currentScene = "MenuButtonSequenceScene";
			}
		}
		// MenuButtonSequenceScene::update(r3=menuBtnSeq) at 0x029AD320.
		// Transition natively to MenuButtonSequenceScene's own exit state (0x029AD5C0),
		// which waits for the view exit animation and cleanly runs popScene + header/footer/wallpaper destroy
		// before handing off to MenuSequenceScene::executeTransition (0x02C881D4 -> mode 35 -> CSS).
		// Guard against re-entrantly re-writing 0x029AD5C0 while a menu exit to CSS is already in flight.
		const bool pendingReplaceIsMeleeLocalSeq =
			(g_pendingReplaceSceneNameVa.load(std::memory_order_acquire) == kVaMeleeLocalSeqSceneName);
		if (pendingReplaceIsMeleeLocalSeq && g_hasMenuSeqTransition)
		{
			const bool pendingMenuSeqToCss =
				g_pendingMenuSeqToCss.load(std::memory_order_acquire);
			const bool pendingMenuViewExit =
				g_pendingMenuViewExit.load(std::memory_order_acquire);
			if (!ShouldStartMenuBtnSeqNativeExitToCss(
			        true, true, pendingMenuSeqToCss, pendingMenuViewExit))
			{
				g_pendingReplaceSceneNameVa.store(0u, std::memory_order_release);
				return PoyoBridge::GuestHookAction::RunOriginal;
			}
			const uint32_t menuBtnSeq = ctx.gpr[3];
			if (menuBtnSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuBtnSeq + 168u, 4))
			{
				{
					std::lock_guard lk(g_mtx);
					g_cssEntryLifecycle.ArmEntry(Rollback::GetBootSwapCount());
					g_wasOnCss = false;
					g_cssExitingToMenu = false;
				}
				g_pendingReplaceSceneNameVa.store(0u, std::memory_order_release);
				g_pendingMenuSeqToCss.store(true, std::memory_order_release);
				g_pendingMenuViewExit.store(true, std::memory_order_release);
				WriteU8(menuBtnSeq + 152u, 0u);
				WriteBE16(menuBtnSeq + 160u, 0u);
				WriteBE16(menuBtnSeq + 162u, 0xFFFFu);
				WriteBE32(menuBtnSeq + 164u, 0x029AD5C0u);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuButtonSequenceScene -> native exit state (0x029AD5C0) -> CSS");
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookMenuSeqTransition(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// MenuSequenceScene::executeTransition(r3=MenuSequenceScene*) at 0x02C881D4.
		// Setting *(this + 140) = 35 (0x23 = Regular 4-Player Smash) makes Smash 4 itself run its native
		// MeleeLocalSequenceScene transition AND cleanly tear down MenuSequenceScene (zero orange banner!).
		if (g_pendingMenuSeqToCss.exchange(false, std::memory_order_acq_rel))
		{
			const uint32_t menuSeq = ctx.gpr[3];
			if (menuSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuSeq + 140u, 4))
			{
				g_pendingMenuViewExit.store(false, std::memory_order_release);
				{
					std::lock_guard lk(g_mtx);
					g_cssEntryLifecycle.OnMenuSeqExecuteTransitionMode35(Rollback::GetBootSwapCount());
					g_wasOnCss = false;
					g_onCssLive = false;
					g_cssExitingToMenu = false;
					g_currentScene = "MeleeLocalSequenceScene";
				}
				WriteBE32(menuSeq + 140u, 35u);
				WriteBE32(kVaGlobalModeId, 0x01u);
				ApplyOnlineCssRulesAndAutoJoin(true);
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuSequenceScene::executeTransition -> native Online CSS handoff (mode=35, competitive rules + P1 auto-join)");
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void ClearStuckFadeOutIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		// USA v304 FadeManager singleton (0x102F704C) & StartFadeInImmediate (0x03023AE8):
		// MeleePause::State_LrasDone (0x02FC6300) fades to ColorPreset1 RGBA(1,1,1,1) SOLID WHITE
		// (+0x00 active != 0 or +0x08 state == 1). Reset immediately on SceneReplace / PushCSS
		// so an aborted or forced return can never leave the screen stuck solid white.
		constexpr uint32_t kVaFadeManagerPtr = 0x102F704Cu;
		constexpr uint32_t kVaFadeManagerFadeInImmediate = 0x03023AE8u;
		if (!memory_isAddressRangeAccessible(kVaFadeManagerPtr, 4u))
			return;
		const uint32_t fadeMgr = ReadBE32(kVaFadeManagerPtr);
		if (fadeMgr < 0x10000000u || !memory_isAddressRangeAccessible(fadeMgr, 12u))
			return;
		const uint8_t active = ReadU8(fadeMgr + 0u);
		const uint32_t state = ReadBE32(fadeMgr + 8u);
		if (active != 0u || state == 1u)
		{
			const uint32_t sr3 = ctx.gpr[3];
			const uint32_t sr4 = ctx.gpr[4];
			const uint32_t sr5 = ctx.gpr[5];
			const uint32_t sr6 = ctx.gpr[6];
			PoyoBridge::CallGuest(ctx, kVaFadeManagerFadeInImmediate, fadeMgr);
			ctx.gpr[3] = sr3;
			ctx.gpr[4] = sr4;
			ctx.gpr[5] = sr5;
			ctx.gpr[6] = sr6;
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Cleared stuck FadeManager fade-out (mgr=0x{:08x} active={} state={})",
				fadeMgr, static_cast<unsigned>(active), state);
		}
	}

	void EnsureMenuCommonFullModeIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		// USA v304 MenuCommonMgr (*[0x102F900C]): SystemIngameCallScene::OnEnter (0x0224A960)
		// switches MenuCommonMgr to minimalMode=1 (destroying MenuBackgroundController). If a
		// forced SceneReplace bypassed SystemIngameCallScene::OnExit (0x0224A9D8), restore full
		// menu mode synchronously via MenuCommonMgr::SwitchMode(mgr, 0) / LoadSync(mgr, 0) so
		// MenuButtonSequenceScene (0x0299C0D8) always has a valid MenuBackgroundController.
		if (!memory_isAddressRangeAccessible(kVaMenuCommonMgrPtr, 4u))
			return;
		const uint32_t mgr = ReadBE32(kVaMenuCommonMgrPtr);
		if (mgr < 0x10000000u || !memory_isAddressRangeAccessible(mgr, 0x10u))
			return;
		const uint32_t state = ReadBE32(mgr + 0x00u);
		const uint8_t minimalMode = ReadU8(mgr + 0x0Du);
		const MenuCommonRestoreAction action = ResolveMenuCommonRestoreAction(state, minimalMode);
		if (action == MenuCommonRestoreAction::None)
			return;
		uint32_t callVa = 0u;
		const char* fnName = "";
		if (action == MenuCommonRestoreAction::SwitchToFullMode && g_hasMenuCommonSwitchMode)
		{
			callVa = kVaMenuCommonSwitchMode;
			fnName = "SwitchMode";
		}
		else if (action == MenuCommonRestoreAction::LoadSyncFullMode && g_hasMenuCommonLoadSync)
		{
			callVa = kVaMenuCommonLoadSync;
			fnName = "LoadSync";
		}
		if (callVa == 0u)
			return;
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		const uint32_t sr5 = ctx.gpr[5];
		const uint32_t sr6 = ctx.gpr[6];
		PoyoBridge::CallGuest(ctx, callVa, mgr, 0u);
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
		const uint32_t newState = ReadBE32(mgr + 0x00u);
		const uint8_t newMinimal = ReadU8(mgr + 0x0Du);
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] Restored MenuCommonMgr via {} (mgr=0x{:08x} state {}->{} minimal {}->{})",
			fnName, mgr, state, newState,
			static_cast<unsigned>(minimalMode), static_cast<unsigned>(newMinimal));
	}

	bool TryConsumePendingSceneReplace(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		const uint32_t peekVa = g_pendingReplaceSceneNameVa.load(std::memory_order_acquire);
		if (peekVa == 0)
			return false;
		uint32_t mgr = 0;
		std::string curScene;
		bool onCssLive = false;
		uint32_t cssF = 0u;
		{
			std::lock_guard lk(g_mtx);
			mgr = g_sceneMgrThis;
			curScene = g_currentScene;
			onCssLive = g_onCssLive;
			cssF = g_cssUpdateFrame;
		}
		// Let MenuButtonSequenceScene::update handle MenuButtonSequenceScene -> CSS natively (zero orange banner!).
		if (peekVa == kVaMeleeLocalSeqSceneName && curScene == "MenuButtonSequenceScene" &&
		    g_hasMenuBtnSeqUpdate && g_hasMenuSeqTransition)
			return false;

		// Never replace CSS re-entrantly while MeleeLocalSequenceScene / CharacterSelectNormalScene is mid-loading!
		if (curScene == "MeleeLocalSequenceScene" ||
		    (curScene == "CharacterSelectNormalScene" && onCssLive && cssF < 25u))
			return false;

		const uint32_t nextSceneVa = g_pendingReplaceSceneNameVa.exchange(0u, std::memory_order_acq_rel);
		if (nextSceneVa == 0)
			return false;

		// Clear live CSS widget handles before scene teardown so no hook touches dangling Lumen pointers.
		g_btn08Widget.store(0u, std::memory_order_release);
		{
			std::lock_guard lk(g_mtx);
			g_cssSceneThis = 0u;
			g_btn08LastRepurposedWidget = 0u;
			g_btn08LastRepurposedLine2.clear();
			g_panelNothingCtrWidgets.fill(0u);
			g_panelNothingCtrCount = 0u;
			g_panelWinWidgets.fill(0u);
			g_panelWinCount = 0u;
			g_panelLastWins.fill(0xFFFFu);
			g_panelNametagObj.fill(0u);
			g_panelLumenDoc = 0u;
			g_panelTexts.fill({});
			g_cssLastPanelOccMask = 0xFFu;
			g_cssLastPanelClosedMask = 0xFFu;
			g_cssLastPanelHidePromptMask = 0xFFu;
			g_cssLastPanelWinVisMask = 0xFFu;
			g_cssLast1v1HideP2 = -1;
		}

		const uint32_t sceneReqVa = VaSceneReqScratch();
		const bool acc = sceneReqVa != 0u && memory_isAddressRangeAccessible(sceneReqVa, 72);
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] SceneReplace: mgr=0x{:08x} curScene='{}' hasSetName={} acc={} nextSceneVa=0x{:08x}",
			mgr, curScene, g_hasSceneReqSetName ? 1 : 0, acc ? 1 : 0, nextSceneVa);
		if (mgr >= 0x01000000u && g_hasSceneReqSetName && acc)
		{
			uint8_t* reqPtr = memory_getPointerFromVirtualOffset(sceneReqVa);
			std::memset(reqPtr, 0, 72);
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, sceneReqVa, nextSceneVa);
			PoyoBridge::CallGuest(ctx, kVaSceneManagerReplaceScene, mgr, sceneReqVa);
			if (g_hasMenuTearDown && curScene == "MenuButtonSequenceScene")
				PoyoBridge::CallGuest(ctx, kVaMenuTearDown);
			ClearStuckFadeOutIfNeeded(ctx);
			ctx.gpr[3] = savedR3;
			ctx.gpr[4] = savedR4;
			return true;
		}
		return false;
	}

	PoyoBridge::GuestHookAction HookMenuViewAddButtonEntry(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (IsForGloryMode())
			return PoyoBridge::GuestHookAction::RunOriginal;
		// MenuViewBase::addButtonEntry(r3=viewThis, r4=lumenBtnIdx, r5=isUnlocked, r6=layoutSlot, r7=isEnabled, r8=btnId)
		const uint32_t viewThis = ctx.gpr[3];
		const uint32_t lumenBtnIdx = ctx.gpr[4];
		const uint32_t btnId = ctx.gpr[8];
		if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x54u, 4u) &&
		    ReadBE32(viewThis + 0x54u) == 0x1010F20Cu)
		{
			if (IsDisabledOnlineButtonId(btnId))
			{
				if (lumenBtnIdx < 32u)
					g_wifiHiddenBtnMask.fetch_or(1u << lumenBtnIdx, std::memory_order_acq_rel);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Removed unsupported Online menu tile btnId={} (btn_{:02d})", btnId, lumenBtnIdx);
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void HideDisabledWifiMenuTiles(PoyoBridge::GuestHookContext& ctx, uint32_t viewThis) noexcept
	{
		if (!g_hasLayoutCtrlGetRootHandle || !g_hasLumenMcGetChildByPath ||
		    !g_hasLumenMcSetVisible || !g_hasLumenMcDtor)
			return;
		const uint32_t mask = g_wifiHiddenBtnMask.load(std::memory_order_acquire);
		if (mask == 0u || viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x228u, 4u))
			return;
		const uint32_t layoutCtrl = ReadBE32(viewThis + 0x228u);
		if (layoutCtrl < 0x10000000u || !memory_isAddressRangeAccessible(layoutCtrl, 0x20u))
			return;
		const uint32_t childNameVa = VaSssChildNameScratch();
		const uint32_t handleVa = VaSssHandleScratch();
		const uint32_t rootHandleVa = VaSssRootHandleScratch();
		if (childNameVa == 0u || !memory_isAddressRangeAccessible(childNameVa, 0x60u))
			return;

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];

		WriteBE32(rootHandleVa, 0u);
		WriteBE32(rootHandleVa + 4u, 0u);
		PoyoBridge::CallGuest(ctx, kVaLayoutCtrlGetRootHandle, layoutCtrl, rootHandleVa);
		if (ReadBE32(rootHandleVa) != 0u)
		{
			auto hidePath = [&](const char* path) {
				uint8_t* dst = memory_getPointerFromVirtualOffset(childNameVa);
				std::memcpy(dst, path, std::strlen(path) + 1u);
				WriteBE32(handleVa, 0u);
				WriteBE32(handleVa + 4u, 0u);
				PoyoBridge::CallGuest(ctx, kVaLumenMcGetChildByPath, handleVa, rootHandleVa, childNameVa);
				if (ReadBE32(handleVa) != 0u)
					PoyoBridge::CallGuest(ctx, kVaLumenMcSetVisible, handleVa, 0u);
				PoyoBridge::CallGuest(ctx, kVaLumenMcDtor, handleVa, 2u);
			};
			for (uint32_t idx = 0u; idx < 32u; ++idx)
			{
				if ((mask & (1u << idx)) == 0u)
					continue;
				char path[32]{};
				std::snprintf(path, sizeof(path), "btn_group/btn_%02u", idx);
				hidePath(path);
			}
			// Also hide the stray black connector plate behind the removed bottom-row tiles (Spectate / Internet Options).
			hidePath("menu_bg_mc");
			hidePath("btn_group/menu_bg_mc");
			hidePath("btn_group/bg_mc");
			hidePath("btn_group/base_mc");
		}
		PoyoBridge::CallGuest(ctx, kVaLumenMcDtor, rootHandleVa, 2u);

		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
	}

	static void CancelMenuViewDecisionAndFade(PoyoBridge::GuestHookContext& ctx, uint32_t viewThis) noexcept
	{
		// Clear MenuViewBase::pendingActionId (+0x138) and reset MenuLayoutController back to its
		// exact active idle input state (0x0299F7A0, verified from 0x0299FAB8-0x0299FAD4).
		// Must clear ctrl+72 (isFinished), ctrl+73 (isCancelling), AND ctrl+74 (isDecided)
		// so MenuViewBase::update does not mistake (72=1, 74=0) for a B-cancel!
		WriteBE32(viewThis + 0x138u, 0u);
		const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
		if (ctrl >= 0x10000000u && memory_isAddressRangeAccessible(ctrl + 100u, 4u))
		{
			WriteU8(ctrl + 72u, 0u);
			WriteU8(ctrl + 73u, 0u);
			WriteU8(ctrl + 74u, 0u);
			WriteBE16(ctrl + 92u, 0u);
			WriteBE16(ctrl + 94u, 0xFFFFu);
			WriteBE32(ctrl + 96u, 0x0299F7A0u);
		}
		// Belt-and-suspenders: if MenuViewBase::update (0x029ABE7C) already started FadeManager::StartFadeOut
		// (0x03023B18 -> state=1) on a scene-transition tile like Internet Options, cancel it immediately
		// via FadeManager::StartFadeInImmediate (0x03023AE8 -> state=0) so the screen never stays black.
		constexpr uint32_t kVaFadeManagerPtr = 0x102F704Cu;
		constexpr uint32_t kVaFadeManagerFadeInImmediate = 0x03023AE8u;
		if (memory_isAddressRangeAccessible(kVaFadeManagerPtr, 4u))
		{
			const uint32_t fadeMgr = ReadBE32(kVaFadeManagerPtr);
			if (fadeMgr >= 0x10000000u && memory_isAddressRangeAccessible(fadeMgr + 12u, 4u) &&
			    ReadBE32(fadeMgr + 8u) == 1u)
			{
				const uint32_t sr3 = ctx.gpr[3];
				const uint32_t sr4 = ctx.gpr[4];
				const uint32_t sr5 = ctx.gpr[5];
				const uint32_t sr6 = ctx.gpr[6];
				PoyoBridge::CallGuest(ctx, kVaFadeManagerFadeInImmediate, fadeMgr);
				ctx.gpr[3] = sr3;
				ctx.gpr[4] = sr4;
				ctx.gpr[5] = sr5;
				ctx.gpr[6] = sr6;
			}
		}
	}

	bool ShouldKeepMenuOpenOnClick(uint32_t vtable, uint32_t globalButtonId) noexcept;
	bool TryHandleInPlaceMenuDecision(PoyoBridge::GuestHookContext& ctx,
	                                  uint32_t viewThis,
	                                  uint32_t vtable,
	                                  uint32_t slot,
	                                  uint32_t buttonCount,
	                                  uint32_t globalButtonId,
	                                  uint32_t localActionId) noexcept;

	PoyoBridge::GuestHookAction HookMenuViewUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t viewThis = ctx.gpr[3];
		uint32_t vtbl = 0u;
		if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x54u, 4u))
		{
			vtbl = ReadBE32(viewThis + 0x54u);
			g_activeMenuViewVtbl.store(vtbl, std::memory_order_release);
		}
		if (vtbl == 0x1010F20Cu && !IsForGloryMode())
			HideDisabledWifiMenuTiles(ctx, viewThis);
		// Pre-intercept in-place/blocked A-decide clicks BEFORE MenuViewBase::update (0x029ABE5C..0x029ABE7C)
		// calls FadeManager::StartFadeOut (0x03023B18) on scene-transition tiles (e.g. Internet Options
		// btnId=18/19), preventing the screen from fading to permanent black while keeping the menu alive.
		if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x228u, 4u))
		{
			const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
			if (ctrl >= 0x10000000u && memory_isAddressRangeAccessible(ctrl + 75u, 1u) &&
			    ReadBE32(ctrl + 0x20u) <= 3u && ReadU8(ctrl + 72u) != 0u && ReadU8(ctrl + 74u) != 0u)
			{
				const uint32_t buttonCount = ReadBE32(viewThis + 0x144u);
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				const uint32_t slotPtr = PoyoBridge::CallGuest(ctx, 0x0299F514u, ctrl);
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				const uint32_t slot = (slotPtr >= 0x10000000u && memory_isAddressRangeAccessible(slotPtr, 4u))
					? (ReadBE32(slotPtr) & 0xFFu)
					: 0xFFu;
				const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
					? ReadBE32(viewThis + 0x1E8u + slot * 4u)
					: 0u;
				if (ShouldKeepMenuOpenOnClick(vtbl, globalButtonId))
				{
					const uint32_t localActionId = (slot < buttonCount && slot < 16u)
						? ReadBE32(viewThis + 0x148u + slot * 4u)
						: 0u;
					(void)TryHandleInPlaceMenuDecision(ctx, viewThis, vtbl, slot, buttonCount, globalButtonId, localActionId);
				}
			}
		}
		if (g_pendingMenuViewExit.exchange(false, std::memory_order_acq_rel))
		{
			if (viewThis >= 0x10000000u && memory_isAddressRangeAccessible(viewThis + 0x228u, 4))
			{
				const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
				if (ctrl >= 0x10000000u && memory_isAddressRangeAccessible(ctrl + 0x20u, 4) && ReadBE32(ctrl + 0x20u) <= 3u)
				{
					// Start the view's exit animation if it wasn't already closing (e.g. With Friends modal -> Create Room).
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					PoyoBridge::CallGuest(ctx, 0x029ABF58u, viewThis, 0u);
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
				}
			}
		}
		if (const uint32_t sfx = g_pendingCssSfx.exchange(0u, std::memory_order_acq_rel); sfx != 0u)
			PlayUiSfx(ctx, sfx);
		DrainAndPollNativePopup(ctx);
		(void)TryConsumePendingSceneReplace(ctx);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	bool ShouldKeepMenuOpenOnClick(uint32_t vtable, uint32_t globalButtonId) noexcept
	{
		{
			std::lock_guard lk(g_mtx);
			if (g_codePrompt != CodePromptKind::None)
				return true;
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			std::string gateNotice;
			const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
			if (ForGloryOnline::Extensions::EvaluateOnlineMenuButtonClick(vtable, globalButtonId, pol, gateNotice) ==
			    ForGloryOnline::Extensions::OnlineMenuClickOutcome::BlockedWithPopup)
			{
				return true;
			}
		}
#endif
		if (vtable == 0x1010F20Cu && (globalButtonId == 13u || IsDisabledOnlineButtonId(globalButtonId)))
			return true;
		if (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u))
		{
			std::string dummy;
			if (ShouldBlockOnlineMenuAction(dummy))
				return true;
		}
		return false;
	}

	PoyoBridge::GuestHookAction HookMenuSetActive(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// MenuViewBase::setActive(r3=viewThis, r4=activate) at 0x029ABF58.
		// When MenuViewBase::update detects A-decide (ctrl+74 != 0), it calls setActive(this, 0)
		// BEFORE calling onDecideSlot(0x029ABBE8), which slides tiles off-screen and tears down ctrl.
		// For buttons we handle in-place (With Friends -> modal, or disabled buttons), skip setActive(this, 0)
		// so the menu stays visible and alive with zero flicker!
		if (ctx.gpr[4] != 0u)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t viewThis = ctx.gpr[3];
		if (viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x228u, 4))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
		if (ctrl < 0x10000000u || !memory_isAddressRangeAccessible(ctrl + 74u, 1) || ReadU8(ctrl + 74u) == 0u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t vtable = ReadBE32(viewThis + 0x54u);
		const uint32_t buttonCount = ReadBE32(viewThis + 0x144u);
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t slotPtr = PoyoBridge::CallGuest(ctx, 0x0299F514u, ctrl);
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		const uint32_t slot = (slotPtr >= 0x10000000u && memory_isAddressRangeAccessible(slotPtr, 4))
			? (ReadBE32(slotPtr) & 0xFFu)
			: 0xFFu;
		const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
			? ReadBE32(viewThis + 0x1E8u + slot * 4u)
			: 0u;
		if (ShouldKeepMenuOpenOnClick(vtable, globalButtonId))
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	bool TryHandleInPlaceMenuDecision(PoyoBridge::GuestHookContext& ctx,
	                                  uint32_t viewThis,
	                                  uint32_t vtable,
	                                  uint32_t slot,
	                                  uint32_t buttonCount,
	                                  uint32_t globalButtonId,
	                                  uint32_t localActionId) noexcept
	{
		std::string curScene = GetCurrentSceneName();
		cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuViewBase::onDecideSlot(scene='{}', vtbl=0x{:08x}, btnId={}, actionId={}, slot={}/{})",
			curScene, vtable, globalButtonId, localActionId, slot, buttonCount);

		// Ignore underlying menu clicks while a BrawlOnline modal prompt is open.
		{
			std::lock_guard lk(g_mtx);
			if (g_codePrompt != CodePromptKind::None)
			{
				CancelMenuViewDecisionAndFade(ctx, viewThis);
				return true;
			}
		}

		// 1. 4Glory Wave 1 queue gate (in-place Ranked denial when FORGLORY_RANKED_ENABLED != 1,
		//    mod public-queue gate, and retail "Coming soon!" dead-tile notice popups with zero softlock).
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			std::string gateNotice;
			const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
			if (ForGloryOnline::Extensions::EvaluateOnlineMenuButtonClick(vtable, globalButtonId, pol, gateNotice) ==
			    ForGloryOnline::Extensions::OnlineMenuClickOutcome::BlockedWithPopup)
			{
				CancelMenuViewDecisionAndFade(ctx, viewThis);
				g_pendingCssSfx.store(3u, std::memory_order_release);
				QueueNativePopup(0u, gateNotice, 0u, NativePopupPurpose::OnlineMenuNotice);
				{
					std::lock_guard lk(g_mtx);
					++g_disabledBtnBlockHits;
					g_onlineMenuBlockedNotice = true;
					g_onlineMenuBannerText = gateNotice;
					g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				}
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] 4Glory in-place menu gate blocked vtbl=0x{:08x} btnId={}: {}",
					vtable, globalButtonId, gateNotice);
				return true;
			}
		}
#endif

		// 1b. Block disabled/non-working options on MenuViewWifiScene (Conquest, Tourney, Spectate, Internet Options, Share).
		if (vtable == 0x1010F20Cu && IsDisabledOnlineButtonId(globalButtonId))
		{
			CancelMenuViewDecisionAndFade(ctx, viewThis);
			{
				std::lock_guard lk(g_mtx);
				++g_disabledBtnBlockHits;
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked disabled Online button btnId={} on MenuViewWifiScene", globalButtonId);
			return true;
		}

		// 2. With Friends (btnId=13 on MenuViewWifiScene): skip unnecessary "One Player / Two Players"
		//    AND dead Wii U Friend List -> open BrawlOnline With Friends selector (Direct 1v1 / Create Room / Join Room).
		if (vtable == 0x1010F20Cu && globalButtonId == 13u)
		{
			CancelMenuViewDecisionAndFade(ctx, viewThis);
			std::string blockBanner;
			if (ShouldBlockOnlineMenuAction(blockBanner))
			{
				g_pendingCssSfx.store(3u, std::memory_order_release);
				QueueNativePopup(0u, blockBanner, 0u, NativePopupPurpose::OnlineMenuNotice);
				std::lock_guard lk(g_mtx);
				g_onlineMenuBlockedNotice = true;
				g_onlineMenuBannerText = blockBanner;
				g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked With Friends (btnId=13): {}", blockBanner);
				return true;
			}
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends (btnId=13) -> opening {} With Friends menu (Direct 1v1 / Create Room / Join Room)", BrandName());
			OpenCodePrompt(CodePromptKind::WithFriendsMenu);
			return true;
		}

		// 3/4 blocked-login in-place check for For Fun (btnId=23) / For Glory (btnId=24)
		if (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u))
		{
			std::string blockBanner;
			if (ShouldBlockOnlineMenuAction(blockBanner))
			{
				CancelMenuViewDecisionAndFade(ctx, viewThis);
				g_pendingCssSfx.store(3u, std::memory_order_release);
				QueueNativePopup(0u, blockBanner, 0u, NativePopupPurpose::OnlineMenuNotice);
				std::lock_guard lk(g_mtx);
				g_onlineMenuBlockedNotice = true;
				g_onlineMenuBannerText = blockBanner;
				g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Blocked Online queue button (btnId={}): {}", globalButtonId, blockBanner);
				return true;
			}
		}

		return false;
	}

	PoyoBridge::GuestHookAction HookMenuDecideSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t viewThis = ctx.gpr[3];
		const uint32_t slot = ctx.gpr[4];
		if (viewThis < 0x10000000u || !memory_isAddressRangeAccessible(viewThis + 0x1E8u, 64))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t vtable = ReadBE32(viewThis + 0x54u);
		const uint32_t buttonCount = ReadBE32(viewThis + 0x144u);
		const uint32_t globalButtonId = (slot < buttonCount && slot < 16u)
			? ReadBE32(viewThis + 0x1E8u + slot * 4u)
			: 0u;
		const uint32_t localActionId = (slot < buttonCount && slot < 16u)
			? ReadBE32(viewThis + 0x148u + slot * 4u)
			: 0u;

		if (TryHandleInPlaceMenuDecision(ctx, viewThis, vtable, slot, buttonCount, globalButtonId, localActionId))
			return PoyoBridge::GuestHookAction::Return;

		auto cancelWithoutReopen = [&]() {
			WriteBE32(viewThis + 0x138u, 0u);
			const uint32_t ctrl = ReadBE32(viewThis + 0x228u);
			if (ctrl >= 0x10000000u)
			{
				WriteU8(ctrl + 72u, 0u);
				WriteU8(ctrl + 73u, 0u);
				WriteU8(ctrl + 74u, 0u);
			}
		};

		// 3. With Anyone -> For Fun (btnId=23 on MenuViewWifiOtherScene, vtbl=0x1010F05C):
		//    Skip unnecessary Smash / Team Smash sub-screen -> jump IMMEDIATELY to Unranked 1v1 CSS (IDLE until START)!
		if (vtable == 0x1010F05Cu && globalButtonId == 23u)
		{
			cancelWithoutReopen();
			WriteBE32(kVaGlobalModeId, 0x01u);
			{
				std::lock_guard lk(g_mtx);
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_roomLocalReady = false;
				g_inRoomSessionMode = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
				g_activeConnectCode.clear();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
				g_cssLastSearchSecRendered = UINT32_MAX;
			}
			EnsureBrawlOnlineCoreInit();
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] For Fun (btnId=23) -> jumping IMMEDIATELY to {} Unranked 1v1 CSS (idle; press START to search)", BrandName());
			ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
			return PoyoBridge::GuestHookAction::Return;
		}

		// 4. With Anyone -> For Glory (btnId=24 on MenuViewWifiOtherScene, vtbl=0x1010F05C):
		//    Skip unnecessary Smash / Team Smash / 1-on-1 / Records sub-screen -> jump IMMEDIATELY to Ranked 1v1 CSS (IDLE until START)!
		if (vtable == 0x1010F05Cu && globalButtonId == 24u)
		{
			cancelWithoutReopen();
			WriteBE32(kVaGlobalModeId, 0x01u);
			{
				std::lock_guard lk(g_mtx);
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_roomLocalReady = false;
				g_inRoomSessionMode = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Ranked;
				g_activeConnectCode.clear();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
				g_cssLastSearchSecRendered = UINT32_MAX;
			}
			EnsureBrawlOnlineCoreInit();
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] For Glory (btnId=24) -> jumping IMMEDIATELY to {} Ranked 1v1 CSS (idle; press START to search)", BrandName());
			ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
			return PoyoBridge::GuestHookAction::Return;
		}

		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookBootSeqEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t bootSeq = ctx.gpr[3];
		if (g_bootToOnlinePending.load(std::memory_order_acquire) &&
		    bootSeq >= 0x10000000u && memory_isAddressRangeAccessible(bootSeq + 0x8Cu, 4u))
		{
			const uint32_t st = ReadBE32(bootSeq + 0x8Cu);
			if (st == 5u) // State 5 = BootViewNetworkConfirmScene (SpotPass prompt)
			{
				WriteBE32(bootSeq + 0x8Cu, 6u);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: skipped SpotPass prompt (BootSequenceScene state 5 -> 6)");
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMenuButtonOpenView(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		EnsureMenuCommonFullModeIfNeeded(ctx);
		if (g_bootToOnlineWantWifiView.load(std::memory_order_acquire) && ctx.gpr[4] == 0u)
		{
			g_bootToOnlineWantWifiView.store(false, std::memory_order_release);
			ctx.gpr[4] = 2u; // MenuViewWifiScene (Online: With Friends / With Anyone)
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: opening MenuViewWifiScene (viewId=2) directly");
		}
		g_activeMenuViewId.store(static_cast<int32_t>(ctx.gpr[4]), std::memory_order_release);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


} // namespace Smash4Online::Detail
