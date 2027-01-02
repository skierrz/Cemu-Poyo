#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/Online/Smash4/Smash4Replay.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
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
		const uint32_t menuBtnSeq = ctx.gpr[3];
		if (menuBtnSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuBtnSeq + 0x94u, 4u))
		{
			const int32_t liveViewId = static_cast<int32_t>(ReadBE32(menuBtnSeq + 0x90u));
			if (liveViewId >= 0 && liveViewId < 32)
				g_activeMenuViewId.store(liveViewId, std::memory_order_release);
		}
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
#if defined(ENABLE_4GLORY_PLUGIN)
			// MenuButtonSequenceScene is never an offline CSS scene: unconditionally reset cached
			// offline Mii Specials overrides when backing out to Main Menu (independent of g_wasOnCss,
			// which is only set by Online CSS), so overrides never leak into Events/Orders/Mii Test.
			if (!g_onlineCssSession)
				ResetAllOfflineCssMiiSpecialsLocked();
#endif
		}
		if (menuBtnSeq >= 0x10000000u &&
		    g_sceneReplaceFadeState.restoreMenuBgmOnCssPush.load(std::memory_order_acquire))
		{
			EnsureMenuBgmRestoredIfNeeded(ctx);
		}
		// After MenuButtonSequenceScene::switchView(kMenuViewIdOnlineWifi) finishes its async
		// load (state 0x029AD518 -> 0x029AD050 commits +0x90=2, +0x94=-1 and restores update
		// handler 0x029AD320), run retail FadeInFast (0x03023ACC) to match openView (0x029ACE38)
		// so MenuViewWifiScene fades in cleanly from solid black and MenuViewBase::update accepts input.
		if (g_onlineMenuTransitionState.fadeInAfterWifiViewSwitch.load(std::memory_order_acquire) &&
		    menuBtnSeq >= 0x10000000u &&
		    memory_isAddressRangeAccessible(menuBtnSeq + 0x90u, 8u))
		{
			const uint32_t curViewId = ReadBE32(menuBtnSeq + 0x90u);
			const uint32_t pendingViewId = ReadBE32(menuBtnSeq + 0x94u);
			if (ShouldRunWifiViewSwitchFadeIn(true, curViewId, pendingViewId, kMenuViewIdOnlineWifi))
			{
				g_onlineMenuTransitionState.fadeInAfterWifiViewSwitch.store(false, std::memory_order_release);
				StartRetailFadeInFastIfDark(ctx);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuViewWifiScene ready after switchView -> retail FadeInFast");
			}
		}
		// After the player confirms the native "Connect to 4Glory?" Yes/No dialog on Main Menu,
		// switch natively from MenuViewMainScene (viewId=0) -> MenuViewWifiScene (viewId=2).
		if (g_onlineMenuTransitionState.switchMenuToWifiView.exchange(false, std::memory_order_acq_rel))
		{
			if (g_hasMenuBtnSwitchView && menuBtnSeq >= 0x10000000u &&
			    memory_isAddressRangeAccessible(menuBtnSeq + 0xA8u, 4u))
			{
				g_onlineMenuTransitionState.fadeInAfterWifiViewSwitch.store(true, std::memory_order_release);
				const uint32_t sr3 = ctx.gpr[3];
				const uint32_t sr4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaMenuButtonSwitchView, menuBtnSeq, kMenuViewIdOnlineWifi);
				ctx.gpr[3] = sr3;
				ctx.gpr[4] = sr4;
				g_activeMenuViewId.store(static_cast<int32_t>(kMenuViewIdOnlineWifi), std::memory_order_release);
				g_activeMenuViewVtbl.store(kVtblMenuViewWifi, std::memory_order_release);
				(void)SyncActiveLocalPadFromRetailUiPadManager();
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuButtonSequenceScene::switchView -> MenuViewWifiScene (viewId=2)");
				return PoyoBridge::GuestHookAction::RunOriginal;
			}
			g_returnToOnlineMenuOnExit.store(true, std::memory_order_release);
			g_pendingReplaceSceneNameVa.store(kVaMenuSequenceSceneName, std::memory_order_release);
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
			if (menuBtnSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuBtnSeq + 168u, 4))
			{
				{
					std::lock_guard lk(g_mtx);
					g_cssEntryLifecycle.ArmEntry(Rollback::GetBootSwapCount());
					g_wasOnCss = false;
					g_cssExitingToMenu = false;
				}
				g_returnToOnlineMenuOnExit.store(false, std::memory_order_release);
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
		const uint32_t menuSeq = ctx.gpr[3];
		if (g_pendingMenuSeqToCss.exchange(false, std::memory_order_acq_rel))
		{
			if (menuSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuSeq + 140u, 4))
			{
				g_pendingMenuViewExit.store(false, std::memory_order_release);
				g_returnToOnlineMenuOnExit.store(false, std::memory_order_release);
				{
					std::lock_guard lk(g_mtx);
					g_cssEntryLifecycle.OnMenuSeqExecuteTransitionMode35(Rollback::GetBootSwapCount());
					g_wasOnCss = false;
					g_onCssLive = false;
					g_cssExitingToMenu = false;
					g_currentScene = "MeleeLocalSequenceScene";
				}
				WriteBE32(menuSeq + 140u, kMenuSeqModeMeleeLocalCss);
				(void)SyncActiveLocalPadFromRetailUiPadManager();
				// ApplyOnlineCssRulesAndAutoJoin calls SaveOfflineRulesIfNeeded() BEFORE writing
				// kVaGlobalModeId=0x01 so the saved offline globalMode is never polluted to 0x01.
				ApplyOnlineCssRulesAndAutoJoin(true);
				UpdateOnlineCssMsbtOverrides();
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] MenuSequenceScene::executeTransition -> native Online CSS handoff (mode=35, competitive rules + P1 auto-join)");
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}
		// When exiting Online CSS (0x020523B8 / room reject), retail MenuSequenceScene::onEnter
		// (0x02C84234) maps prevScene=="MeleeLocalSequenceScene" -> mode=3 (Local Smash).
		// Redirect cleanly to mode=4 (MenuViewWifiScene) so Online CSS ALWAYS returns to the
		// working native 4Glory Online menu rather than Local Smash!
		if (g_returnToOnlineMenuOnExit.load(std::memory_order_acquire) &&
		    menuSeq >= 0x10000000u && memory_isAddressRangeAccessible(menuSeq + 140u, 4))
		{
			const uint32_t curMode = ReadBE32(menuSeq + 140u);
			const uint32_t nextMode = ResolveMenuSeqReturnMode(curMode, true);
			if (nextMode != curMode)
			{
				WriteBE32(menuSeq + 140u, nextMode);
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] MenuSequenceScene::executeTransition -> Online CSS return redirect (mode {} -> {} -> MenuViewWifiScene)",
					curMode, nextMode);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void ClearStuckFadeOutIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		// USA v304 FadeManager singleton (0x102F704C), FadeImmediate(mgr, state=0) (0x03023C08),
		// and FinishImmediate (0x03023BD0 -> ResetCapture 0x03023B50):
		// MeleePause::State_LrasDone (0x02FC6300) fades to solid white (+0x08/+0x1C), and
		// State5_ReturnToCSS (0x0217740C) / result teardown can leave captured-framebuffer overlay
		// flags (+0x2C..+0x30) armed, rendering a frozen end-match frame on top of CSS.
		// NOTE: Never call 0x03023AE8 (FadeInSlow, 1.0s/60f) here; 0x03023C08(mgr, 0) is retail
		// FadeImmediate(FadeIn) which resets state=0, isFinished=1, alpha=0.0f, and capture flags.
		if (!memory_isAddressRangeAccessible(kVaFadeManagerGlobalPtr, 4u))
			return;
		const uint32_t fadeMgr = ReadBE32(kVaFadeManagerGlobalPtr);
		if (fadeMgr < 0x10000000u || !memory_isAddressRangeAccessible(fadeMgr, 0x34u))
			return;
		const uint8_t isFinished = ReadU8(fadeMgr + 0x00u);
		const uint32_t state = ReadBE32(fadeMgr + 0x08u);
		const uint32_t alphaBits = ReadBE32(fadeMgr + 0x1Cu);
		float alpha = 0.0f;
		std::memcpy(&alpha, &alphaBits, sizeof(alpha));
		const uint8_t capFade = ReadU8(fadeMgr + 0x2Cu);
		const uint8_t capTex0 = ReadU8(fadeMgr + 0x2Du);
		const uint8_t capTex1 = ReadU8(fadeMgr + 0x2Eu);
		const uint8_t capFlag0 = ReadU8(fadeMgr + 0x2Fu);
		const uint8_t capFlag1 = ReadU8(fadeMgr + 0x30u);
		if (ShouldClearStuckFadeManager(isFinished, state, alpha, capFade, capTex0, capTex1, capFlag0, capFlag1))
		{
			const uint32_t sr3 = ctx.gpr[3];
			const uint32_t sr4 = ctx.gpr[4];
			const uint32_t sr5 = ctx.gpr[5];
			const uint32_t sr6 = ctx.gpr[6];
			if (g_hasFadeMgrFadeImmediate)
			{
				PoyoBridge::CallGuest(ctx, kVaFadeManagerFadeImmediate, fadeMgr, 0u);
			}
			else if (g_hasFadeMgrFinishImmediate)
			{
				if (IsGuestWritable(fadeMgr + 0x08u, 4u))
					WriteBE32(fadeMgr + 0x08u, 0u);
				PoyoBridge::CallGuest(ctx, kVaFadeManagerFinishImmediate, fadeMgr);
			}
			ctx.gpr[3] = sr3;
			ctx.gpr[4] = sr4;
			ctx.gpr[5] = sr5;
			ctx.gpr[6] = sr6;
			// Defensively clear alpha, capture-fade progress, and fullscreen captured-framebuffer
			// flags so no stale white curtain or end-match capture frame can linger over CSS.
			if (IsGuestWritable(fadeMgr, 0x34u))
			{
				WriteBE32(fadeMgr + 0x1Cu, 0u); // alpha = 0.0f
				WriteBE32(fadeMgr + 0x28u, 0u); // captureFade = 0.0f
				WriteU8(fadeMgr + 0x2Cu, 0u);
				WriteU8(fadeMgr + 0x2Du, 0u);
				WriteU8(fadeMgr + 0x2Eu, 0u);
				WriteU8(fadeMgr + 0x2Fu, 0u);
				WriteU8(fadeMgr + 0x30u, 0u);
			}
			cemuLog_log(LogType::Force,
				"[Smash4OnlineUI] Cleared stuck FadeManager state (mgr=0x{:08x} isFinished={} state={} alpha={:.2f} cap=[{},{},{},{},{}])",
				fadeMgr, static_cast<unsigned>(isFinished), state, alpha,
				static_cast<unsigned>(capFade), static_cast<unsigned>(capTex0),
				static_cast<unsigned>(capTex1), static_cast<unsigned>(capFlag0),
				static_cast<unsigned>(capFlag1));
		}
	}

	void StartRetailFadeInFastIfDark(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		if (!memory_isAddressRangeAccessible(kVaFadeManagerGlobalPtr, 4u))
			return;
		const uint32_t fadeMgr = ReadBE32(kVaFadeManagerGlobalPtr);
		if (fadeMgr < 0x10000000u || !memory_isAddressRangeAccessible(fadeMgr, 0x20u))
			return;
		const uint32_t state = ReadBE32(fadeMgr + 0x08u);
		const uint32_t alphaBits = ReadBE32(fadeMgr + 0x1Cu);
		float alpha = 0.0f;
		std::memcpy(&alpha, &alphaBits, sizeof(alpha));
		if (state == 0u && std::isfinite(alpha) && alpha <= 0.0f)
			return;
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		const uint32_t sr5 = ctx.gpr[5];
		const uint32_t sr6 = ctx.gpr[6];
		if (g_hasFadeMgrFadeInFast && state == 1u)
			PoyoBridge::CallGuest(ctx, kVaFadeManagerFadeInFast, fadeMgr);
		else if (g_hasFadeMgrFadeImmediate)
			PoyoBridge::CallGuest(ctx, kVaFadeManagerFadeImmediate, fadeMgr, 0u);
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
	}

	void ForceCloseStuckBattlePopupNoCtx() noexcept
	{
		if (Rollback::IsResimulating() || !g_hasPopupManagerForceClose)
			return;
		if (!memory_isAddressRangeAccessible(kVaPopupManagerPtr, 4u))
			return;
		const uint32_t popupMgr = ReadBE32(kVaPopupManagerPtr);
		if (popupMgr < 0x10000000u || !IsGuestWritable(popupMgr, kPopupManagerForceCloseFlagOff + 1u))
			return;
		const uint32_t popupState = ReadBE32(popupMgr + kPopupManagerStateOff);
		const uint8_t closeHard = ReadU8(popupMgr + kPopupManagerForceCloseFlagOff);
		if (!ShouldForceCloseStuckBattlePopup(popupState, closeHard, g_nativePopupOpen.load(std::memory_order_acquire)))
			return;
		const uint32_t popupType = ReadBE32(popupMgr + kPopupManagerTypeOff);
		// Exact byte-equivalent of USA v304 PopupManager::ForceClose (0x02882250):
		// sets +0xAF1 = 1 so PopupManager::Update closes the battle dialog silently.
		WriteU8(popupMgr + kPopupManagerForceCloseFlagOff, 1u);
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] Armed silent close on active PopupManager battle dialog (mgr=0x{:08x} state={} type={})",
			popupMgr, popupState, popupType);
	}

	void ClearStuckBattlePopupIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		if (Rollback::IsResimulating() || !g_hasPopupManagerForceClose)
			return;
		if (!memory_isAddressRangeAccessible(kVaPopupManagerPtr, 4u))
			return;
		const uint32_t popupMgr = ReadBE32(kVaPopupManagerPtr);
		const bool popupLive =
			(popupMgr >= 0x10000000u && memory_isAddressRangeAccessible(popupMgr, kPopupManagerForceCloseFlagOff + 1u));
		if (!popupLive)
			return;
		const uint32_t popupState = ReadBE32(popupMgr + kPopupManagerStateOff);
		const uint8_t closeHard = ReadU8(popupMgr + kPopupManagerForceCloseFlagOff);
		const auto plan = ResolveBattleAbortUiCleanup(
			/*isResimulating=*/false, /*inActiveBattleScene=*/false,
			/*hasBattleHudClosePause=*/false, /*battleHudLive=*/false,
			kPauseMenuInactiveState, 0xFFFFFFFFu,
			g_hasPopupManagerForceClose, popupLive, popupState, closeHard,
			g_nativePopupOpen.load(std::memory_order_acquire));
		if (!plan.forceClosePopupMgr)
			return;
		const uint32_t popupType = ReadBE32(popupMgr + kPopupManagerTypeOff);
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		const uint32_t sr5 = ctx.gpr[5];
		const uint32_t sr6 = ctx.gpr[6];
		PoyoBridge::CallGuest(ctx, kVaPopupManagerForceClose, popupMgr);
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] Force-closed stuck PopupManager battle dialog (mgr=0x{:08x} state={} type={})",
			popupMgr, popupState, popupType);
	}

	void ClearActiveBattlePauseAndPopupIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		if (Rollback::IsResimulating())
			return;

		uint32_t battleHud = 0u;
		uint32_t pauseMenu = 0u;
		uint32_t curState = kPauseMenuInactiveState;
		uint32_t nextState = 0xFFFFFFFFu;
		bool battleHudLive = false;
		if (g_hasBattleHudClosePause && memory_isAddressRangeAccessible(kVaBattleHudPtr, 4u))
		{
			battleHud = ReadBE32(kVaBattleHudPtr);
			if (battleHud >= 0x10000000u &&
			    memory_isAddressRangeAccessible(battleHud + kBattleHudVtableOff, 4u) &&
			    memory_isAddressRangeAccessible(battleHud + kBattleHudPauseMenuOff, 4u))
			{
				const uint32_t vtable = ReadBE32(battleHud + kBattleHudVtableOff);
				const bool vfnSlotAcc =
					vtable >= 0x10000000u &&
					memory_isAddressRangeAccessible(vtable + kBattleHudClosePauseVfnOff, 4u);
				const uint32_t vfnAddr = vfnSlotAcc ? ReadBE32(vtable + kBattleHudClosePauseVfnOff) : 0u;
				const bool vfnTargetAcc =
					vfnAddr >= 0x02000000u && memory_isAddressRangeAccessible(vfnAddr, 4u);
				pauseMenu = ReadBE32(battleHud + kBattleHudPauseMenuOff);
				if (IsBattleHudClosePauseVtableValid(vtable, vfnSlotAcc, vfnAddr, vfnTargetAcc) &&
				    pauseMenu >= 0x10000000u &&
				    memory_isAddressRangeAccessible(pauseMenu + kPauseMenuStateCurOff, 12u))
				{
					curState = ReadBE32(pauseMenu + kPauseMenuStateCurOff);
					nextState = ReadBE32(pauseMenu + kPauseMenuStateNextOff);
					battleHudLive = true;
				}
			}
		}

		uint32_t popupMgr = 0u;
		uint32_t popupState = 0u;
		uint8_t closeHard = 0u;
		bool popupLive = false;
		if (g_hasPopupManagerForceClose && memory_isAddressRangeAccessible(kVaPopupManagerPtr, 4u))
		{
			popupMgr = ReadBE32(kVaPopupManagerPtr);
			if (popupMgr >= 0x10000000u && memory_isAddressRangeAccessible(popupMgr, kPopupManagerForceCloseFlagOff + 1u))
			{
				popupState = ReadBE32(popupMgr + kPopupManagerStateOff);
				closeHard = ReadU8(popupMgr + kPopupManagerForceCloseFlagOff);
				popupLive = true;
			}
		}

		const auto plan = ResolveBattleAbortUiCleanup(
			/*isResimulating=*/false, /*inActiveBattleScene=*/true,
			g_hasBattleHudClosePause, battleHudLive, curState, nextState,
			g_hasPopupManagerForceClose, popupLive, popupState, closeHard,
			g_nativePopupOpen.load(std::memory_order_acquire));

		if (plan.closeBattleHudPause)
		{
			const uint32_t sr3 = ctx.gpr[3];
			const uint32_t sr4 = ctx.gpr[4];
			const uint32_t sr5 = ctx.gpr[5];
			const uint32_t sr6 = ctx.gpr[6];
			PoyoBridge::CallGuest(ctx, kVaBattleHudClosePause, battleHud);
			ctx.gpr[3] = sr3;
			ctx.gpr[4] = sr4;
			ctx.gpr[5] = sr5;
			ctx.gpr[6] = sr6;
			cemuLog_log(LogType::Force,
				"[Smash4OnlineUI] Closed active BattleHud/PauseMenu on match abort (hud=0x{:08x} pauseMenu=0x{:08x} curState={} nextState={})",
				battleHud, pauseMenu, curState, nextState);
		}
		if (plan.forceClosePopupMgr)
		{
			ClearStuckBattlePopupIfNeeded(ctx);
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

	void EnsureMenuBgmRestoredIfNeeded(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		// When DirectSceneReplaceToCss (or abort-return fallback) tears down MeleeScene via
		// SceneReplace directly to MeleeLocalSequenceScene, retail State5_ReturnToCSS
		// (0x02177420..0x0217743C) is bypassed, leaving CSS menu BGM permanently silent (#321).
		// Execute the exact two retail State5_ReturnToCSS SoundMgr calls once PushCSS completes.
		if (!g_sceneReplaceFadeState.restoreMenuBgmOnCssPush.exchange(false, std::memory_order_acq_rel))
			return;
		if (!g_hasSoundMgrSetMenuBgmFlag || !g_hasSoundMgrPlayBgmGroup)
			return;
		if (!memory_isAddressRangeAccessible(kVaSoundMgrPtr, 4u))
			return;
		const uint32_t soundMgr = ReadBE32(kVaSoundMgrPtr);
		if (soundMgr < 0x10000000u || !memory_isAddressRangeAccessible(soundMgr, 4u))
			return;
		const uint32_t soundInner = ReadBE32(soundMgr);
		if (soundInner < 0x10000000u)
			return;
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		const uint32_t sr5 = ctx.gpr[5];
		const uint32_t sr6 = ctx.gpr[6];
		PoyoBridge::CallGuest(ctx, kVaSoundMgrSetMenuBgmFlag, soundMgr, 1u);
		PoyoBridge::CallGuest(ctx, kVaSoundMgrPlayBgmGroup, soundMgr, kVaMenuBgmName);
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] Restored CSS menu BGM via SoundMgr::PlayBgmGroup('Menu') after SceneReplace (mgr=0x{:08x})",
			soundMgr);
	}

	void StopAllSoundSeBanksIfAvailable(PoyoBridge::GuestHookContext& ctx, const char* reason, bool unpauseIfPaused) noexcept
	{
		// Retail SoundSeMgr::StopAllBanks (0x031277D8 -> 0x03127774) iterates all 41 SE bank slots
		// and calls nusc::BankHandle::Stop(0x03672D0C, fadeMs=0) on every loaded bank without
		// touching BgmMgr (0x102F7050) or unloading banks. Stops in-flight battle/result announcer
		// lines in permanently resident snd_se_narration_common (groupMask 0x1) and Results/CSS-shared
		// snd_se_narration_characall* (groupMask 0x2400A) before returning to CSS.
		if (!g_hasSoundSeMgrStopAllBanks || Rollback::IsResimulating())
			return;
		if (!memory_isAddressRangeAccessible(kVaSoundSeMgrPtr, 4u))
			return;
		const uint32_t seMgr = ReadBE32(kVaSoundSeMgrPtr);
		if (seMgr < 0x10000000u || !memory_isAddressRangeAccessible(seMgr, 4u))
			return;
		const uint32_t seInner = ReadBE32(seMgr);
		if (seInner < 0x10000000u)
			return;
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		const uint32_t sr5 = ctx.gpr[5];
		const uint32_t sr6 = ctx.gpr[6];
		// Mark internal so Smash4AudioRollback::HookNuscStop never intercepts/defers match-exit stops.
		Smash4AudioRollback::EnterInternalCall();
		PoyoBridge::CallGuest(ctx, kVaSoundSeMgrStopAllBanks, seMgr);
		// Always unpause AFTER stopping all banks so paused battle voices are killed silently
		// and CSS UI SFX cannot remain muted if SceneReplace bypassed State 0x70 (0x02FF5EF0).
		if (unpauseIfPaused && g_hasSoundSeMgrUnpauseAll &&
		    memory_isAddressRangeAccessible(seInner + kSoundSeMgrPausedFlagOff, 1u) &&
		    ReadU8(seInner + kSoundSeMgrPausedFlagOff) != 0u)
		{
			PoyoBridge::CallGuest(ctx, kVaSoundSeMgrUnpauseAll, seMgr);
		}
		Smash4AudioRollback::LeaveInternalCall();
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
		cemuLog_log(LogType::Force,
			"[Smash4Online] Stopped all SoundSeMgr banks via 0x031277D8 ({}, seMgr=0x{:08x})",
			reason ? reason : "match-exit", seMgr);
	}

	bool TryConsumePendingSceneReplace(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		const uint32_t peekVa = g_pendingReplaceSceneNameVa.load(std::memory_order_acquire);
		if (peekVa == 0)
			return false;
		uint32_t mgr = 0;
		std::string curScene;
		bool onCssLive = false;
		bool onlineCssSession = false;
		uint32_t cssF = 0u;
		{
			std::lock_guard lk(g_mtx);
			mgr = g_sceneMgrThis;
			curScene = g_currentScene;
			onCssLive = g_onCssLive;
			onlineCssSession = g_onlineCssSession;
			cssF = g_cssUpdateFrame;
		}
		// Let MenuButtonSequenceScene::update handle MenuButtonSequenceScene -> CSS natively (zero orange banner!).
		if (peekVa == kVaMeleeLocalSeqSceneName && curScene == "MenuButtonSequenceScene" &&
		    g_hasMenuBtnSeqUpdate && g_hasMenuSeqTransition)
			return false;

		// Wait for SceneManager transition quiescence (0x033B91D8 + mgr+0x28/0x159..0x15B) and
		// BattleResourceManager MultitaskEngine idle (*[0x102F9028]+0x80) BEFORE tearing down
		// any scene via replaceScene/resetAndReplaceScene (#586).
		const bool rejectClearFade = g_sceneReplaceFadeState.roomRejectFadeClear.load(std::memory_order_acquire);
		bool sceneMgrTransitionInFlight = false;
		if (mgr >= 0x01000000u &&
		    memory_isAddressRangeAccessible(mgr, kSceneManagerResetReplacePendingOff + 1u))
		{
			sceneMgrTransitionInFlight = IsSceneManagerTransitionInFlight(
				ReadBE32(mgr + kSceneManagerPendingReqCountOff),
				ReadBE32(mgr + kSceneManagerEnterDelayOff),
				ReadBE32(mgr + kSceneManagerExitDelayOff),
				ReadBE32(mgr + kSceneManagerTransitionOpOff),
				ReadU8(mgr + kSceneManagerReplacePendingOff),
				ReadU8(mgr + kSceneManagerPopPendingOff),
				ReadU8(mgr + kSceneManagerResetReplacePendingOff));
		}
		bool battleResMultitaskBusy = false;
		if (memory_isAddressRangeAccessible(kVaBattleResourceMgrPtr, 4u))
		{
			const uint32_t resMgr = ReadBE32(kVaBattleResourceMgrPtr);
			if (resMgr >= 0x10000000u &&
			    memory_isAddressRangeAccessible(
			        resMgr + kBattleResourceMgrMultitaskOff,
			        kMultitaskCurrentTaskOff + 4u))
			{
				const uint32_t meBase = resMgr + kBattleResourceMgrMultitaskOff;
				battleResMultitaskBusy = IsBattleResourceMultitaskBusy(
					ReadBE32(meBase + kMultitaskQueuedCountOff),
					ReadBE32(meBase + kMultitaskRunningCountOff),
					ReadBE32(meBase + kMultitaskCurrentTaskOff));
			}
		}
		if (ShouldDeferSceneReplaceForQuiescence(
		        curScene, onCssLive, cssF, rejectClearFade,
		        sceneMgrTransitionInFlight, battleResMultitaskBusy))
			return false;

		// Inspect SceneManager parent stack (mgr+0x38..0x3C) and active scene exiting flag
		// (mgr+0x44->+0x51) BEFORE consuming g_pendingReplaceSceneNameVa so a required stack
		// unwind defers cleanly until curSceneObj != 0 && isExiting == 0 (#346).
		const uint32_t sanitizedPeekVa = SanitizePendingSceneReplaceTargetVa(peekVa);
		bool hasStackedParentScenes = false;
		bool curSceneObjValid = false;
		bool currentSceneExiting = true;
		if (mgr >= 0x01000000u && memory_isAddressRangeAccessible(mgr, 0x48u))
		{
			const uint32_t stackBegin = ReadBE32(mgr + 0x38u);
			const uint32_t stackEnd = ReadBE32(mgr + 0x3Cu);
			hasStackedParentScenes = HasValidStackedParentScenes(stackBegin, stackEnd);
			const uint32_t curSceneObj = ReadBE32(mgr + 0x44u);
			if (curSceneObj >= 0x10000000u && memory_isAddressRangeAccessible(curSceneObj + 0x51u, 1u))
			{
				curSceneObjValid = true;
				currentSceneExiting = (ReadU8(curSceneObj + 0x51u) != 0u);
			}
		}
		const PendingSceneReplaceAction replaceAction = ResolvePendingSceneReplaceAction(
			curScene, sanitizedPeekVa, g_hasResetAndReplaceScene,
			hasStackedParentScenes, curSceneObjValid, currentSceneExiting);
		if (replaceAction == PendingSceneReplaceAction::Defer)
			return false;

		const uint32_t rawNextSceneVa = g_pendingReplaceSceneNameVa.exchange(0u, std::memory_order_acq_rel);
		if (rawNextSceneVa == 0)
			return false;
		const uint32_t nextSceneVa = SanitizePendingSceneReplaceTargetVa(rawNextSceneVa);
		const PendingSceneReplaceAction finalAction = (nextSceneVa == sanitizedPeekVa)
			? replaceAction
			: ResolvePendingSceneReplaceAction(
				curScene, nextSceneVa, g_hasResetAndReplaceScene,
				hasStackedParentScenes, curSceneObjValid, currentSceneExiting);
		if (finalAction == PendingSceneReplaceAction::Defer)
		{
			uint32_t expected = 0u;
			g_pendingReplaceSceneNameVa.compare_exchange_strong(
				expected, rawNextSceneVa, std::memory_order_acq_rel);
			return false;
		}
		const bool useResetAndReplace = (finalAction == PendingSceneReplaceAction::ResetAndReplace);
		if (ShouldArmMenuBgmRestoreOnSceneReplace(curScene, nextSceneVa))
			g_sceneReplaceFadeState.restoreMenuBgmOnCssPush.store(true, std::memory_order_release);

		// Clear live CSS widget handles before scene teardown so no hook touches dangling Lumen pointers.
		{
			std::lock_guard lk(g_mtx);
			g_cssSceneThis = 0u;
			ClearCssLumenWidgetCachesAndPickerLocked();
			g_cssLastPanelOccMask = 0xFFu;
			g_cssLastPanelClosedMask = 0xFFu;
			g_cssLastPanelHidePromptMask = 0xFFu;
			g_cssLastPanelWinVisMask = 0xFFu;
			g_cssLast1v1HideP2 = -1;
		}

		const uint32_t sceneReqVa = VaSceneReqScratch();
		const bool acc = sceneReqVa != 0u && memory_isAddressRangeAccessible(sceneReqVa, 72);
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] SceneReplace: mgr=0x{:08x} curScene='{}' hasSetName={} acc={} nextSceneVa=0x{:08x} stacked={} curObjValid={} exiting={} resetAndReplace={}",
			mgr, curScene, g_hasSceneReqSetName ? 1 : 0, acc ? 1 : 0, nextSceneVa,
			hasStackedParentScenes ? 1 : 0, curSceneObjValid ? 1 : 0, currentSceneExiting ? 1 : 0,
			useResetAndReplace ? 1 : 0);
		if (mgr >= 0x01000000u && g_hasSceneReqSetName && acc)
		{
			const bool leavingMeleeToCssOrMenu = ShouldCleanupBattlePopupOnSceneReplace(
				curScene, nextSceneVa == kVaMeleeLocalSeqSceneName || nextSceneVa == kVaMenuSequenceSceneName);
			if (ShouldStopAllSeBanksOnSceneReplace(curScene, nextSceneVa, Rollback::IsResimulating()))
			{
				StopAllSoundSeBanksIfAvailable(ctx, "sceneReplace", /*unpauseIfPaused=*/true);
				if (nextSceneVa == kVaMeleeLocalSeqSceneName)
				{
					g_sceneReplaceFadeState.stopAllSeBanksOnCssPush.store(true, std::memory_order_release);
					g_sceneReplaceFadeState.suppressCssEntryAnnouncer.store(true, std::memory_order_release);
				}
			}
			if (leavingMeleeToCssOrMenu)
			{
				ClearActiveBattlePauseAndPopupIfNeeded(ctx);
			}
			if (ShouldRestoreMenuCommonBeforeSceneReplace(nextSceneVa, useResetAndReplace))
				EnsureMenuCommonFullModeIfNeeded(ctx);
			if (onlineCssSession && nextSceneVa == kVaMeleeLocalSeqSceneName)
				WriteBE32(kVaGlobalModeId, 0x01u);
			uint8_t* reqPtr = memory_getPointerFromVirtualOffset(sceneReqVa);
			std::memset(reqPtr, 0, 72);
			const uint32_t savedR3 = ctx.gpr[3];
			const uint32_t savedR4 = ctx.gpr[4];
			PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, sceneReqVa, nextSceneVa);
			PoyoBridge::CallGuest(
				ctx,
				useResetAndReplace ? kVaSceneManagerResetAndReplaceScene : kVaSceneManagerReplaceScene,
				mgr,
				sceneReqVa);
			if (g_hasMenuTearDown && curScene == "MenuButtonSequenceScene")
				PoyoBridge::CallGuest(ctx, kVaMenuTearDown);
			ClearStuckFadeOutIfNeeded(ctx);
			if (leavingMeleeToCssOrMenu)
				ClearStuckBattlePopupIfNeeded(ctx);
			g_sceneReplaceFadeState.roomRejectFadeClear.store(false, std::memory_order_release);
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

	static void CancelMenuViewDecisionAndFade(
		PoyoBridge::GuestHookContext& ctx,
		uint32_t viewThis,
		MenuPopupFadePolicy fadePolicy = MenuPopupFadePolicy::ClearImmediate) noexcept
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
		// Handle FadeManager structurally without ever calling 0x03023AE8 (FadeInSlow, 1.0s/60f):
		// - HoldDarkBackdrop ("Connect to 4Glory?" from Main Menu): match retail WifiViewTopScene
		//   (0x022BD294) by letting/starting retail FadeOutFast (0x03023B18) fade to solid black
		//   and holding steady behind the PopupManager card until dismissal.
		// - ClearImmediate (in-menu popups/modals like With Friends, Coming soon!, notices):
		//   cancel MenuViewBase::update's unintended FadeOutFast instantaneously via retail
		//   FadeImmediate(fadeMgr, 0) (0x03023C08) so PopupManager's 0.8f dim / modal scrim
		//   holds rock-steady with zero black flash and zero 1-second fade-lighter drift.
		if (!memory_isAddressRangeAccessible(kVaFadeManagerGlobalPtr, 4u))
			return;
		const uint32_t fadeMgr = ReadBE32(kVaFadeManagerGlobalPtr);
		if (fadeMgr < 0x10000000u || !memory_isAddressRangeAccessible(fadeMgr, 0x20u))
			return;
		const uint32_t state = ReadBE32(fadeMgr + 0x08u);
		const uint32_t alphaBits = ReadBE32(fadeMgr + 0x1Cu);
		float alpha = 0.0f;
		std::memcpy(&alpha, &alphaBits, sizeof(alpha));
		const uint32_t sr3 = ctx.gpr[3];
		const uint32_t sr4 = ctx.gpr[4];
		const uint32_t sr5 = ctx.gpr[5];
		const uint32_t sr6 = ctx.gpr[6];
		if (fadePolicy == MenuPopupFadePolicy::HoldDarkBackdrop)
		{
			if (state != 1u && g_hasFadeMgrFadeOutFast)
				PoyoBridge::CallGuest(ctx, kVaFadeManagerFadeOutFast, fadeMgr);
		}
		else if (state != 0u || !std::isfinite(alpha) || alpha > 0.0f)
		{
			if (g_hasFadeMgrFadeImmediate)
			{
				PoyoBridge::CallGuest(ctx, kVaFadeManagerFadeImmediate, fadeMgr, 0u);
			}
			else if (g_hasFadeMgrFinishImmediate)
			{
				if (IsGuestWritable(fadeMgr + 0x08u, 4u))
					WriteBE32(fadeMgr + 0x08u, 0u);
				PoyoBridge::CallGuest(ctx, kVaFadeManagerFinishImmediate, fadeMgr);
			}
		}
		ctx.gpr[3] = sr3;
		ctx.gpr[4] = sr4;
		ctx.gpr[5] = sr5;
		ctx.gpr[6] = sr6;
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
			g_activeMenuViewThis.store(viewThis, std::memory_order_release);
			g_activeMenuViewVtbl.store(vtbl, std::memory_order_release);
			const int32_t prevViewId = g_activeMenuViewId.load(std::memory_order_acquire);
			const int32_t syncedViewId = SyncActiveMenuViewIdFromLiveVtbl(vtbl, prevViewId);
			if (syncedViewId != prevViewId)
				g_activeMenuViewId.store(syncedViewId, std::memory_order_release);
		}
		if (vtbl == 0x1010F20Cu && !IsForGloryMode())
			HideDisabledWifiMenuTiles(ctx, viewThis);
#if defined(ENABLE_4GLORY_PLUGIN)
		// Keep /v1/status (maintenance + minOnlineVersion) warm on Main/Online menus without touching
		// CoreBackend::g_mtx on every frame (throttled to every 10s here and 30s inside CoreBackend).
		if (IsForGloryMode() && (vtbl == 0x1010E208u || vtbl == 0x1010F20Cu || vtbl == 0x1010F05Cu))
		{
			static std::atomic<uint64_t> s_lastMenuStatusPollTick{ 0u };
			const uint64_t nowTick = static_cast<uint64_t>(
				std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now().time_since_epoch()).count());
			uint64_t prev = s_lastMenuStatusPollTick.load(std::memory_order_relaxed);
			if (prev == 0u || (nowTick >= prev && (nowTick - prev) >= 10000ull))
			{
				if (s_lastMenuStatusPollTick.compare_exchange_strong(prev, nowTick, std::memory_order_relaxed))
					ForGloryOnline::CoreBackend::RefreshServerStatusAsync(/*force=*/false);
			}
		}
#endif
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
		if (g_sceneReplaceFadeState.roomRejectFadeClear.exchange(false, std::memory_order_acq_rel))
			ClearStuckFadeOutIfNeeded(ctx);
		DrainAndPollNativePopup(ctx);
		if (g_onlineMenuTransitionState.openOnlineMenuFromMain.exchange(false, std::memory_order_acq_rel))
		{
			if (vtbl == kVtblMenuViewMain && viewThis >= 0x10000000u &&
			    memory_isAddressRangeAccessible(viewThis + 0x228u, 4u))
			{
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, 0x029ABF58u, viewThis, 0u);
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
			}
			g_onlineMenuTransitionState.switchMenuToWifiView.store(true, std::memory_order_release);
		}
		(void)TryConsumePendingSceneReplace(ctx);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	bool MaybePromptUpdateRequiredIfBlocked(bool allowRefresh) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!IsForGloryMode())
			return false;
		const State st = g_state.load(std::memory_order_acquire);
		bool pendingReenterSss = false;
		bool pendingBo3Next = false;
		bool charPickAct = false;
		bool postStrikeCpAct = false;
		{
			std::lock_guard lk(g_mtx);
			pendingReenterSss = g_pendingReenterStageSelectAfterCss;
			pendingBo3Next = g_pendingBo3NextGame;
			charPickAct = g_charPickActive;
			postStrikeCpAct = g_postStrikeCharPick.active;
		}
		const bool rankedUnfinished = BrawlOnlineCore::IsAvailable() && g_coreInited &&
		                              BrawlOnlineCore::RankedHasUnfinishedSet();
		const bool inActiveMatch = IsInActiveOnlineMatchOrSet(
			st,
			g_inMeleeScene.load(std::memory_order_acquire),
			g_inOnlineStageStrike.load(std::memory_order_acquire),
			g_pendingEnterStageSelect.load(std::memory_order_acquire),
			pendingReenterSss,
			pendingBo3Next,
			charPickAct,
			postStrikeCpAct,
			rankedUnfinished);
		if (inActiveMatch)
			return false;
		if (allowRefresh)
			ForGloryOnline::CoreBackend::RefreshServerStatusAsync(/*force=*/false);
		const auto info = ForGloryOnline::CoreBackend::GetUpdateRequiredInfo(/*inActiveMatch=*/false);
		if (!info.required)
			return false;
		const std::string body = ForGloryOnline::FormatUpdateRequiredPopupBody(
			info.requiredVersion, info.launchedViaLauncher);
		{
			std::lock_guard lk(g_mtx);
			g_pendingUpdateRequiredVersion = info.requiredVersion;
			g_onlineMenuBlockedNotice = true;
			g_onlineMenuBannerText = "4Glory update (v" + info.requiredVersion + ") required to play online.";
			g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
		}
		g_pendingCssSfx.store(3u, std::memory_order_release);
		if (info.launchedViaLauncher)
			QueueNativePopup(1u, body, 0u, NativePopupPurpose::UpdateRequiredConfirm);
		else
			QueueNativePopup(0u, body, 0u, NativePopupPurpose::UpdateRequiredNotice);
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] Update required before online entry (cur={} req={} launcher={})",
			info.currentVersion, info.requiredVersion, info.launchedViaLauncher ? 1 : 0);
		return true;
#else
		(void)allowRefresh;
		return false;
#endif
	}

	bool MaybePromptMaintenanceIfBlocked(bool allowRefresh) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!IsForGloryMode())
			return false;
		const State st = g_state.load(std::memory_order_acquire);
		bool pendingReenterSss = false;
		bool pendingBo3Next = false;
		bool charPickAct = false;
		bool postStrikeCpAct = false;
		{
			std::lock_guard lk(g_mtx);
			pendingReenterSss = g_pendingReenterStageSelectAfterCss;
			pendingBo3Next = g_pendingBo3NextGame;
			charPickAct = g_charPickActive;
			postStrikeCpAct = g_postStrikeCharPick.active;
		}
		const bool rankedUnfinished = BrawlOnlineCore::IsAvailable() && g_coreInited &&
		                              BrawlOnlineCore::RankedHasUnfinishedSet();
		const bool inActiveMatch = IsInActiveOnlineMatchOrSet(
			st,
			g_inMeleeScene.load(std::memory_order_acquire),
			g_inOnlineStageStrike.load(std::memory_order_acquire),
			g_pendingEnterStageSelect.load(std::memory_order_acquire),
			pendingReenterSss,
			pendingBo3Next,
			charPickAct,
			postStrikeCpAct,
			rankedUnfinished);
		if (inActiveMatch)
			return false;
		if (allowRefresh)
			ForGloryOnline::CoreBackend::RefreshServerStatusAsync(/*force=*/false);
		const auto info = ForGloryOnline::CoreBackend::GetServiceMaintenanceInfo(/*inActiveMatch=*/false);
		if (!info.active)
			return false;
		const std::string body = ForGloryOnline::FormatMaintenancePopupBody(info.message, info.eta);
		{
			std::lock_guard lk(g_mtx);
			g_onlineMenuBlockedNotice = true;
			g_onlineMenuBannerText = info.eta.empty()
				? "4Glory is undergoing temporary maintenance."
				: ("4Glory maintenance (ETA: " + info.eta + ")");
			g_onlineMenuBannerUntil = std::chrono::steady_clock::now() + std::chrono::seconds(4);
		}
		g_pendingCssSfx.store(3u, std::memory_order_release);
		QueueNativePopup(0u, body, 0u, NativePopupPurpose::OnlineMenuNotice);
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] Online entry blocked during service maintenance (eta='{}')",
			info.eta);
		return true;
#else
		(void)allowRefresh;
		return false;
#endif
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
			const bool inActiveMatch = g_inMeleeScene.load(std::memory_order_acquire);
			const auto maintInfo = ForGloryOnline::CoreBackend::GetServiceMaintenanceInfo(inActiveMatch);
			if (ForGloryOnline::ShouldBlockOnlineMenuActionForMaintenance(
				    maintInfo.active, inActiveMatch, vtable, globalButtonId))
			{
				return true;
			}
			if ((vtable == 0x1010F20Cu && (globalButtonId == 13u || globalButtonId == 14u)) ||
			    (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u)))
			{
				const auto info = ForGloryOnline::CoreBackend::GetUpdateRequiredInfo(inActiveMatch);
				if (info.required)
					return true;
			}
			std::string gateNotice;
			const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
			if (ForGloryOnline::Extensions::EvaluateOnlineMenuButtonClick(vtable, globalButtonId, pol, gateNotice) ==
			    ForGloryOnline::Extensions::OnlineMenuClickOutcome::BlockedWithPopup)
			{
				return true;
			}
		}
#endif
		if (ResolveMainMenuOnlineClickGate(
				vtable,
				globalButtonId,
				LaunchSettings::IsForGloryOfflineOnlyLaunch(),
				LaunchSettings::IsTrainingModpackLaunch()) != MainMenuOnlineClickGate::AllowNormalFlow ||
		    ResolveOnlineSubmenuClickGate(
				vtable,
				LaunchSettings::IsForGloryOfflineOnlyLaunch(),
				LaunchSettings::IsTrainingModpackLaunch()) != MainMenuOnlineClickGate::AllowNormalFlow)
		{
			return true;
		}
		if (ShouldPromptConnectToOnlineOnMainMenuClick(vtable, globalButtonId, g_hasNativePopup, /*maintenanceActive=*/false))
			return true;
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

		// 0a-offline. When launched in fail-closed Training Modpack mode or explicit Offline Mode,
		//             clicking Online on the Main Menu shows a clean native PopupManager notice
		//             before any maintenance/network refresh and prevents any online attempt.
		auto offlineMainMenuGate = ResolveMainMenuOnlineClickGate(
			vtable,
			globalButtonId,
			LaunchSettings::IsForGloryOfflineOnlyLaunch(),
			LaunchSettings::IsTrainingModpackLaunch());
		if (offlineMainMenuGate == MainMenuOnlineClickGate::AllowNormalFlow)
		{
			offlineMainMenuGate = ResolveOnlineSubmenuClickGate(
				vtable,
				LaunchSettings::IsForGloryOfflineOnlyLaunch(),
				LaunchSettings::IsTrainingModpackLaunch());
		}
		if (offlineMainMenuGate != MainMenuOnlineClickGate::AllowNormalFlow)
		{
			const bool isTrainingModpack = (offlineMainMenuGate == MainMenuOnlineClickGate::BlockTrainingModpack);
			CancelMenuViewDecisionAndFade(ctx, viewThis);
			g_pendingCssSfx.store(3u, std::memory_order_release);
			QueueNativePopup(
				0u,
				ResolveOfflineMainMenuOnlineNoticeText(isTrainingModpack),
				0u,
				NativePopupPurpose::OnlineMenuNotice);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Main Menu Online clicked in {} -> native notice popup",
				isTrainingModpack ? "Training Mode (Offline Only)" : "Offline Mode");
			return true;
		}

		// 0a. Service Maintenance native gate (blocks Main Menu Online tile + Online submenus cleanly
		//     with a native single-button OK popup while leaving Offline Smash / Training / Local VS 100% playable).
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode() &&
		    ForGloryOnline::ShouldBlockOnlineMenuActionForMaintenance(true, false, vtable, globalButtonId))
		{
			if (MaybePromptMaintenanceIfBlocked(/*allowRefresh=*/true))
			{
				CancelMenuViewDecisionAndFade(ctx, viewThis);
				return true;
			}
		}
#endif

		// Authoritatively seed LocalOnlinePadBinding from retail UiPadManager::getActivePad()
		// (*(0x102F7348) -> +0x04 -> +0x84) whenever the player confirms an Online menu tile.
		if (vtable == 0x1010F20Cu || vtable == 0x1010F05Cu || (vtable == 0x1010E208u && globalButtonId == 1u))
			(void)SyncActiveLocalPadFromRetailUiPadManager();

		// 0b. Native "Connect to 4Glory?" (Yes/No) confirmation when clicking Online (btnId=1)
		//     on the Main Menu (MenuViewMainScene 0x1010E208). Boot-to-Online and Launcher
		//     quick-launch bypass Main Menu directly; clicking No stays cleanly on Main Menu.
		if (ShouldPromptConnectToOnlineOnMainMenuClick(vtable, globalButtonId, g_hasNativePopup, /*maintenanceActive=*/false))
		{
			CancelMenuViewDecisionAndFade(ctx, viewThis, ResolveMenuPopupFadePolicy(/*isConnectOnlineConfirm=*/true));
			const std::string promptBody = std::string("Connect to ") + BrandName() + "?";
			QueueNativePopup(1u, promptBody, 0u, NativePopupPurpose::ConnectOnlineConfirm);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Main Menu Online clicked -> native Yes/No prompt '{}'", promptBody);
			return true;
		}

		// 0. #345 Update-before-online native gate (blocks With Friends / With Anyone / For Fun / For Glory
		//    cleanly with a Nintendo-native Yes/No or OK popup, never mid-match, never nagging optional updates).
		if ((vtable == 0x1010F20Cu && (globalButtonId == 13u || globalButtonId == 14u)) ||
		    (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u)))
		{
			if (MaybePromptUpdateRequiredIfBlocked(/*allowRefresh=*/true))
			{
				CancelMenuViewDecisionAndFade(ctx, viewThis);
				return true;
			}
		}

		// 1. 4Glory Wave 1/2 queue gate (in-place Ranked DLC gate across Vanilla/4xM/mods,
		//    FORGLORY_RANKED_ENABLED kill-switch, mod public-queue gate, and retail "Coming soon!"
		//    dead-tile notice popups via native Smash 4 PopupManager with ClearImmediate fade).
		if (vtable == 0x1010F20Cu || vtable == 0x1010F05Cu)
			ProbeLocalDlcEntitlementFromGuestIfNeeded(ctx);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			std::string gateNotice;
			const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
			if (ForGloryOnline::Extensions::EvaluateOnlineMenuButtonClick(vtable, globalButtonId, pol, gateNotice) ==
			    ForGloryOnline::Extensions::OnlineMenuClickOutcome::BlockedWithPopup)
			{
				CancelMenuViewDecisionAndFade(ctx, viewThis, MenuPopupFadePolicy::ClearImmediate);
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

	PoyoBridge::GuestHookAction HookMenuCtrlDecide(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// MenuCtrl::decideSelectedButton(r3=ctrl) at 0x0299EAEC:
		// Retail plays 0x13 (SE_FIXED_L confirm) at 0x0299EB74 BEFORE MenuViewBase::onDecideSlot runs.
		// Intercepting blocked / "Coming soon!" / denied tiles here plays ONLY 0x03 (SE_ERROR buzzer)
		// and opens the clean notice popup with zero 0x13 + 0x03 double-SFX and zero fade flicker.
		const uint32_t ctrl = ctx.gpr[3];
		const uint32_t viewThis = g_activeMenuViewThis.load(std::memory_order_acquire);
		if (ctrl < 0x10000000u || viewThis < 0x10000000u ||
		    !memory_isAddressRangeAccessible(viewThis + 0x228u, 4u) ||
		    !memory_isAddressRangeAccessible(viewThis + 0x1E8u, 64u))
		{
			return PoyoBridge::GuestHookAction::RunOriginal;
		}
		if (ReadBE32(viewThis + 0x228u) != ctrl)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t vtable = ReadBE32(viewThis + 0x54u);
		const uint32_t buttonCount = ReadBE32(viewThis + 0x144u);
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t slotPtr = PoyoBridge::CallGuest(ctx, 0x0299F514u, ctrl);
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		const uint32_t slot = (slotPtr >= 0x10000000u && memory_isAddressRangeAccessible(slotPtr, 4u))
			? (ReadBE32(slotPtr) & 0xFFu)
			: 0xFFu;
		if (slot >= buttonCount || slot >= 16u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t globalButtonId = ReadBE32(viewThis + 0x1E8u + slot * 4u);
		const uint32_t localActionId = ReadBE32(viewThis + 0x148u + slot * 4u);

		// Determine if this tile will be denied/blocked (so retail 0x13 confirm must NOT play).
		bool isDeniedTile = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_codePrompt != CodePromptKind::None)
				isDeniedTile = true;
		}
		if (!isDeniedTile && (vtable == 0x1010F20Cu || vtable == 0x1010F05Cu))
			ProbeLocalDlcEntitlementFromGuestIfNeeded(ctx);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!isDeniedTile && IsForGloryMode())
		{
			const bool inActiveMatch = g_inMeleeScene.load(std::memory_order_acquire);
			const auto maintInfo = ForGloryOnline::CoreBackend::GetServiceMaintenanceInfo(inActiveMatch);
			if (ForGloryOnline::ShouldBlockOnlineMenuActionForMaintenance(
			        maintInfo.active, inActiveMatch, vtable, globalButtonId))
			{
				isDeniedTile = true;
			}
			else if ((vtable == 0x1010F20Cu && (globalButtonId == 13u || globalButtonId == 14u)) ||
			         (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u)))
			{
				if (ForGloryOnline::CoreBackend::GetUpdateRequiredInfo(inActiveMatch).required)
					isDeniedTile = true;
			}
			if (!isDeniedTile)
			{
				std::string gateNotice;
				const auto pol = ForGloryOnline::Extensions::GetWave1QueueGatePolicy();
				if (ForGloryOnline::Extensions::EvaluateOnlineMenuButtonClick(vtable, globalButtonId, pol, gateNotice) ==
				    ForGloryOnline::Extensions::OnlineMenuClickOutcome::BlockedWithPopup)
				{
					isDeniedTile = true;
				}
				else if (vtable == 0x1010F20Cu && globalButtonId == 13u)
				{
					std::string dummyBanner;
					if (ShouldBlockOnlineMenuAction(dummyBanner))
						isDeniedTile = true;
				}
				else if (vtable == 0x1010F05Cu && (globalButtonId == 23u || globalButtonId == 24u))
				{
					std::string dummyBanner;
					if (ShouldBlockOnlineMenuAction(dummyBanner))
						isDeniedTile = true;
				}
			}
		}
#endif
		if (!isDeniedTile &&
		    ResolveMainMenuOnlineClickGate(
				vtable,
				globalButtonId,
				LaunchSettings::IsForGloryOfflineOnlyLaunch(),
				LaunchSettings::IsTrainingModpackLaunch()) != MainMenuOnlineClickGate::AllowNormalFlow)
		{
			isDeniedTile = true;
		}
		if (!isDeniedTile && vtable == 0x1010F20Cu && IsDisabledOnlineButtonId(globalButtonId))
			isDeniedTile = true;

		if (!isDeniedTile)
			return PoyoBridge::GuestHookAction::RunOriginal;

		if (TryHandleInPlaceMenuDecision(ctx, viewThis, vtable, slot, buttonCount, globalButtonId, localActionId))
		{
			// Ensure buzzer (0x03) plays cleanly once if TryHandleInPlaceMenuDecision did not queue it
			// (e.g. disabled non-4Glory tile), while suppressing retail 0x13 confirm chime completely.
			if (vtable == 0x1010F20Cu && IsDisabledOnlineButtonId(globalButtonId))
				g_pendingCssSfx.store(3u, std::memory_order_release);
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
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

		if (vtable == 0x1010F20Cu || vtable == 0x1010F05Cu)
			(void)SyncActiveLocalPadFromRetailUiPadManager();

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
			SaveOfflineRulesIfNeeded();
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
				g_returningFromRoomMatch = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Unranked;
				g_activeConnectCode.clear();
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
				g_cssLastSearchSecRendered = UINT32_MAX;
				g_cssLastCharPickSecRendered = -1;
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
			if (!HasFullRankedDlcEntitlement())
			{
				CancelMenuViewDecisionAndFade(ctx, viewThis, MenuPopupFadePolicy::ClearImmediate);
				g_pendingCssSfx.store(3u, std::memory_order_release);
				const std::string dlcNotice =
					"Ranked requires Smash 4 USA DLC\nfor the full tournament stage list.\nUnranked, Direct, and Rooms work without DLC.";
				QueueNativePopup(0u, dlcNotice, 0u, NativePopupPurpose::OnlineMenuNotice);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] For Glory (btnId=24) blocked: missing Smash 4 USA DLC");
				return PoyoBridge::GuestHookAction::Return;
			}
			cancelWithoutReopen();
			SaveOfflineRulesIfNeeded();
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
				g_returningFromRoomMatch = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Ranked;
				g_activeConnectCode.clear();
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
				g_cssLastSearchSecRendered = UINT32_MAX;
				g_cssLastCharPickSecRendered = -1;
			}
			EnsureBrawlOnlineCoreInit();
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				BrawlOnlineCore::RankedOnSearch();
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
		bool suppressBootDialogs = false;
#if defined(ENABLE_4GLORY_PLUGIN)
		suppressBootDialogs = IsForGloryMode() && ForGloryOnline::Extensions::IsSkipNotificationsEnabled();
#endif
		const auto bootPol = EvaluatePlaybackColdBootPolicy(
			IsCliReplayModeEnabled(),
			Smash4Spectate::IsStandaloneCliMode(),
			g_bootToOnlinePending.load(std::memory_order_acquire),
			suppressBootDialogs);
		if (bootPol.bypassBootSpotPass &&
		    bootSeq >= 0x10000000u && memory_isAddressRangeAccessible(bootSeq + 0x8Cu, 4u))
		{
			const uint32_t st = ReadBE32(bootSeq + 0x8Cu);
			if (st == 5u) // State 5 = BootViewNetworkConfirmScene (SpotPass prompt)
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
					ForGloryOnline::Extensions::OnSceneChange("BootViewUpdateAutoGetScene");
#endif
				WriteBE32(bootSeq + 0x8Cu, 6u);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Skipped SpotPass prompt (BootSequenceScene state 5 -> 6)");
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMenuButtonOpenView(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		EnsureMenuCommonFullModeIfNeeded(ctx);
		const uint32_t requestedViewId = ctx.gpr[4];
		const MenuButtonOpenViewDecision dec = ResolveMenuButtonOpenViewDecision(
			requestedViewId,
			g_bootToOnlineWantWifiView.load(std::memory_order_acquire),
			g_returnToOnlineMenuOnExit.load(std::memory_order_acquire));
		if (dec.clearBootToOnlineWantWifiView)
			g_bootToOnlineWantWifiView.store(false, std::memory_order_release);
		if (dec.clearReturnToOnlineMenuOnExit)
			g_returnToOnlineMenuOnExit.store(false, std::memory_order_release);
		if (dec.targetViewId != requestedViewId)
		{
			ctx.gpr[4] = dec.targetViewId;
			if (dec.redirectedFromBoot)
			{
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: opening MenuViewWifiScene (viewId=2) directly");
			}
			else if (dec.redirectedFromOnlineCssExit)
			{
				cemuLog_log(LogType::Force,
					"[Smash4OnlineUI] Online CSS exit -> redirecting MenuButtonSequenceScene::openView (viewId {} -> 2 MenuViewWifiScene)",
					requestedViewId);
			}
		}
		g_activeMenuViewId.store(static_cast<int32_t>(ctx.gpr[4]), std::memory_order_release);
		if (ctx.gpr[4] == kMenuViewIdOnlineWifi)
		{
			g_activeMenuViewVtbl.store(kVtblMenuViewWifi, std::memory_order_release);
			(void)SyncActiveLocalPadFromRetailUiPadManager();
		}
		else if (ctx.gpr[4] == kMenuViewIdMain)
			g_activeMenuViewVtbl.store(kVtblMenuViewMain, std::memory_order_release);
		else
			g_activeMenuViewVtbl.store(0u, std::memory_order_release);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	bool SyncActiveLocalPadFromRetailUiPadManager() noexcept
	{
		// Respect explicit self-test pad harness overrides.
		const SelfTestPadConfig stPad = GetCachedSelfTestPadConfig();
		if (stPad.mode != SelfTestPadMode::Off)
			return false;
		if (!memory_isAddressRangeAccessible(kVaUiManagerGlobalPtr, 4u))
			return false;
		const uint32_t uiMgr = ReadBE32(kVaUiManagerGlobalPtr);
		if (uiMgr < 0x10000000u || !memory_isAddressRangeAccessible(uiMgr + 0x04u, 4u))
			return false;
		const uint32_t uiPadMgr = ReadBE32(uiMgr + 0x04u);
		if (uiPadMgr < 0x10000000u || !memory_isAddressRangeAccessible(uiPadMgr + 0x84u, 4u))
			return false;
		const int32_t activePadSlot = static_cast<int32_t>(ReadBE32(uiPadMgr + 0x84u));
		const LocalOnlinePadBinding prev = LoadLocalOnlinePadBinding();
		LocalOnlinePadBinding decoded{};
		// Retail UiPadManager initializes +0x84 = 0 (VPAD 0) at cold boot before any human
		// presses a button. Never promote unchosen cold-boot default padSlot 0 to explicitlyChosen;
		// explicit VPAD 0 presses are already marked by FilterVpadInput -> FilterCanonicalMenuInput.
		if (!ShouldAdoptRetailUiPadSlot(activePadSlot, prev, decoded))
			return false;
		const bool changed = StoreLocalOnlinePadBinding(decoded, /*allowCssCursorRebind=*/false);
		if (changed)
		{
			cemuLog_log(LogType::Force,
				"[Smash4Input] Synced active local pad from retail UiPadManager (padSlot={} -> src={}, gcPort={}, kpadCh={})",
				activePadSlot,
				static_cast<unsigned>(decoded.source),
				static_cast<unsigned>(decoded.gcPort),
				static_cast<unsigned>(decoded.kpadChannel));
		}
		return true;
	}


} // namespace Smash4Online::Detail
