#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4Replay.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanShaderObs.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/TerminateDiagnostics.h"
#if __has_include("Common/version.h")
#include "Common/version.h"
#endif
#include "Cafe/Online/Smash4/Smash4Theme.h"
#include "Cafe/HW/Espresso/Recompiler/PPCRecompiler.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"
#include "config/CemuConfig.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "smash4_online/guest_layout.h"
#endif

namespace Smash4Online::Detail
{
	namespace
	{
		std::atomic<uint8_t> g_rememberedLocalPortColor{ 0xFFu };
		std::atomic<bool> g_vulkanShaderMatchObsArmed{ false };

		bool SyncLivePracticeKeyConfigAndTag(int localCssSlot, std::array<uint8_t, 60>& kcOut, bool& hasKcOut, std::string& tagOut) noexcept
		{
			// Never wipe remembered nametag/KeyConfig if CSS re-entry restore has not yet run
			// or if we are already off live CSS / in Waiting Room. PracticeScene uses native
			// local padSlot (VPAD=0 / KPAD=2..8 / GC=9..16), so keep raw unprojected SaveData KeyConfig.
			const int safeSlot = (localCssSlot >= 0 && localCssSlot < 8) ? localCssSlot : 0;
			SnapshotLocalKeyConfigAndNameTagForMatch(safeSlot, /*projectForNetplay=*/false, hasKcOut, kcOut, tagOut);
			return true;
		}

		bool IsOnlineOrPlaybackMatchLaunch() noexcept
		{
			if (Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled())
				return true;
			std::lock_guard lk(g_mtx);
			return g_activeSetup.startNetSession;
		}

		bool ShouldApplyV0326PreFrame0HardeningNow() noexcept
		{
			const bool isReplay = Rollback::IsReplayPlaybackActive();
			if (isReplay)
			{
				return ShouldApplyV0326PreFrame0PrngHardening(
					/*isOnlineOrSpectate=*/false,
					/*isReplayPlayback=*/true,
					Smash4Online::GetActiveReplaySimVersion());
			}
			if (Smash4Spectate::IsEnabled())
			{
				return ShouldApplyV0326PreFrame0PrngHardening(
					/*isOnlineOrSpectate=*/true,
					/*isReplayPlayback=*/false,
					0u);
			}
			bool startNet = false;
			{
				std::lock_guard lk(g_mtx);
				startNet = g_activeSetup.startNetSession;
			}
			return ShouldApplyV0326PreFrame0PrngHardening(startNet, false, 0u);
		}

		bool ShouldApplyV0330PreFrame0HardeningNow() noexcept
		{
			const bool isReplay = Rollback::IsReplayPlaybackActive();
			if (isReplay)
			{
				return ShouldApplyV0330PreFrame0PrngHardening(
					/*isOnlineOrSpectate=*/false,
					/*isReplayPlayback=*/true,
					Smash4Online::GetActiveReplaySimVersion());
			}
			if (Smash4Spectate::IsEnabled())
			{
				return ShouldApplyV0330PreFrame0PrngHardening(
					/*isOnlineOrSpectate=*/true,
					/*isReplayPlayback=*/false,
					0u);
			}
			bool startNet = false;
			{
				std::lock_guard lk(g_mtx);
				startNet = g_activeSetup.startNetSession;
			}
			return ShouldApplyV0330PreFrame0PrngHardening(startNet, false, 0u);
		}

		bool ShouldApplyV0322PreFrame0HardeningNow() noexcept
		{
			const bool isReplay = Rollback::IsReplayPlaybackActive();
			if (isReplay)
			{
				return ShouldApplyV0322PreFrame0DeterminismPins(
					/*isOnlineOrSpectate=*/false,
					/*isReplayPlayback=*/true,
					Smash4Online::GetActiveReplayFormatVersion());
			}
			if (Smash4Spectate::IsEnabled())
			{
				return ShouldApplyV0322PreFrame0DeterminismPins(
					/*isOnlineOrSpectate=*/true,
					/*isReplayPlayback=*/false,
					0u);
			}
			bool startNet = false;
			{
				std::lock_guard lk(g_mtx);
				startNet = g_activeSetup.startNetSession;
			}
			return ShouldApplyV0322PreFrame0DeterminismPins(startNet, false, 0u);
		}

		void LogPreFrame0PrngDiagnostic(const char* phaseTag) noexcept
		{
			uint8_t stageId = 0u;
			{
				std::lock_guard lk(g_mtx);
				stageId = g_activeSetup.stageId;
			}
			const auto& cfg = GetConfig();
			const uint32_t lang = static_cast<uint32_t>(cfg.console_language.GetValue());
			const bool langPinned = cfg.console_language_online_pinned;
			const int mc = coreinit::__CemuIsMulticoreMode() ? 1 : 0;
			const uint32_t stageTicks = g_preFrame0StageUpdateTicks.load(std::memory_order_acquire);
			const uint32_t s0a = memory_isAddressRangeAccessible(kVaMasterPrng + 0x00u, 4u) ? ReadBE32(kVaMasterPrng + 0x00u) : 0u;
			const uint32_t s0b = memory_isAddressRangeAccessible(kVaMasterPrng + 0x04u, 4u) ? ReadBE32(kVaMasterPrng + 0x04u) : 0u;
			const uint32_t s2a = memory_isAddressRangeAccessible(kVaMasterPrng + 0x20u, 4u) ? ReadBE32(kVaMasterPrng + 0x20u) : 0u;
			const uint32_t s2b = memory_isAddressRangeAccessible(kVaMasterPrng + 0x24u, 4u) ? ReadBE32(kVaMasterPrng + 0x24u) : 0u;
			const uint32_t mf = memory_isAddressRangeAccessible(kVaMatchFrameCounter, 4u) ? ReadBE32(kVaMatchFrameCounter) : 0u;

			bool hasBattleInfoToD = false;
			std::array<uint8_t, 8> todBytes{};
			if (memory_isAddressRangeAccessible(kVaBattleInfoToDState, kBattleInfoToDStateBytes))
			{
				hasBattleInfoToD = true;
				for (uint32_t i = 0u; i < kBattleInfoToDStateBytes; ++i)
					todBytes[i] = ReadU8(kVaBattleInfoToDState + i);
			}
			bool hasSm100 = false;
			uint8_t sm100 = 0u;
			if (memory_isAddressRangeAccessible(kVaStageManagerGlobalPtr, 4u))
			{
				const uint32_t smPtr = ReadBE32(kVaStageManagerGlobalPtr);
				if (smPtr >= 0x10000000u && smPtr < 0x50000000u &&
				    memory_isAddressRangeAccessible(smPtr + kStageManagerReplayFlagOff, 1u))
				{
					hasSm100 = true;
					sm100 = ReadU8(smPtr + kStageManagerReplayFlagOff);
				}
			}
			const bool hasBattleMode = memory_isAddressRangeAccessible(kVaMatchRuleSetup, 4u);
			const uint32_t battleMode = hasBattleMode ? ReadBE32(kVaMatchRuleSetup) : 0u;
			const uint64_t baseBf = g_baseSnapshotBootFrame.load(std::memory_order_acquire);
			const bool off3d = g_visitedOffline3dBeforeBaseSnapshot.load(std::memory_order_acquire);

			{
				std::lock_guard lk(g_mtx);
				g_preFrame0Forensics.available = true;
				g_preFrame0Forensics.consoleLanguage = lang;
				g_preFrame0Forensics.consoleLanguagePinned = langPinned;
				g_preFrame0Forensics.baseSnapshotBootFrame = baseBf;
				g_preFrame0Forensics.visitedOffline3dBeforeBaseSnapshot = off3d;
				if (hasBattleInfoToD)
				{
					g_preFrame0Forensics.hasBattleInfoToD = true;
					g_preFrame0Forensics.battleInfoToDBytes = todBytes;
				}
				if (hasSm100)
				{
					g_preFrame0Forensics.hasStageMgrReplayFlag = true;
					g_preFrame0Forensics.stageMgrReplayFlag = sm100;
				}
				if (hasBattleMode)
				{
					g_preFrame0Forensics.hasBattleMode = true;
					g_preFrame0Forensics.battleMode = battleMode;
				}
				ForGloryOnline::DesyncReport::PreFrame0PhasePrngView ph{};
				ph.recorded = true;
				ph.stageTicks = stageTicks;
				ph.matchFrame = mf;
				ph.s0a = s0a;
				ph.s0b = s0b;
				ph.s2a = s2a;
				ph.s2b = s2b;
				const std::string_view tagView(phaseTag ? phaseTag : "");
				if (tagView == "OnSimStart")
					g_preFrame0Forensics.onSimStart = ph;
				else if (tagView == "StageOnLoadComplete")
					g_preFrame0Forensics.stageOnLoadComplete = ph;
				else if (tagView == "AcStageOnLoadComplete")
					g_preFrame0Forensics.acStageOnLoadComplete = ph;
				else if (tagView == "BattleLoaderState5")
					g_preFrame0Forensics.battleLoaderState5 = ph;
				else if (tagView == "BattleLoaderState7")
					g_preFrame0Forensics.battleLoaderState7 = ph;
				else if (tagView == "StageInitVt74")
					g_preFrame0Forensics.stageInitVt74 = ph;
				else if (tagView == "StageTick1Pre")
					g_preFrame0Forensics.stageTick1Pre = ph;
				else if (tagView == "State6A")
					g_preFrame0Forensics.state6A = ph;
				else if (tagView == "StageTick3Pre")
					g_preFrame0Forensics.stageTick3Pre = ph;
				else if (tagView == "UnpausedArm")
					g_preFrame0Forensics.unpausedArm = ph;
			}

			cemuLog_log(LogType::Force,
				"[Smash4Online:PRNG] {} pre=1 lang={} pinned={} mc={} stage={} stageTicks={} s0={:08x}:{:08x} s2={:08x}:{:08x} mf={} tod={:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x} sm100={} bmode=0x{:x} baseBf={} off3d={}",
				phaseTag, lang, langPinned ? 1 : 0, mc, static_cast<unsigned>(stageId), stageTicks,
				s0a, s0b, s2a, s2b, mf,
				static_cast<unsigned>(todBytes[0]), static_cast<unsigned>(todBytes[1]),
				static_cast<unsigned>(todBytes[2]), static_cast<unsigned>(todBytes[3]),
				static_cast<unsigned>(todBytes[4]), static_cast<unsigned>(todBytes[5]),
				static_cast<unsigned>(todBytes[6]), static_cast<unsigned>(todBytes[7]),
				hasSm100 ? static_cast<int>(sm100) : -1,
				battleMode, baseBf, off3d ? 1 : 0);
		}

		bool ShouldPinMainLoopTimingNow(State* outState = nullptr) noexcept
		{
			const State st = g_state.load(std::memory_order_acquire);
			if (outState)
				*outState = st;
			if (Rollback::IsReplayPlaybackActive() && !ShouldApplyV0322PreFrame0HardeningNow())
				return false;
			const bool onSimStart = g_onSimStartReached.load(std::memory_order_acquire);
			bool isNetOrReplay = (st == State::InMatchRollback);
			if (!isNetOrReplay && st == State::LaunchingMatch && onSimStart)
			{
				if (Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled())
				{
					isNetOrReplay = true;
				}
				else
				{
					std::lock_guard lk(g_mtx);
					isNetOrReplay = g_activeSetup.startNetSession;
				}
			}
			return ShouldPinMainLoopUpdateStepsToOne(st, onSimStart, isNetOrReplay);
		}

		PoyoBridge::GuestHookAction HookShouldRunMidFrameCatchupUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
		{
			if (!ShouldPinMainLoopTimingNow())
				return PoyoBridge::GuestHookAction::RunOriginal;
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}

		PoyoBridge::GuestHookAction RunMainLoopSeamOriginalWithStepPin(PoyoBridge::GuestHookContext& ctx) noexcept
		{
			State st = State::Disabled;
			if (!ShouldPinMainLoopTimingNow(&st))
				return PoyoBridge::GuestHookAction::RunOriginal;

			PoyoBridge::CallOriginal(ctx);
			if (IsGuestWritable(kVaMainLoopTimingBase, kMainLoopTimingSpan))
			{
				uint8_t* dst = memory_getPointerFromVirtualOffset(kVaMainLoopTimingBase);
				Rollback::EnsureWritable(dst, kMainLoopTimingSpan);
				uint32_t rawSteps = 1u;
				uint32_t rawVsync = 0u;
				if (PinMainLoopSeamTimingBuffer(dst, &rawSteps, &rawVsync))
				{
					const uint32_t logIdx = g_mainLoopStepClampLogCount.fetch_add(1u, std::memory_order_acq_rel);
					if (logIdx < 8u)
					{
						const uint32_t mf = memory_isAddressRangeAccessible(kVaMatchFrameCounter, 4u)
							? ReadBE32(kVaMatchFrameCounter) : 0u;
						cemuLog_log(LogType::Force,
							"[Smash4Online] MainLoopSeam pinned timing (rawSteps={} -> 1, rawVsync={} -> 0, state={}, simFrame={}, matchFrame={})",
							rawSteps, rawVsync, static_cast<unsigned>(st), Rollback::GetSimFrame(), mf);
					}
				}
			}
			return PoyoBridge::GuestHookAction::Return;
		}
	} // namespace

	void EmitVulkanShaderMatchSummaryOnce() noexcept
	{
		if (!g_vulkanShaderMatchObsArmed.exchange(false, std::memory_order_acq_rel))
			return;
		const VulkanShaderObsStats vkObs = VulkanRenderer_SnapshotAndResetMatchStats();
		const double vsAvgMs = vkObs.gplVsLibsCompiled
			? static_cast<double>(vkObs.gplVsCompileTotalUs) / (static_cast<double>(vkObs.gplVsLibsCompiled) * 1000.0)
			: 0.0;
		const double psAvgMs = vkObs.gplPsLibsCompiled
			? static_cast<double>(vkObs.gplPsCompileTotalUs) / (static_cast<double>(vkObs.gplPsLibsCompiled) * 1000.0)
			: 0.0;
		cemuLog_log(LogType::Force,
			"[VulkanShader] Match summary: runtimeShaders={} pipelinesHit={} pipelinesMiss={} pipelinesAsync={} asyncDrawSkips={} syncStalls={} syncStallsInMatch={} syncTotalUs={} maxCompileUs={} vsLibs={} (avg {:.2f}ms) psLibs={} (avg {:.2f}ms) fb={} pipeFail={}",
			vkObs.runtimeShadersCompiled,
			vkObs.pipelinesCacheHit,
			vkObs.pipelinesCacheMiss,
			vkObs.pipelinesAsyncCompiled,
			vkObs.asyncDrawSkips,
			vkObs.syncCompileStalls,
			vkObs.syncCompileStallsInMatch,
			vkObs.syncCompileTotalUs,
			vkObs.maxCompileUs,
			vkObs.gplVsLibsCompiled,
			vsAvgMs,
			vkObs.gplPsLibsCompiled,
			psAvgMs,
			vkObs.spirvFallbacks,
			vkObs.pipelineCreateFailures);
	}

	void SetRememberedLocalPortColor(uint8_t col) noexcept
	{
		g_rememberedLocalPortColor.store(col, std::memory_order_release);
	}

	uint8_t GetRememberedLocalPortColor() noexcept
	{
		return g_rememberedLocalPortColor.load(std::memory_order_acquire);
	}

	uint8_t SnapshotLiveLocalPortColor(int localCssSlot, bool onCssLive) noexcept
	{
		uint8_t remembered = GetRememberedLocalPortColor();
		const bool restored = g_restoredPortColorThisCssVisit.load(std::memory_order_acquire);
		if (onCssLive && restored && localCssSlot >= 0 && localCssSlot < 8)
		{
			uint8_t maxCol = ForGloryOnline::Hygiene::kS4msMaxPortColor;
			const uint32_t pcrColVa = ResolvePatchPortColorTableVaAndMax(maxCol);
			if (pcrColVa != 0u && memory_isAddressRangeAccessible(pcrColVa, 8u))
			{
				std::array<uint8_t, 8> liveTable{};
				for (uint32_t i = 0u; i < 8u; ++i)
					liveTable[i] = ReadU8(pcrColVa + i);
				const uint8_t snapped = ForGloryOnline::Hygiene::SnapshotCssPortColorAtLockIn(
					liveTable.data(), localCssSlot, true, true, remembered, maxCol);
				SetRememberedLocalPortColor(snapped);
				return snapped;
			}
		}
		return ForGloryOnline::Hygiene::SanitizePortColor(remembered);
	}

	// Mod-agnostic discovery of a LaunchMelee (0x02177310) port-color patch's 8-byte CSS chosen-color
	// table (e.g. PortColors _pcrCol) so local & peer CSS port colors survive BaseSnapshot
	// restore and map to their online match slots without any hardcoded mod addresses.
	uint32_t ResolvePatchPortColorTableVaAndMax(uint8_t& outMaxCol) noexcept
	{
		outMaxCol = ForGloryOnline::Hygiene::kS4msMaxPortColor;
		constexpr uint32_t kVaLaunchMeleePatchSite = 0x02177310u;
		constexpr uint32_t kVanillaInsn = 0x817E0000u; // lwz r11, 0(r30)
		if (!memory_isAddressRangeAccessible(kVaLaunchMeleePatchSite, 4u))
			return 0u;
		const uint32_t insn = ReadBE32(kVaLaunchMeleePatchSite);
		if (insn == kVanillaInsn || (insn & 0xFC000000u) != 0x48000000u)
			return 0u;
		int32_t li = static_cast<int32_t>(insn & 0x03FFFFFCu);
		if (li & 0x02000000)
			li -= 0x04000000;
		const bool isAbs = (insn & 0x00000002u) != 0u;
		const uint32_t targetVa = isAbs
			? static_cast<uint32_t>(li)
			: static_cast<uint32_t>(static_cast<int32_t>(kVaLaunchMeleePatchSite) + li);
		if (targetVa < 0x01000000u)
			return 0u;

		for (uint32_t off = 0u; off < 160u * 4u; off += 4u)
		{
			const uint32_t pc = targetVa + off;
			if (!memory_isAddressRangeAccessible(pc, 24u))
				break;
			const uint32_t w0 = ReadBE32(pc + 0u);
			const uint32_t w1 = ReadBE32(pc + 4u);
			const uint32_t w2 = ReadBE32(pc + 8u);
			const uint32_t w3 = ReadBE32(pc + 12u);
			const uint32_t w4 = ReadBE32(pc + 16u);
			const uint32_t w5 = ReadBE32(pc + 20u);

			// Match: lis rD, hi; addi/ori rD, rD, lo; lbzx rT, rD, rIdx; cmplwi rT, maxCol; bgt ...; stbx rT, rEff, rEntry
			if ((w0 & 0xFC1F0000u) != 0x3C000000u)
				continue;
			const uint32_t rD = (w0 >> 21u) & 31u;
			if (rD == 0u)
				continue;
			const bool isAddi = (w1 & 0xFFFF0000u) == (0x38000000u | (rD << 21u) | (rD << 16u));
			const bool isOri = (w1 & 0xFFFF0000u) == (0x60000000u | (rD << 21u) | (rD << 16u));
			if (!isAddi && !isOri)
				continue;
			if ((w2 & 0xFC0007FFu) != 0x7C0000AEu || ((w2 >> 16u) & 31u) != rD)
				continue;
			const uint32_t rT = (w2 >> 21u) & 31u;
			if ((w3 & 0xFFFFFF00u) != (0x28000000u | (rT << 16u)))
				continue;
			const uint32_t maxCol = w3 & 0xFFu;
			if (maxCol < 7u || maxCol > 64u)
				continue;
			if ((w4 & 0xFFFF0000u) != 0x41810000u)
				continue;
			if ((w5 & 0xFC0007FFu) != 0x7C0001AEu || ((w5 >> 21u) & 31u) != rT)
				continue;

			const uint32_t hi = (w0 & 0xFFFFu) << 16u;
			const uint32_t colTableVa = isAddi
				? static_cast<uint32_t>(static_cast<int32_t>(hi) + static_cast<int32_t>(static_cast<int16_t>(w1 & 0xFFFFu)))
				: (hi | (w1 & 0xFFFFu));
			if (colTableVa >= 0x01000000u && memory_isAddressRangeAccessible(colTableVa, 8u))
			{
				outMaxCol = static_cast<uint8_t>(maxCol);
				return colTableVa;
			}
		}
		return 0u;
	}

	uint32_t ResolvePatchPortColorTableVa() noexcept
	{
		uint8_t maxCol = ForGloryOnline::Hygiene::kS4msMaxPortColor;
		return ResolvePatchPortColorTableVaAndMax(maxCol);
	}

	PoyoBridge::GuestHookAction HookSceneChange(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// SceneManager::replaceScene (0x033B9F18) / pushScene (0x033BA034) /
		// replaceSceneIfNamed (0x033B9DD4) / resetAndReplaceScene (0x033BA394).
		// SceneRequest layout (verified from 0x033FD92C): +0x00 hash, +0x04 len, +0x08 char name[64].
		if (ctx.gpr[3] >= 0x01000000u)
		{
			std::lock_guard lk(g_mtx);
			g_sceneMgrThis = ctx.gpr[3];
		}
		if (ctx.gpr[4] >= 0x02000000u)
		{
			// Retail replaceSceneIfNamed (0x033B9DD4) is a no-op when req->len == 0.
			if (ctx.hookedPc == kVaSceneManagerReplaceIfNamed &&
			    memory_isAddressRangeAccessible(ctx.gpr[4] + 4u, 4u) &&
			    ReadBE32(ctx.gpr[4] + 4u) == 0u)
			{
				return PoyoBridge::GuestHookAction::RunOriginal;
			}
			// Retail resetAndReplaceScene (0x033BA394) is a no-op when mgr+0x44->isExiting != 0.
			if (ctx.hookedPc == kVaSceneManagerResetAndReplaceScene &&
			    ctx.gpr[3] >= 0x01000000u &&
			    memory_isAddressRangeAccessible(ctx.gpr[3] + 0x44u, 4u))
			{
				const uint32_t curObj = ReadBE32(ctx.gpr[3] + 0x44u);
				if (curObj >= 0x10000000u &&
				    memory_isAddressRangeAccessible(curObj + 0x51u, 1u) &&
				    ReadU8(curObj + 0x51u) != 0u)
				{
					return PoyoBridge::GuestHookAction::RunOriginal;
				}
			}
			UpdateSceneNameFromGuestArg(ctx.gpr[4] + 8u);
			const std::string targetScene = GetCurrentSceneName();
			if (ShouldDisarmMatchLaunchCurtainOnScene(targetScene))
				ClearMatchLaunchTransitionCurtain();
			const bool playbackBootActive = IsCliReplayModeEnabled() || Smash4Spectate::IsStandaloneCliMode();
			bool inRoomNow = false;
			bool onlineCssNow = false;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode && g_onlineCssSession;
				onlineCssNow = g_onlineCssSession || playbackBootActive;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (ShouldResetOfflineCssMiiSpecialsOnSceneChange(targetScene))
					ResetAllOfflineCssMiiSpecialsLocked();
#endif
			}
			const int32_t curViewId = g_activeMenuViewId.load(std::memory_order_acquire);
			const uint32_t curViewVtbl = g_activeMenuViewVtbl.load(std::memory_order_acquire);
			const bool onlineMenuViewNow = (curViewId == 2) || (curViewVtbl == 0x1010F20Cu) || (curViewVtbl == 0x1010F05Cu);
			const bool bootToOnlineNow = g_bootToOnlinePending.load(std::memory_order_acquire) ||
			                             g_bootToOnlineWantWifiView.load(std::memory_order_acquire);
			const bool menuSeqToCssNow = g_pendingMenuSeqToCss.load(std::memory_order_acquire) ||
			                             g_pendingMenuViewExit.load(std::memory_order_acquire);
			// Defensive arm: if an Online CSS session pops back to MenuSequenceScene via any path
			// (including 0x020523B8 Go Back or MeleeLocalSequenceScene state 0), ensure
			// MenuSequenceScene redirects to MenuViewWifiScene (mode=4 / viewId=2) instead of Local Smash.
			if (targetScene == "MenuSequenceScene" && onlineCssNow && !menuSeqToCssNow)
				g_returnToOnlineMenuOnExit.store(true, std::memory_order_release);
			const bool enteredOfflineScene =
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().OnSceneEntered(
					targetScene, inRoomNow, onlineCssNow, onlineMenuViewNow,
					bootToOnlineNow, menuSeqToCssNow);
			if (enteredOfflineScene)
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (!Rollback::HasBaseSnapshot() &&
				    ForGloryOnline::IsOfflineMatchGameplayScene(targetScene) &&
				    g_state.load(std::memory_order_acquire) != State::LaunchingMatch)
				{
					g_visitedOffline3dBeforeBaseSnapshot.store(true, std::memory_order_release);
				}
#endif
				bool hadSavedOfflineRules = false;
				{
					std::lock_guard lk(g_mtx);
					if (targetScene != "MenuButtonSequenceScene" && targetScene != "MeleeLocalSequenceScene")
					{
						g_onlineCssSession = false;
						g_onCssLive = false;
						g_sceneReplaceFadeState.suppressCssEntryAnnouncer.store(false, std::memory_order_release);
					}
					if (targetScene == "TitleSequenceScene" || targetScene == "TitleViewTitleScene")
					{
						// Retail Title Screen (0x0224A388) resets appState + 0xDBC[0..7] = 0x78;
						// allow re-seeding slot 0 on return to menus unless user explicitly cleared it.
						g_tagPersistenceSync.bootSeedAppliedToAppDbc = false;
						g_tagPersistenceSync.bootSeededAppDbcIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
					}
					hadSavedOfflineRules = g_savedOfflineRules.saved;
				}
				if (hadSavedOfflineRules)
				{
					ClearOnlineCssMsbtOverrides();
					RestoreOfflineRulesIfSaved();
				}
				const std::string fields =
					std::string("{\"in_room\":") + (inRoomNow ? "true" : "false") +
					",\"restored_rules\":" + (hadSavedOfflineRules ? "true" : "false") + "}";
				ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
					"offline_scene_enter",
					Rollback::GetBootSwapCount(),
					targetScene,
					false,
					StateToString(g_state.load(std::memory_order_acquire)),
					fields);
			}
			const bool nextInMelee = ResolveInMeleeSceneOnSceneChange(
				targetScene,
				g_inMeleeScene.load(std::memory_order_acquire),
				g_state.load(std::memory_order_acquire),
				g_inPracticeQueue.load(std::memory_order_acquire));
			g_inMeleeScene.store(nextInMelee, std::memory_order_release);
			if (IsResultSceneForOutputShader(targetScene))
				ClearOutputShaderStageFlags();
			else
				UpdateOutputShaderStageFlagsFromGuest();
			UpdateCharaMakeEditorSyncScene(targetScene);
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode())
			{
				ForGloryOnline::CoreBackend::SetCurrentSceneName(targetScene);
				ForGloryOnline::Extensions::OnSceneChange(targetScene);
			}
#endif
			const auto titleBootPol = EvaluatePlaybackColdBootPolicy(
				IsCliReplayModeEnabled(),
				Smash4Spectate::IsStandaloneCliMode(),
				g_bootToOnlinePending.load(std::memory_order_acquire));
			if (targetScene == "TitleSequenceScene" &&
			    titleBootPol.rewriteTitleToMenuSeq &&
			    g_hasSceneReqSetName)
			{
				g_bootToOnlinePending.store(false, std::memory_order_release);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Boot-to-Online: rewriting TitleSequenceScene -> MenuSequenceScene{}",
					titleBootPol.isPlaybackBoot ? " (playback cold-boot)" : "");
				const uint32_t origR3 = ctx.gpr[3];
				const uint32_t origR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMenuSequenceSceneName);
				ctx.gpr[3] = origR3;
				ctx.gpr[4] = origR4;
				UpdateSceneNameFromGuestArg(origR4 + 8u);
				if (titleBootPol.wantWifiViewOnMenuBoot)
					g_bootToOnlineWantWifiView.store(true, std::memory_order_release);
				if (titleBootPol.isPlaybackBoot)
					ArmBootJoinCurtain(IsCliReplayModeEnabled() ? "Loading Replay..." : "Loading Live Match...");
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
			}
			else if (targetScene == "MeleeViewAnyoneMatchingScene" && g_hasSceneReqSetName)
			{
				ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(true);
				BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
				std::string code;
				bool openPrompt = false;
				{
					std::lock_guard lk(g_mtx);
					mode = g_activeSearchMode;
					code = g_activeConnectCode;
					openPrompt = g_pendingDirectPromptOnCss;
					g_pendingOnlineMenuIntent = false;
					g_pendingDirectPromptOnCss = false;
				}
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Rewriting SceneManager::replaceScene('{}' -> 'MeleeLocalSequenceScene') -> landing IDLE on {} Online CSS (mode={})",
					targetScene, BrandName(), static_cast<int>(mode));
				// Ensure GlobalGameContext mode ID is Regular 4P Smash (0x01) when entering local CSS from Online menus!
				SaveOfflineRulesIfNeeded();
				WriteBE32(kVaGlobalModeId, 0x01u);
				// Rewrite SceneRequest in-place to "MeleeLocalSequenceScene" so native CSS loads smoothly!
				const uint32_t origR3 = ctx.gpr[3];
				const uint32_t origR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMeleeLocalSeqSceneName);
				ctx.gpr[3] = origR3;
				ctx.gpr[4] = origR4;
				UpdateSceneNameFromGuestArg(origR4 + 8u);
				// ALWAYS land IDLE on Online CSS so the player picks their fighter first and presses START to search!
				{
					std::lock_guard lk(g_mtx);
					g_deferredQueue.Clear();
					g_onlineCssSession = true;
					g_onCssLive = false;
					g_wasOnCss = false;
					g_cssExitingToMenu = false;
					g_cssEntryLifecycle.ArmEntry(Rollback::GetBootSwapCount());
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_onlineCssLock = false;
					g_roomBarFocused = false;
					g_roomLocalReady = false;
					g_inRoomSessionMode = false;
					g_inTwosPartyMode = false;
					g_activeSearchMode = mode;
					g_activeConnectCode = code;
					g_codePrompt = CodePromptKind::None;
					g_codePromptError.clear();
					g_cssBoundLumenTexts.clear();
					g_cssReadyBannerShown = false;
					g_cssMsbtRefreshPending = true;
					g_cssLastSearchSecRendered = UINT32_MAX;
					g_cssLastCharPickSecRendered = -1;
				}
				EnsureBrawlOnlineCoreInit();
				UpdateOnlineCssMsbtOverrides();
				if (openPrompt)
					OpenCodePrompt(CodePromptKind::DirectConnectCode);
			}
			else if (targetScene == "MeleeFriendSequenceScene" && g_hasSceneReqSetName)
			{
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Rewriting SceneManager::replaceScene('MeleeFriendSequenceScene' -> 'MeleeLocalSequenceScene') -> creating {} Room", BrandName());
				WriteBE32(kVaGlobalModeId, 0x01u);
				const uint32_t origR3 = ctx.gpr[3];
				const uint32_t origR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, origR4, kVaMeleeLocalSeqSceneName);
				ctx.gpr[3] = origR3;
				ctx.gpr[4] = origR4;
				UpdateSceneNameFromGuestArg(origR4 + 8u);
				RoomCreate(true, false);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// BattleResourceManager::DestroyAllSlots (USA v304 0x030C2958, leaf=false):
	// Retail MeleeLocalSequenceScene::OnExit (0x02176A04 -> 0x02A4C788 -> 0x030C2958) destroys
	// all 22 resource slots assuming fighter/stage async preloads on BattleResourceManager+0x80
	// (MultitaskEngine, Core 2) were already drained by CSS exit (0x02A4C6F0). When a forced
	// SceneReplace bypasses 0x02A4C6F0 while Core 2 is still running 0x030C1098 -> 0x030C0828 ->
	// 0x030BEEE0 -> 0x0289A050, ~FighterResource (0x030BE8C0 -> 0x02898D74) zeroes map._Myhead
	// out from under Core 2, causing a 0xc0000005 READ at 0x00000004 (#586). Yield cleanly via
	// retail OSSleepMsWrapper (0x033FCBBC) until MultitaskEngine is idle before freeing any slot.
	PoyoBridge::GuestHookAction HookBattleResourceManagerDestroyAllSlots(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (Rollback::IsResimulating() || !g_hasOsSleepMsWrapper)
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t resMgr = ctx.gpr[3];
		if (resMgr < 0x10000000u ||
		    !memory_isAddressRangeAccessible(
		        resMgr + kBattleResourceMgrMultitaskOff,
		        kMultitaskCurrentTaskOff + 4u))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t meBase = resMgr + kBattleResourceMgrMultitaskOff;
		uint32_t queued = ReadBE32(meBase + kMultitaskQueuedCountOff);
		uint32_t running = ReadBE32(meBase + kMultitaskRunningCountOff);
		uint32_t curTask = ReadBE32(meBase + kMultitaskCurrentTaskOff);
		if (!IsBattleResourceMultitaskBusy(queued, running, curTask))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		const uint32_t savedR5 = ctx.gpr[5];
		const uint32_t savedR6 = ctx.gpr[6];
		uint32_t ticks = 0u;
		while (ticks < kBattleResMultitaskDrainMaxTicks &&
		       IsBattleResourceMultitaskBusy(queued, running, curTask))
		{
			PoyoBridge::CallGuest(ctx, kVaOsSleepMsWrapper, 10u);
			++ticks;
			queued = ReadBE32(meBase + kMultitaskQueuedCountOff);
			running = ReadBE32(meBase + kMultitaskRunningCountOff);
			curTask = ReadBE32(meBase + kMultitaskCurrentTaskOff);
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
		ctx.gpr[5] = savedR5;
		ctx.gpr[6] = savedR6;
		cemuLog_log(LogType::Force,
			"[Smash4OnlineUI] Drained BattleResourceManager MultitaskEngine before DestroyAllSlots (resMgr=0x{:08x} waitedMs={} remQueued={} remRunning={} remTask=0x{:08x})",
			resMgr, ticks * 10u, queued, running, curTask);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCharaFaceOnEvent(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// CharaFace::OnEvent (USA v304 0x028B0380, leaf=true): suppress portrait refreshes
		// while leaving CSS for Match Launch, Waiting Room staging, or Stage Select exit.
		if (IsCssVisualRefreshSuppressedDuringTransition())
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCharaFaceOnHover(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// CharaFace::OnHover (USA v304 0x028B0560, leaf=true): suppress hover portrait updates
		// while leaving CSS for Match Launch, Waiting Room staging, or Stage Select exit.
		if (IsCssVisualRefreshSuppressedDuringTransition())
			return PoyoBridge::GuestHookAction::Return;
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// ModelDeferredDestroyQueue::Update (USA v304 0x03306830, leaf=false): strictly active ONLY in
	// offline --training-modpack launches (#500/#502). Retail Smash 4 skips draining the deferred-model
	// destroy queue whenever a 3D model was created on the same frame (*(uint8_t*)0x10573F28 != 0),
	// starving the fixed 2.0 MiB ExpHeap (0x10575A3C) under per-frame training-modpack 3D effect spawns.
	PoyoBridge::GuestHookAction HookModelDeferredDestroyQueueUpdate(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		if (!LaunchSettings::IsTrainingModpackLaunch())
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (memory_isAddressRangeAccessible(kVaModelDeferredDestroyCount, 4u) &&
		    memory_isAddressRangeAccessible(kVaModelDeferredDestroyCreatedFlag, 1u))
		{
			const uint32_t pendingDestroyCount = ReadBE32(kVaModelDeferredDestroyCount);
			if (ShouldUnstarveTrainingModelGc(true, pendingDestroyCount))
				WriteU8(kVaModelDeferredDestroyCreatedFlag, 0u);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookEnterState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t thisPtr = ctx.gpr[3];
		bool runDeferredSssSetup = false;
		MatchSetup deferredSetup{};
		uint32_t topState = UINT32_MAX;
		if (thisPtr >= 0x10000000u && memory_isAddressRangeAccessible(thisPtr + 0xA0u, 0x44u))
		{
			// Verified from StateMachine::GetTopState (0x03400324):
			// idx = *(be32*)(stateMachine + 0x40), topState = *(be32*)(stateMachine + idx * 4).
			const uint32_t idx = ReadBE32(thisPtr + 0xE0u);
			if (idx < 16u)
				topState = ReadBE32(thisPtr + 0xA0u + idx * 4u);
		}
		{
			std::lock_guard lk(g_mtx);
			g_seqSceneThis = thisPtr;
			if (topState == 2u && g_onlineMenuTransitionState.sssPreBuildSetup.exchange(false, std::memory_order_acq_rel))
			{
				deferredSetup = g_activeSetup;
				runDeferredSssSetup = true;
			}
		}
		if (runDeferredSssSetup)
			InjectPreBuildMatchSetup(deferredSetup);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	void HookMainLoopSeamPre(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		DisarmMatchLaunchCurtainIfTimedOut();
		Smash4AudioRollback::DrainPendingStops(ctx);
#if defined(ENABLE_4GLORY_PLUGIN)
		ForGloryOnline::Extensions::DrainPendingSoundSettingsSync(ctx);
#endif
		DrainAndPollNativePopup(ctx);
		if (TryConsumePendingSceneReplace(ctx))
			return;

		if (g_postStrikeCharPick.popSssToCss.exchange(false, std::memory_order_acq_rel))
		{
			uint32_t seqThis = 0u;
			{
				std::lock_guard lk(g_mtx);
				seqThis = g_seqSceneThis;
			}
			BeginSssReturnToCssRetry();
			PopStageSelectSceneToCssGuest(ctx, seqThis);
			return;
		}

		if (g_pendingEnterStageSelect.exchange(false, std::memory_order_acq_rel))
		{
			uint32_t sceneThis = 0;
			uint32_t cssThis = 0;
			MatchSetup setupCopy{};
			{
				std::lock_guard lk(g_mtx);
				sceneThis = g_seqSceneThis;
				cssThis = g_cssSceneThis;
				setupCopy = g_activeSetup;
			}
			const uint32_t seqMgr = (sceneThis >= 0x10000000u && memory_isAddressRangeAccessible(sceneThis, 4))
				? ReadBE32(sceneThis)
				: 0u;
			const uint32_t curScene = (seqMgr >= 0x01000000u && memory_isAddressRangeAccessible(seqMgr + 0x44u, 4))
				? ReadBE32(seqMgr + 0x44u)
				: 0u;
			const uint8_t curIsExiting = (curScene >= 0x10000000u && memory_isAddressRangeAccessible(curScene + 0x51u, 1))
				? ReadU8(curScene + 0x51u)
				: 0u;
			const bool cssIsLiveTop = (cssThis >= 0x10000000u) &&
			                          (curScene == 0u || curScene == cssThis) &&
			                          (curIsExiting == 0u);
			const uint32_t readyBannerPtr = (cssIsLiveTop && memory_isAddressRangeAccessible(cssThis + 468u, 4))
				? ReadBE32(cssThis + 468u)
				: 0u;
			const bool readyBannerAccessible = (readyBannerPtr >= 0x10000000u && memory_isAddressRangeAccessible(readyBannerPtr, 0x30u));
			const bool sssLive = (g_sssLifecycle.load(std::memory_order_acquire) == SssSceneLifecycle::Live);
			SssTransitionAction action = ResolveSssTransitionAction(
				sceneThis, seqMgr, cssThis, readyBannerAccessible ? readyBannerPtr : 0u,
				sssLive, g_hasBuildMatchFromCss, g_hasStateStackReplaceTop, g_hasPopScene);
			if (action == SssTransitionAction::TriggerNativeCssExit)
			{
				// Verify retail USA v304 CharacterSelectBaseScene::update (0x020532A4) exit
				// preconditions before relying on TriggerNativeCssExit. If CSS is not in state 3
				// or any modal/busy flag blocks 0x02051D90, fall straight to PopTopSceneAndState2.
				const uint32_t cssNextState = memory_isAddressRangeAccessible(cssThis + 336u, 4u)
					? ReadBE32(cssThis + 336u)
					: 0u;
				const uint8_t cssFlag473 = memory_isAddressRangeAccessible(cssThis + 473u, 1u)
					? ReadU8(cssThis + 473u)
					: 1u;
				const uint8_t cssFlag503 = memory_isAddressRangeAccessible(cssThis + 503u, 1u)
					? ReadU8(cssThis + 503u)
					: 1u;
				const uint8_t cssFlag916 = memory_isAddressRangeAccessible(cssThis + 916u, 1u)
					? ReadU8(cssThis + 916u)
					: 1u;
				bool subDialogBusy = false;
				if (memory_isAddressRangeAccessible(0x102F72D8u, 4u))
				{
					const uint32_t dlgObj = ReadBE32(0x102F72D8u);
					if (dlgObj >= 0x10000000u && memory_isAddressRangeAccessible(dlgObj + 24u, 1u))
						subDialogBusy = (ReadU8(dlgObj + 24u) != 0u);
				}
				if (!CanTriggerNativeCssReadyExit(cssNextState, subDialogBusy, cssFlag503, cssFlag473, cssFlag916))
				{
					if (IsValidGuestSceneManagerVa(seqMgr) && g_hasPopScene)
					{
						cemuLog_log(LogType::Force,
							"[Smash4Online] CSS exit preconditions blocked (nextState={} dlg={} f503={} f473={} f916={}) -> escalating straight to PopTopSceneAndState2",
							cssNextState, subDialogBusy ? 1 : 0, cssFlag503, cssFlag473, cssFlag916);
						action = SssTransitionAction::PopTopSceneAndState2;
					}
				}
			}
			if (action != SssTransitionAction::None)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: entering native StageSelectScene (seqThis=0x{:08x} seqMgr=0x{:08x} cssThis=0x{:08x} banner=0x{:08x} sssLive={} action={} hasES2={})",
					sceneThis, seqMgr, cssThis, readyBannerPtr, sssLive ? 1 : 0, static_cast<unsigned>(action), g_hasEnterState2 ? 1 : 0);
				if (ShouldDeferPreBuildMatchSetupForSssTransition(action))
				{
					// Defer match-slot writes until EnterState(2) after CSS finalizes so live CSS
					// never flashes a swapped opponent/random portrait during Ready-To-Fight exit.
					g_onlineMenuTransitionState.sssPreBuildSetup.store(true, std::memory_order_release);
				}
				else
				{
					g_onlineMenuTransitionState.sssPreBuildSetup.store(false, std::memory_order_release);
					InjectPreBuildMatchSetup(setupCopy);
				}
				{
					std::lock_guard lk(g_mtx);
					g_sssEnterTransition.Begin(Smash4MonotonicNowMs(), action);
				}
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				if (action == SssTransitionAction::TriggerNativeCssExit)
				{
					// Stabilize readyBanner state before calling 0x028AE254 ("press") so
					// readyBanner::updateDisplay (0x028AED58) / update (0x028AEAA4) cannot
					// overwrite mc44 when HookCssIsReadyToFight transitions 1 -> 0.
					if (IsGuestWritable(readyBannerPtr + 24u, 9u))
					{
						WriteBE32(readyBannerPtr + 24u, 2u);
						WriteBE32(readyBannerPtr + 28u, 0xFFFFFFFFu);
						WriteU8(readyBannerPtr + 32u, 0u);
					}
					WriteU8(cssThis + 464u, 1u);
					PoyoBridge::CallGuest(ctx, 0x028AE254u, readyBannerPtr);
					cemuLog_log(LogType::Force, "[Smash4Online] Triggered vanilla CSS exit (cssThis+464=1)");
				}
				else if (action == SssTransitionAction::PopTopSceneAndState2)
				{
					// Top scene is already StageSelectScene (or CSS without a valid readyBanner):
					// pause RankedSss mutations while popping the old scene, clear any pending StateQueue,
					// pop via seqMgr, and request State 2 so MeleeLocalSequenceScene::EnterState(2) pushes
					// a fresh StageSelectScene cleanly after v15_Finalize completes (never double-push).
					SssSceneLifecycle nextLifecycle = SssSceneLifecycle::AwaitingState2;
#if defined(ENABLE_4GLORY_PLUGIN)
					if (sssLive && IsForGloryMode() && ForGloryOnline::Extensions::IsRankedSssActive())
					{
						ForGloryOnline::Extensions::SetRankedSssEngaged(false);
						nextLifecycle = SssSceneLifecycle::AwaitingState2ReengageRanked;
					}
#endif
					ClearStuckFadeOutIfNeeded(ctx);
					PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, sceneThis);
					if (g_hasStateQueueClear)
						PoyoBridge::CallGuest(ctx, kVaStateQueueClear, sceneThis + 0x8Cu);
					g_sssLifecycle.store(nextLifecycle, std::memory_order_release);
					if (curScene != 0u && curIsExiting == 0u)
						PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
					PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, sceneThis + 0xA0u, 2u);
					cemuLog_log(LogType::Force, "[Smash4Online] Popped top scene via seqMgr=0x{:08x} & requested State 2 (sssLive={})",
						seqMgr, sssLive ? 1 : 0);
				}
				else // RequestState2Direct
				{
					ClearStuckFadeOutIfNeeded(ctx);
					PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, sceneThis);
					if (g_hasStateQueueClear)
						PoyoBridge::CallGuest(ctx, kVaStateQueueClear, sceneThis + 0x8Cu);
					g_sssLifecycle.store(SssSceneLifecycle::AwaitingState2, std::memory_order_release);
					PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, sceneThis + 0xA0u, 2u);
					cemuLog_log(LogType::Force, "[Smash4Online] Requested MeleeLocalSequenceScene State 2 directly (seqThis=0x{:08x})",
						sceneThis);
				}
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
				return;
			}
		}

		// Watchdog for in-flight CSS -> StageSelectScene transition before StageSelectScene mounts:
		// (1) Pump S4SS (except while RankedSssPlugin is temporarily disengaged awaiting EnterState2
		//     re-engagement) and handle g_sssPeerLeftRemote even if StageSelectScene has not mounted yet.
		// (2) Escalate stalled TriggerNativeCssExit -> PopTopSceneAndState2 after 2.5s, retry State 2,
		//     and fail-open cleanly to CSS if StageSelectScene still cannot mount (zero permanent black screen).
		if (g_inOnlineStageStrike.load(std::memory_order_acquire) &&
		    g_sssLifecycle.load(std::memory_order_acquire) != SssSceneLifecycle::Live)
		{
			const SssSceneLifecycle preMountLc = g_sssLifecycle.load(std::memory_order_acquire);
			if (ShouldPumpS4ssDuringPreMountWatchdog(preMountLc))
				(void)PumpS4ssSocket();
			if (g_sssPeerLeftRemote.exchange(false, std::memory_order_acq_rel))
			{
				cemuLog_log(LogType::Force,
					"[Smash4Online] Peer left S4SS while StageSelectScene was still mounting -> recovering cleanly to CSS");
				HandleSssPeerLeftToCss(ctx);
				return;
			}
			SssEnterEscalationAction escAction = SssEnterEscalationAction::None;
			uint32_t escRetries = 0u;
			uint32_t sceneThis = 0u;
			MatchSetup setupCopy{};
			{
				std::lock_guard lk(g_mtx);
				escAction = g_sssEnterTransition.Tick(Smash4MonotonicNowMs());
				escRetries = g_sssEnterTransition.state2Retries;
				if (escAction != SssEnterEscalationAction::None)
				{
					sceneThis = g_seqSceneThis;
					setupCopy = g_activeSetup;
				}
			}
			if (escAction == SssEnterEscalationAction::EscalatePopToState2 ||
			    escAction == SssEnterEscalationAction::RetryState2Direct)
			{
				const uint32_t seqMgr = (sceneThis >= 0x10000000u && memory_isAddressRangeAccessible(sceneThis, 4u))
					? ReadBE32(sceneThis)
					: 0u;
				const bool seqMgrOk = IsValidGuestSceneManagerVa(seqMgr) &&
				                      memory_isAddressRangeAccessible(seqMgr + 0x44u, 4u);
				const uint32_t curScene = seqMgrOk ? ReadBE32(seqMgr + 0x44u) : 0u;
				const uint8_t curIsExiting = (curScene >= 0x10000000u && memory_isAddressRangeAccessible(curScene + 0x51u, 1u))
					? ReadU8(curScene + 0x51u)
					: 0u;
				if (sceneThis >= 0x10000000u && g_hasBuildMatchFromCss && g_hasStateStackReplaceTop)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] SssEnterTransition watchdog action={} retry={} (seqThis=0x{:08x} seqMgr=0x{:08x} cur=0x{:08x} exit={})",
						static_cast<unsigned>(escAction), escRetries, sceneThis, seqMgr, curScene, curIsExiting);
					if (g_onlineMenuTransitionState.sssPreBuildSetup.exchange(false, std::memory_order_acq_rel))
						InjectPreBuildMatchSetup(setupCopy);
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					ClearStuckFadeOutIfNeeded(ctx);
					PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, sceneThis);
					if (g_hasStateQueueClear)
						PoyoBridge::CallGuest(ctx, kVaStateQueueClear, sceneThis + 0x8Cu);
					const SssSceneLifecycle retryLc =
						NextSssLifecycleForState2Retry(g_sssLifecycle.load(std::memory_order_acquire));
					g_sssLifecycle.store(retryLc, std::memory_order_release);
					if (seqMgrOk && g_hasPopScene && curScene != 0u && curIsExiting == 0u)
						PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
					PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, sceneThis + 0xA0u, 2u);
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					return;
				}
			}
			else if (escAction == SssEnterEscalationAction::FailOpenToCss)
			{
				cemuLog_log(LogType::Force,
					"[Smash4Online] SssEnterTransition watchdog exhausted without StageSelectScene mounting -> failing open cleanly to CSS");
				FailOpenStalledSssEnterToCss(ctx);
				return;
			}
		}

		if (g_pendingEnterPractice.exchange(false, std::memory_order_acq_rel))
		{
			const State curPracticeState = g_state.load(std::memory_order_acquire);
			const bool isRoomWaitingNow = g_waitingRoomState.isRoomWaiting.load(std::memory_order_acquire);
			bool inRoomNow = false;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
			}
			bool practiceEntryAllowed = IsPracticeSceneAllowedForState(curPracticeState, inRoomNow, isRoomWaitingNow);
			if (practiceEntryAllowed && isRoomWaitingNow)
			{
				const auto rmCheck = GetEffectiveRoomSnapshot();
				uint8_t occCnt = 0u;
				for (const auto& sl : rmCheck.slots)
				{
					if (sl.occupied)
						++occCnt;
				}
				if (!rmCheck.inRoom ||
				    rmCheck.visibility != BrawlOnlineCore::RoomVisibility::Public ||
				    rmCheck.roomStatus != 0u ||
				    occCnt != 1u)
				{
					practiceEntryAllowed = false;
					g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
					{
						std::lock_guard lk(g_mtx);
						g_onlineCssLock = false;
					}
					BumpFilterSnapEpoch();
					cemuLog_log(LogType::Force,
						"[Smash4Online] Aborted Public Room Waiting Room entry before CSS pop (inRoom={}, vis={}, status={}, occ={})",
						rmCheck.inRoom ? 1 : 0, static_cast<unsigned>(rmCheck.visibility),
						static_cast<unsigned>(rmCheck.roomStatus), static_cast<unsigned>(occCnt));
				}
			}
			if (practiceEntryAllowed)
			{
				uint32_t seqThis = 0;
				uint8_t fid = 0xFFu;
				uint8_t cid = 0u;
				uint32_t remMiiSlot = kMiiSlotInvalid;
				bool onCssLiveBeforePractice = false;
				bool allowCustomMiiSize = false;
				std::string tag;
				bool hasKc = false;
				std::array<uint8_t, 60> kc{};
				{
					std::lock_guard lk(g_mtx);
					seqThis = g_seqSceneThis;
					onCssLiveBeforePractice = g_onCssLive;
					fid = g_rememberedFighterId;
					cid = g_rememberedCostumeId;
					remMiiSlot = g_rememberedMiiSlot;
				}
				// Capture the player's authentic pre-Practice CSS pick (including Random 0/200)
				// BEFORE rolling a concrete Practice-only fighter for PracticeScene.
				if (onCssLiveBeforePractice)
				{
					uint8_t liveFid = 0xFFu;
					uint8_t liveCid = 0u;
					if (ReadLocalCssPick(liveFid, liveCid) && liveFid != 0xFFu)
					{
						fid = liveFid;
						cid = liveCid;
					}
				}
				const uint8_t prePracticeFid = fid;
				const uint8_t prePracticeCid = cid;
				allowCustomMiiSize = GetActiveOnlineCustomMiiSize();
				int practiceLocalCssSlot = 0;
				{
					std::lock_guard lk(g_mtx);
					if (g_inRoomSessionMode && g_lastRoomLocalSlot >= 0 && g_lastRoomLocalSlot < 4)
						practiceLocalCssSlot = g_lastRoomLocalSlot;
				}
				SyncLivePracticeKeyConfigAndTag(practiceLocalCssSlot, kc, hasKc, tag);
				SeedInitialLocalPadSourceIfUnchosen();
				const LocalOnlinePadBinding practicePad = LoadLocalOnlinePadBinding();
				const auto activeSrc = practicePad.source;
				const uint32_t activeGcPort = practicePad.gcPort;
				const int8_t practicePadSlot = ResolveRetailPadSlot(practicePad);
				if (fid == 0xFFu || IsRandomFighterId(fid))
				{
					static std::atomic<uint64_t> s_practiceSessionSeed{ 0u };
					static std::atomic<uint32_t> s_practiceRandomRollSeq{ 0u };
					uint64_t sessionSeed = s_practiceSessionSeed.load(std::memory_order_relaxed);
					if (sessionSeed == 0u)
					{
						const uint64_t candidate = Rollback::GetBootSwapCount() | 1ULL;
						(void)s_practiceSessionSeed.compare_exchange_strong(
							sessionSeed, candidate, std::memory_order_relaxed);
						sessionSeed = s_practiceSessionSeed.load(std::memory_order_relaxed);
					}
					const uint32_t rollSeq = s_practiceRandomRollSeq.fetch_add(1u, std::memory_order_relaxed);
					const std::string practiceSessionId = "practice-queue-" + std::to_string(sessionSeed);
					const bool includeDlc = ResolveRandomRosterIncludesDlc();
					std::vector<uint8_t> dynamicRoster;
					Smash4Theme::GetEligibleRandomFighters(includeDlc, dynamicRoster);
					const std::span<const uint8_t> baseRoster = !dynamicRoster.empty()
						? std::span<const uint8_t>(dynamicRoster)
						: smash4_online::eligible_random_fighter_roster(includeDlc);
					std::vector<uint8_t> ownedRoster;
					smash4_online::filter_roster_by_missing_dlc_mask(
						baseRoster, GetLocalMissingDlcFighterMask(), ownedRoster);
					const std::span<const uint8_t> roster = !ownedRoster.empty()
						? std::span<const uint8_t>(ownedRoster)
						: baseRoster;
					const auto costumePolicy = smash4_online::decode_random_slot_costume_policy(
						GetLocalRandomCostumePrefByte());
					const auto roll = smash4_online::roll_random_fighter_for_slot(
						practiceSessionId, rollSeq, 0u, roster,
						&ResolveFighterCostumeCount, costumePolicy);
					fid = roll.fighter_id;
					cid = roll.costume_id;
				}
				const uint32_t seqMgr = (seqThis >= 0x10000000u && memory_isAddressRangeAccessible(seqThis, 4))
					? ReadBE32(seqThis)
					: 0u;
				const uint32_t sceneReqVa = VaSceneReqScratch();
				const bool canLaunch = seqThis >= 0x10000000u &&
				                       seqMgr >= 0x01000000u &&
				                       memory_isAddressRangeAccessible(seqMgr, 0x134u) &&
				                       sceneReqVa != 0u && memory_isAddressRangeAccessible(sceneReqVa, 72) &&
				                       g_hasBuildMatchFromCss &&
				                       g_hasPopScene &&
				                       g_hasStateStackReplaceTop &&
				                       g_hasStateQueueClear &&
				                       g_hasStateQueuePush &&
				                       g_hasReplaceSceneIfNamed &&
				                       g_hasScenePush &&
				                       g_hasSceneReqSetName;
				if (canLaunch)
				{
					const WaitingRoomConfig wrCfg = GetLocalWaitingRoomConfigFromEnv();
					MatchSetup ps{};
					ps.stageId = 0xCEu; // OnlineTraining_f (UI table ID 206 -> internal 0x62)
					ps.stageForm = 0u;
					ps.bgmId = 0xFFu;
					ps.stockCount = 0u;
					ps.timeMinutes = 0u;
					ps.pauseEnabled = false;
					ps.autoSkipResults = false;
					ps.startNetSession = false;
					ps.matchSeed = 0x5052414354494345ULL ^ Rollback::GetBootSwapCount();
					ps.players[0].active = true;
					ps.players[0].isCpu = false;
					ps.players[0].fighterId = fid;
					ps.players[0].costumeId = cid;
					ps.players[0].padSlot = practicePadSlot;
					ps.players[0].nametag = tag;
					ps.players[0].hasKeyConfig = hasKc;
					ps.players[0].keyConfig = kc;
					ps.allowCustomMiiSize = allowCustomMiiSize;
					PopulateLocalPlayerMiiForSlot(0u, ps.allowCustomMiiSize, remMiiSlot, ps.players[0]);
					if (wrCfg.SpawnCpu())
					{
						uint8_t cpuFid = 4u;
						uint8_t cpuCid = 0u;
						ResolveWaitingRoomCpuPick(
							fid, cid, ResolveFighterCostumeCount(fid), cpuFid, cpuCid);
						ps.players[1].active = true;
						ps.players[1].isCpu = true;
						ps.players[1].padSlot = -1;
						ps.players[1].cpuLevel = ClampWaitingRoomCpuLevel(wrCfg.cpuLevel);
						ps.players[1].fighterId = cpuFid;
						ps.players[1].costumeId = cpuCid;
						ps.players[1].teamId = 1u;
					}

					{
						std::lock_guard lk(g_mtx);
						g_prePracticeCssPick.Capture(prePracticeFid, prePracticeCid);
						if (prePracticeFid != 0xFFu)
						{
							g_hasRememberedPick = true;
							g_rememberedFighterId = prePracticeFid;
							g_rememberedCostumeId = prePracticeCid;
						}
						g_activeSetup = ps;
						g_onCssLive = false;
						g_onlineCssLock = true;
					}
					const uint32_t savedR3 = ctx.gpr[3];
					const uint32_t savedR4 = ctx.gpr[4];
					// Pop CSS cleanly first and enter MeleeLocalSequenceScene state 3 (LaunchMelee)
					// WITHOUT overwriting kVaCssSelectionBlock before CSS finishes tearing down;
					// HookLaunchMelee runs InjectPreBuildMatchSetup + kVaStageSetPractice(1u) +
					// ApplyPostBuildMatchSetup after CSS has finalized.
					g_awaitingPracticeLaunch.store(true, std::memory_order_release);
					g_awaitingEnterState3.store(true, std::memory_order_release);
					PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
					PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, seqThis + 0xA0u, 3u);
					ctx.gpr[3] = savedR3;
					ctx.gpr[4] = savedR4;
					cemuLog_log(LogType::Force, "[Smash4Online] Popping CSS -> staging PracticeScene waiting room (fid={}, cid={}, cpu={}, cpuFid={}, cpuCid={}, cpuLv={}, roomWaiting={}, prePracticeFid={}, prePracticeCid={}, padSlot={}, src={}, gcPort={}, seq=0x{:08x}, mgr=0x{:08x})",
						static_cast<unsigned>(fid), static_cast<unsigned>(cid),
						ps.players[1].active ? 1 : 0,
						static_cast<unsigned>(ps.players[1].fighterId),
						static_cast<unsigned>(ps.players[1].costumeId),
						static_cast<unsigned>(ps.players[1].cpuLevel),
						isRoomWaitingNow ? 1 : 0,
						static_cast<unsigned>(prePracticeFid), static_cast<unsigned>(prePracticeCid),
						static_cast<int>(practicePadSlot),
						static_cast<unsigned>(activeSrc), activeGcPort, seqThis, seqMgr);
					return;
				}
				if (isRoomWaitingNow)
				{
					g_waitingRoomState.isRoomWaiting.store(false, std::memory_order_release);
					std::lock_guard lk(g_mtx);
					g_onlineCssLock = false;
				}
				cemuLog_log(LogType::Force, "[Smash4Online] Cannot enter PracticeScene (seq=0x{:08x} mgr=0x{:08x} build={} qClr={} qPush={} rep={} push={} setName={}) - staying on CSS",
					seqThis, seqMgr, g_hasBuildMatchFromCss ? 1 : 0, g_hasStateQueueClear ? 1 : 0,
					g_hasStateQueuePush ? 1 : 0, g_hasReplaceSceneIfNamed ? 1 : 0, g_hasScenePush ? 1 : 0,
					g_hasSceneReqSetName ? 1 : 0);
			}
		}

		// PracticeSceneCtrl never calls MeleeSceneCtrl's intro/GO transitions (0x02E47F70 / 0x02E48080 / 0x02E49F94)
		// and zeroes FighterManager +0xA5/+0xAD during init, leaving fighters stuck at status 0xFF in PracticeScene.
		// Once PracticeScene spawns P1 (and optional P2 CPU) at status 0xFF, transition them cleanly into Wait and re-enable controls once.
		{
			const bool inPracticeNow = g_inPracticeQueue.load(std::memory_order_acquire);
			const bool isRoomWaitingNow = g_waitingRoomState.isRoomWaiting.load(std::memory_order_acquire);
			bool inRoomNow = false;
			bool expectCpuSlot1 = false;
			if (inPracticeNow)
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
				expectCpuSlot1 = g_activeSetup.players[1].active && g_activeSetup.players[1].isCpu;
			}
			if (inPracticeNow &&
			    IsPracticeSceneAllowedForState(g_state.load(std::memory_order_acquire), inRoomNow, isRoomWaitingNow))
			{
				// Keep BattleMapper slot 0 pad binding (0x102F7038 -> +0x2F4) synced with the live local
				// controller source (GameCube Port 1..8 = 9..16, Pro/KPAD 0..6 = 2..8, GamePad/VPAD 0 = 0)
				// so players can control P1 immediately with any port/channel or hot-switch mid-Waiting-Room.
				constexpr uint32_t kVaBattleMapperPtr = 0x102F7038u;
				const LocalOnlinePadBinding livePad = LoadLocalOnlinePadBinding();
				const auto liveSrc = livePad.source;
				const uint32_t liveGcPort = livePad.gcPort;
				const uint32_t wantPadSlot = static_cast<uint32_t>(static_cast<int32_t>(ResolveRetailPadSlot(livePad)));
				const uint32_t battleMapper = memory_isAddressRangeAccessible(kVaBattleMapperPtr, 4u)
					? ReadBE32(kVaBattleMapperPtr)
					: 0u;
				if (battleMapper >= 0x10000000u && memory_isAddressRangeAccessible(battleMapper + 0x2F4u, 4u))
				{
					const uint32_t boundPad = ReadBE32(battleMapper + 0x2F4u);
					if (boundPad != wantPadSlot)
					{
						WriteBE32(battleMapper + 0x2F4u, wantPadSlot);
						WriteU8(kVaMatchPlayerSetupBase + 0x09u, static_cast<uint8_t>(wantPadSlot));
						cemuLog_log(LogType::Force, "[Smash4Online] Rebound PracticeScene P1 padSlot {} -> {} (src={}, gcPort={})",
							boundPad, wantPadSlot, static_cast<unsigned>(liveSrc), liveGcPort);
					}
				}

				if (!g_practiceFighterActivated.load(std::memory_order_acquire) && g_hasPracticeActivateHelpers)
				{
					const uint32_t frameNow = memory_isAddressRangeAccessible(kVaMatchFrameCounter, 4) ? ReadBE32(kVaMatchFrameCounter) : 0u;
					const uint32_t fm = memory_isAddressRangeAccessible(kVaFighterManagerPtr, 4) ? ReadBE32(kVaFighterManagerPtr) : 0u;
					if (frameNow >= 5u &&
					    fm >= 0x10000000u &&
					    memory_isAddressRangeAccessible(fm + 0x18u, 0x30u) &&
					    memory_isAddressRangeAccessible(fm + 0xA5u, 0x10u))
					{
						const uint32_t rawSlotCnt = ReadBE32(fm + 0x18u);
						const uint32_t slotCnt = std::min<uint32_t>(rawSlotCnt > 0u ? rawSlotCnt : 2u, 8u);
						uint8_t activatedMask = g_waitingRoomState.activatedFighterMask.load(std::memory_order_acquire);
						const uint8_t targetMask = expectCpuSlot1 ? 0x03u : 0x01u;
						for (uint32_t slot = 0u; slot < slotCnt; ++slot)
						{
							const uint8_t bit = static_cast<uint8_t>(1u << slot);
							if ((activatedMask & bit) != 0u)
								continue;
							const uint32_t fp = ReadBE32(fm + 0x24u + slot * 4u);
							if (fp < 0x10000000u || !memory_isAddressRangeAccessible(fp + 0xDC0u, 8u))
								continue;
							const uint32_t subCnt = ReadBE32(fp + 0xDB4u);
							const uint32_t sub = (subCnt > 0u) ? ReadBE32(fp + 0xDC0u) : 0u;
							const uint32_t bObj = (sub >= 0x10000000u && memory_isAddressRangeAccessible(sub + 0x28u, 4u)) ? ReadBE32(sub + 0x28u) : 0u;
							const uint32_t stMod = (bObj >= 0x10000000u && memory_isAddressRangeAccessible(bObj + 0x20u, 4u)) ? ReadBE32(bObj + 0x20u) : 0u;
							if (stMod < 0x10000000u || !memory_isAddressRangeAccessible(stMod + 0x48u, 4u))
								continue;
							const uint32_t stBefore = ReadBE32(stMod + 0x48u);
							if (stBefore == 0xFFu)
							{
								const uint32_t savedR3 = ctx.gpr[3];
								const uint32_t savedR4 = ctx.gpr[4];
								WriteU8(fm + 0xA5u, 1u);
								WriteU8(fm + 0xADu, 1u);
								PoyoBridge::CallGuest(ctx, kVaFighterForceWaitFromEntry, fp);
								PoyoBridge::CallGuest(ctx, kVaFighterEnableControls, fp);
								PoyoBridge::CallGuest(ctx, kVaFighterSetActive, fp, 1u);
								ctx.gpr[3] = savedR3;
								ctx.gpr[4] = savedR4;
								cemuLog_log(LogType::Force, "[Smash4Online] Activated PracticeScene slot {} (fp=0x{:08x} padSlot={} stAfter=0x{:x})",
									slot, fp, slot == 0u ? wantPadSlot : 0xFFFFFFFFu, ReadBE32(stMod + 0x48u));
							}
							activatedMask |= bit;
						}
						g_waitingRoomState.activatedFighterMask.store(activatedMask, std::memory_order_release);
						if ((activatedMask & targetMask) == targetMask || ((activatedMask & 0x01u) != 0u && frameNow >= 30u))
							g_practiceFighterActivated.store(true, std::memory_order_release);
					}
				}
			}
		}

		if (!g_pendingForceLaunchGuest.load(std::memory_order_acquire)) [[likely]]
			return;

		uint32_t sceneThis = 0;
		MatchSetup setupCopy{};
		{
			std::lock_guard lk(g_mtx);
			if (!g_pendingForceLaunchGuest.exchange(false, std::memory_order_acq_rel))
				return;
			g_onCssLive = false;
			BumpFilterSnapEpoch();
			sceneThis = g_seqSceneThis;
			setupCopy = g_activeSetup;
		}
		if (sceneThis < 0x10000000u)
			return;

		const uint32_t seqMgr = memory_isAddressRangeAccessible(sceneThis, 4) ? ReadBE32(sceneThis) : 0u;
		const bool seqMgrOk = (seqMgr >= 0x01000000u && memory_isAddressRangeAccessible(seqMgr, 0x15Cu));
		const uint32_t curScene = seqMgrOk ? ReadBE32(seqMgr + 0x44u) : 0u;
		const uint8_t curIsExiting = (curScene >= 0x10000000u && memory_isAddressRangeAccessible(curScene + 0x51u, 1))
			? ReadU8(curScene + 0x51u)
			: 0u;
		const uint32_t enterCnt = seqMgrOk ? ReadBE32(seqMgr + 0x124u) : 0u;
		const uint32_t exitCnt = seqMgrOk ? ReadBE32(seqMgr + 0x128u) : 0u;
		const uint32_t transMode = seqMgrOk ? ReadBE32(seqMgr + 0x12Cu) : 0u;
		const LaunchMeleeTransitionAction launchAction = ResolveLaunchMeleeTransitionAction(
			sceneThis, seqMgrOk ? seqMgr : 0u, curScene, curIsExiting, g_hasPopScene, g_hasStateStackReplaceTop);
		ArmMatchLaunchTransitionCurtain();
		const uint32_t savedR3 = ctx.gpr[3];
		const uint32_t savedR4 = ctx.gpr[4];
		if (ShouldDeferMatchPreBuildUntilLaunchMelee(launchAction))
		{
			// Pop restored BaseSnapshot CharacterSelectNormalScene cleanly BEFORE running
			// SyncNativeRules + InjectPreBuildMatchSetup + BuildMatchFromCss inside HookLaunchMelee
			// so restored CSS never repaints mismatched slot portraits during teardown.
			cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: launching MeleeLocalSequenceScene state 3 (seq=0x{:08x} mgr=0x{:08x} cur=0x{:08x} exit={} ent={} ext={} mode={} action={})",
				sceneThis, seqMgr, curScene, static_cast<unsigned>(curIsExiting),
				enterCnt, exitCnt, transMode, static_cast<unsigned>(launchAction));
			if (g_hasStateQueueClear)
				PoyoBridge::CallGuest(ctx, kVaStateQueueClear, sceneThis + 0x8Cu);
			g_awaitingEnterState3.store(true, std::memory_order_release);
			if (launchAction == LaunchMeleeTransitionAction::PopTopAndRequestState3)
				PoyoBridge::CallGuest(ctx, kVaSceneManagerPopScene, seqMgr);
			PoyoBridge::CallGuest(ctx, kVaStateMachineRequestState, sceneThis + 0xA0u, 3u);
		}
		else if (launchAction == LaunchMeleeTransitionAction::FallbackLaunchDirect)
		{
			RoomRulesConfig launchRules{};
			launchRules.stocks = setupCopy.stockCount;
			launchRules.timeMinutes = setupCopy.timeMinutes;
			launchRules.teamAttack = setupCopy.teamAttack;
			launchRules.pauseNormal = setupCopy.pauseEnabled;
			(void)GetRoomRuleOverridesForMatch(
				launchRules.style, launchRules.damageRatio, launchRules.itemFrequency,
				launchRules.scoreDisplay, launchRules.damageGauge, launchRules.pauseNormal);
			launchRules.stocks = setupCopy.stockCount;
			launchRules.timeMinutes = setupCopy.timeMinutes;
			launchRules.teamAttack = setupCopy.teamAttack;
			launchRules.customFighters = setupCopy.customSpecialsEnabled;
			SyncNativeRules(ctx, setupCopy.teamBattle, launchRules);
			InjectPreBuildMatchSetup(setupCopy);
			PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, sceneThis);
			cemuLog_log(LogType::Force, "[Smash4Online] MainLoopSeam: fallback launching MeleeScene directly (this=0x{:08x} mgr=0x{:08x} cur=0x{:08x})",
				sceneThis, seqMgr, curScene);
			ApplyPostBuildMatchSetup(setupCopy, &ctx);
			PoyoBridge::CallGuest(ctx, kVaLaunchMelee, sceneThis);
		}
		ctx.gpr[3] = savedR3;
		ctx.gpr[4] = savedR4;
	}

	PoyoBridge::GuestHookAction HookMainLoopSeam(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		CheckAndLogModGraphicPackActivationOnce();
		HookMainLoopSeamPre(ctx);
		return RunMainLoopSeamOriginalWithStepPin(ctx);
	}

	PoyoBridge::GuestHookAction HookSeqUpdate(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		{
			std::lock_guard lk(g_mtx);
			g_seqSceneThis = ctx.gpr[3];
		}
		if (g_inPracticeQueue.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::Return;
		if (g_state.load(std::memory_order_acquire) != State::LaunchingMatch &&
		    g_pendingExitPracticeToCss.load(std::memory_order_acquire))
			return PoyoBridge::GuestHookAction::Return;
		// While waiting for CSS/SSS to finish popping after MainLoopSeam set state stack top to 2,
		// hold MeleeLocalSequenceScene::Update so EnterState(2) runs cleanly once the pop completes.
		const SssSceneLifecycle sssLc = g_sssLifecycle.load(std::memory_order_acquire);
		if (sssLc == SssSceneLifecycle::AwaitingState2 ||
		    sssLc == SssSceneLifecycle::AwaitingState2ReengageRanked)
		{
			if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
				g_sssUpdateFrames.store(0u, std::memory_order_release);
				ResetSssAbortReturnTracker();
			}
			else
				return PoyoBridge::GuestHookAction::Return;
		}
		// While waiting for CSS to finish popping after MainLoopSeam set state stack top to 3,
		// prevent MeleeLocalSequenceScene::Update(3) from seeing res=0 and skipping straight to
		// State5_ReturnToCSS -> State1 (PushCSS) before EnterState(3) invokes LaunchMelee.
		if (g_awaitingEnterState3.load(std::memory_order_acquire))
		{
			if (g_state.load(std::memory_order_relaxed) != State::LaunchingMatch &&
			    !g_awaitingPracticeLaunch.load(std::memory_order_acquire))
				g_awaitingEnterState3.store(false, std::memory_order_release);
			else
				return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookLaunchMelee(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		g_awaitingEnterState3.store(false, std::memory_order_release);
		g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		ResetSssAbortReturnTracker();
		const bool wasAwaitingPractice = g_awaitingPracticeLaunch.exchange(false, std::memory_order_acq_rel);
		const bool pendingExitPractice = g_pendingExitPracticeToCss.load(std::memory_order_acquire);
		const State curHookState = g_state.load(std::memory_order_acquire);
		const bool isLaunchingMatchNow = (curHookState == State::LaunchingMatch);
		if (wasAwaitingPractice || (pendingExitPractice && !isLaunchingMatchNow))
		{
			const bool isRoomWaitingNow = g_waitingRoomState.isRoomWaiting.load(std::memory_order_acquire);
			bool inRoomNow = false;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
			}
			bool launchAllowed = wasAwaitingPractice &&
				IsPracticeSceneAllowedForState(curHookState, inRoomNow, isRoomWaitingNow);
			if (launchAllowed && isRoomWaitingNow)
			{
				const auto rmCheck = GetEffectiveRoomSnapshot();
				uint8_t occCnt = 0u;
				for (const auto& sl : rmCheck.slots)
				{
					if (sl.occupied)
						++occCnt;
				}
				if (!rmCheck.inRoom ||
				    rmCheck.visibility != BrawlOnlineCore::RoomVisibility::Public ||
				    rmCheck.roomStatus != 0u ||
				    occCnt != 1u)
				{
					launchAllowed = false;
					g_waitingRoomState.exitPreserveTransport.store(true, std::memory_order_release);
					g_pendingExitPracticeToCss.store(true, std::memory_order_release);
					cemuLog_log(LogType::Force,
						"[Smash4Online] Peer joined or room changed during CSS pop - aborting PracticeScene launch cleanly (inRoom={}, vis={}, status={}, occ={})",
						rmCheck.inRoom ? 1 : 0, static_cast<unsigned>(rmCheck.visibility),
						static_cast<unsigned>(rmCheck.roomStatus), static_cast<unsigned>(occCnt));
					return PoyoBridge::GuestHookAction::Return;
				}
			}
			const uint32_t seqThis = ctx.gpr[3];
			const uint32_t seqMgr = (seqThis >= 0x10000000u && memory_isAddressRangeAccessible(seqThis, 4))
				? ReadBE32(seqThis)
				: 0u;
			const uint32_t sceneReqVa = VaSceneReqScratch();
			const bool canStageGuestScene =
				seqMgr >= 0x01000000u && memory_isAddressRangeAccessible(seqMgr, 0x134u) &&
				sceneReqVa != 0u && memory_isAddressRangeAccessible(sceneReqVa, 72);
			const LaunchMeleePracticeAction stagingAction = ResolveLaunchMeleePracticeStagingAction(
				wasAwaitingPractice, pendingExitPractice, isLaunchingMatchNow, launchAllowed, canStageGuestScene);
			if (stagingAction == LaunchMeleePracticeAction::AbortAndReturnToCss)
			{
				if (isRoomWaitingNow)
					g_waitingRoomState.exitPreserveTransport.store(true, std::memory_order_release);
				g_pendingExitPracticeToCss.store(true, std::memory_order_release);
				cemuLog_log(LogType::Force,
					"[Smash4Online] Aborted PracticeScene staging during CSS pop - suppressing vanilla LaunchMelee and restoring CSS (await={}, pendExit={}, allowed={}, canStage={}, state={})",
					wasAwaitingPractice ? 1 : 0, pendingExitPractice ? 1 : 0,
					launchAllowed ? 1 : 0, canStageGuestScene ? 1 : 0,
					static_cast<int>(curHookState));
				return PoyoBridge::GuestHookAction::Return;
			}
			if (stagingAction == LaunchMeleePracticeAction::LaunchPractice)
			{
				{
					MatchSetup ps{};
					uint32_t remMiiSlot = ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
					{
						std::lock_guard lk(g_mtx);
						ps = g_activeSetup;
						remMiiSlot = g_rememberedMiiSlot;
					}
					constexpr uint32_t kCssSelMiiSlotOffset = 0x40u;
					uint32_t preLiveMiiSlot = ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
					if (memory_isAddressRangeAccessible(kVaCssSelectionBlock + 0x18u + kCssSelMiiSlotOffset, 4u))
						preLiveMiiSlot = ReadBE32(kVaCssSelectionBlock + 0x18u + kCssSelMiiSlotOffset);
					InjectPreBuildMatchSetup(ps);
					if (ps.players[0].active && ps.players[0].fighterId >= 1u && ps.players[0].fighterId <= 3u)
					{
						// Preserve/inject complete custom Mii selection fields (+0x0C..+0x40 & GuestMiiManager)
						// BEFORE kVaStageSetPractice(1u) so BuildMatchFromCSS mounts the exact custom Mii
						// body/specials/outfit/hat/motionpack before PracticeScene spawns.
						const uint32_t preferredSlot =
							(remMiiSlot < 99u) ? remMiiSlot : preLiveMiiSlot;
#if defined(ENABLE_4GLORY_PLUGIN)
						const smash4_online::CssMiiSpecialsOverride miiSpecSnap = SnapshotCssMiiSpecialsOverride();
						(void)ForGloryOnline::Extensions::RestoreCustomMiiToGuestCssSlot(
							0u,
							ps.players[0].fighterId,
							preferredSlot,
							ps.allowCustomMiiSize,
							/*injectGuestMiiManager=*/true,
							miiSpecSnap.active ? &miiSpecSnap : nullptr);
#else
						const uint32_t validSlot = ForGloryOnline::Hygiene::ResolvePostMatchCssMiiSaveSlot(
							ps.players[0].fighterId, remMiiSlot, preLiveMiiSlot,
							[](uint32_t, uint8_t) noexcept { return true; });
						WriteBE32(kVaCssSelectionBlock + 0x18u + kCssSelMiiSlotOffset, validSlot);
#endif
					}
					if (g_hasBuildMatchFromCss)
					{
						const uint32_t savedR3 = ctx.gpr[3];
						const uint32_t savedR4 = ctx.gpr[4];
						PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, seqThis);
						ctx.gpr[3] = savedR3;
						ctx.gpr[4] = savedR4;
					}
					WriteBE32(kVaGlobalModeId, 0x01u);
					SetSoundMgrOnlineAllowDlcBgm(ctx, false);
					// Route PracticeScene through retail With Friends Online Practice BattleModeInfo (0x14)
					// so BattleLoad spawns P1 (including Mii Brawler/Swordfighter/Gunner) natively in
					// FIGHTER_STATUS_KIND_WAIT (0x00) with full motion/control init instead of frozen ENTRY (0xFF).
					ApplyWaitingRoomBattleModeToGuest();
					// Invoke PracticeScene's own match/stage setup helpers (from 0x02177290 & 0x02fdcb54).
					// kVaStageSetPractice (0x03014D3C) rebuilds MatchPlayerSetup[0..7] via BuildMatchFromCSS (0x03012D34),
					// so ApplyPostBuildMatchSetup MUST run after it to preserve padSlot, nametag, specials, and Mii FFL.
					// Smoothly fade CSS audio out across the PracticeScene load boundary so
					// waiting-room transitions never hard-underrun or glitch during stage load.
					Rollback::NotifyHostAudioTransitionFade();
					PoyoBridge::CallGuest(ctx, kVaStageInit1, 0u);
					PoyoBridge::CallGuest(ctx, kVaStageInit2);
					// Explicitly set internal stage 0x62 ("stage/other/OnlineTraining_f") matching retail
					// Online Waiting Room (0x02174CC8 / 0x021763B0 -> 0x03015844 -> 0x03014700(0x62, 1, 0xFF, 0))
					// so mod overrides of OnlineTraining_f always load cleanly even if ui_stage_db is customized.
					if (g_hasStageInitCore)
					{
						const uint32_t stageArgs[4] = { kInternalStageIdOnlineTraining, 1u, 0xFFu, 0u };
						(void)PoyoBridge::CallGuestFull(ctx, kVaStageInitCore, stageArgs, 4u, nullptr, 0u);
					}
					PoyoBridge::CallGuest(ctx, kVaStageSetPractice, 1u);
					ApplyPostBuildMatchSetup(ps, &ctx);
					ApplyWaitingRoomBattleModeToGuest();
					PoyoBridge::CallGuest(ctx, kVaStageInit3);

					PoyoBridge::CallGuest(ctx, kVaStateQueueClear, seqThis + 0x8Cu);
					PoyoBridge::CallGuest(ctx, kVaStateQueuePush, seqThis + 0x8Cu, 1u);
					PoyoBridge::CallGuest(ctx, kVaStateQueuePush, seqThis + 0x8Cu, 5u);
					WriteBE32(seqMgr + 0x130u, seqThis + 0x8Cu);

					uint8_t* reqPtr = memory_getPointerFromVirtualOffset(sceneReqVa);
					std::memset(reqPtr, 0, 72);
					PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, sceneReqVa, kVaPracticeSceneName);
					PoyoBridge::CallGuest(ctx, kVaSceneManagerReplaceIfNamed, seqMgr, sceneReqVa);

					std::memset(reqPtr, 0, 72);
					PoyoBridge::CallGuest(ctx, kVaSceneRequestSetName, sceneReqVa, kVaSystemIngameCallSceneName);
					PoyoBridge::CallGuest(ctx, kVaSceneManagerPushScene, seqMgr, sceneReqVa);

					{
						std::lock_guard lk(g_mtx);
						g_currentScene = "PracticeScene";
						for (auto& s : g_srcInput)
						{
							s.practiceCancelHoldFrames = 0;
							s.practiceWaitStartRelease = true;
							s.practiceBlockCssStart = false;
						}
					}
					g_practiceFighterActivated.store(false, std::memory_order_release);
					g_waitingRoomState.activatedFighterMask.store(0u, std::memory_order_release);
					g_meleeIntroAbortGate.Reset();
					g_inMeleeScene.store(false, std::memory_order_release);
					g_inPracticeQueue.store(true, std::memory_order_release);
					g_currentSceneIsResult.store(false, std::memory_order_release);
					ClearOutputShaderStageFlags();
					cemuLog_log(LogType::Force, "[Smash4Online] LaunchMelee redirected -> PracticeScene waiting room (fid={}, cid={}, cpu={}, cpuFid={}, cpuLv={}, roomWaiting={}, seq=0x{:08x}, mgr=0x{:08x})",
						static_cast<unsigned>(ps.players[0].fighterId), static_cast<unsigned>(ps.players[0].costumeId),
						ps.players[1].active ? 1 : 0,
						static_cast<unsigned>(ps.players[1].fighterId),
						static_cast<unsigned>(ps.players[1].cpuLevel),
						isRoomWaitingNow ? 1 : 0,
						seqThis, seqMgr);
					return PoyoBridge::GuestHookAction::Return;
				}
			}
		}
		if (g_state.load(std::memory_order_relaxed) == State::LaunchingMatch)
		{
			ProbeLocalDlcEntitlementFromGuestIfNeeded(ctx);
			g_meleeIntroAbortGate.Reset();
			MatchSetup setupCopy;
			int localMatchSlot = 0;
			{
				std::lock_guard lk(g_mtx);
				g_onCssLive = false;
				BumpFilterSnapEpoch();
				setupCopy = g_activeSetup;
				if (g_hasActiveHandover && g_activeHandover.localSlot >= 0 && g_activeHandover.localSlot < 8)
					localMatchSlot = g_activeHandover.localSlot;
			}
			// Retail Wii U Smash 4 v1.1.7 online/replay BGM allow flag (0x0311BD44 -> *(0x102F7050)+0x34C):
			// enables full stage BGM on DLC stages picked by a DLC peer or played in Replays/Spectate
			// (matching retail 0x02174C34 & 0x02282A00; audio PRNG 0x105759F0 never touches MasterPrng).
			const bool allowOnlineDlcBgm = ShouldEnableOnlineAllowDlcBgm(
				setupCopy.startNetSession,
				Rollback::IsReplayPlaybackActive(),
				Smash4Spectate::IsEnabled(),
				setupCopy.stageId,
				GetLocalUnownedDlcStageMask());
			SetSoundMgrOnlineAllowDlcBgm(ctx, allowOnlineDlcBgm);
			// Re-arm mapped shoulder routing on EVERY match launch (Game 1, Ranked Bo3 Game 2/3,
			// Direct/Room Rematch, Salty Runback) because ReturningToCss resets shoulder routing.
			{
				const auto activeSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
				Rollback::SetActiveMappedShoulderRouting(
					ResolveMatchLaunchMappedShoulderRouting(setupCopy, localMatchSlot, IsForGloryMode(), activeSrc));
			}
			// Run SyncNativeRules + InjectPreBuildMatchSetup + BuildMatchFromCss AFTER CSS has
			// finalized so asymmetric BaseSnapshots (Host Room CSS teams=true vs Guest 1v1 CSS
			// teams=false) enter LaunchMelee with identical native rules and zero CSS portrait flash.
			{
				RoomRulesConfig launchRules{};
				launchRules.stocks = setupCopy.stockCount;
				launchRules.timeMinutes = setupCopy.timeMinutes;
				launchRules.teamAttack = setupCopy.teamAttack;
				launchRules.pauseNormal = setupCopy.pauseEnabled;
				(void)GetRoomRuleOverridesForMatch(
					launchRules.style, launchRules.damageRatio, launchRules.itemFrequency,
					launchRules.scoreDisplay, launchRules.damageGauge, launchRules.pauseNormal);
				launchRules.stocks = setupCopy.stockCount;
				launchRules.timeMinutes = setupCopy.timeMinutes;
				launchRules.teamAttack = setupCopy.teamAttack;
				launchRules.customFighters = setupCopy.customSpecialsEnabled;
				SyncNativeRules(ctx, setupCopy.teamBattle, launchRules);
			}
			InjectPreBuildMatchSetup(setupCopy);
			if (g_hasBuildMatchFromCss)
			{
				const uint32_t savedR3 = ctx.gpr[3];
				const uint32_t savedR4 = ctx.gpr[4];
				PoyoBridge::CallGuest(ctx, kVaBuildMatchFromCss, savedR3);
				ctx.gpr[3] = savedR3;
				ctx.gpr[4] = savedR4;
			}
			ApplyPostBuildMatchSetup(setupCopy, &ctx);
			RestoreMeleeBattleModeInGuest(/*onlyIfWaitingRoomMode=*/false);
			// Restore local and synced opponent CSS port colors across BaseSnapshot restore into
			// any LaunchMelee (0x02177310) port-color patch table (e.g. PortColors _pcrCol) for
			// non-team matches, mapped to each player's online match slot. Keep Team Battle
			// clean (0xFF) so team colors stay canonical.
			uint8_t patchMaxCol = ForGloryOnline::Hygiene::kS4msMaxPortColor;
			const uint32_t pcrColVa = ResolvePatchPortColorTableVaAndMax(patchMaxCol);
			const uint8_t localPortCol = GetRememberedLocalPortColor();
			std::array<uint8_t, 8> savedPortCol{};
			bool hasSavedPortCol = false;
			if (pcrColVa != 0u && IsGuestWritable(pcrColVa, 8u))
			{
				uint8_t* colPtr = memory_getPointerFromVirtualOffset(pcrColVa);
				Rollback::EnsureWritable(colPtr, 8u);
				std::array<uint8_t, 8> slotColors{};
				for (size_t i = 0u; i < 8u; ++i)
					slotColors[i] = setupCopy.players[i].portColor;
				ForGloryOnline::Hygiene::SaveAndApplySyncedPortColorsToTable(
					colPtr, savedPortCol, slotColors, localMatchSlot, localPortCol, setupCopy.teamBattle, patchMaxCol);
				hasSavedPortCol = true;
			}
			cemuLog_log(LogType::Force, "[Smash4Online] MeleeLocalSequenceScene::LaunchMelee fired (stage={} form={} seed=0x{:016x} teamBattle={} localSlot={} portCol=[{},{},{},{}])",
				setupCopy.stageId, setupCopy.stageForm, setupCopy.matchSeed,
				setupCopy.teamBattle ? 1 : 0, localMatchSlot,
				(pcrColVa != 0u && !setupCopy.teamBattle && setupCopy.players[0].portColor != 0xFFu) ? static_cast<int>(setupCopy.players[0].portColor) : -1,
				(pcrColVa != 0u && !setupCopy.teamBattle && setupCopy.players[1].portColor != 0xFFu) ? static_cast<int>(setupCopy.players[1].portColor) : -1,
				(pcrColVa != 0u && !setupCopy.teamBattle && setupCopy.players[2].portColor != 0xFFu) ? static_cast<int>(setupCopy.players[2].portColor) : -1,
				(pcrColVa != 0u && !setupCopy.teamBattle && setupCopy.players[3].portColor != 0xFFu) ? static_cast<int>(setupCopy.players[3].portColor) : -1);
			// Guard synced gameplay team bytes (MatchPlayerSetup[i] + 0x0F) against unsynced mod mutations
			// inside LaunchMelee (0x02177310), and restore _pcrCol[0..7] immediately after LaunchMelee
			// returns (_pcrForce has already populated _pcrEff[0..7]) so Host's slot-0 color never
			// leaks into Guest's local CSS slot 0 or offline Smash.
			if (hasSavedPortCol || (memory_isAddressRangeAccessible(0x02177310u, 4u) && ReadBE32(0x02177310u) != 0x817E0000u))
			{
				std::array<uint8_t, 8> savedTeam{};
				for (uint32_t i = 0; i < 8u; ++i)
				{
					const uint32_t va = kVaMatchPlayerSetupBase + i * kMatchPlayerSetupStride + 0x0Fu;
					if (memory_isAddressRangeAccessible(va, 1u))
						savedTeam[i] = ReadU8(va);
				}
				PoyoBridge::CallOriginal(ctx);
				if (hasSavedPortCol && IsGuestWritable(pcrColVa, 8u))
				{
					uint8_t* restorePtr = memory_getPointerFromVirtualOffset(pcrColVa);
					Rollback::EnsureWritable(restorePtr, 8u);
					ForGloryOnline::Hygiene::RestorePortColorTable(restorePtr, savedPortCol);
				}
				for (uint32_t i = 0; i < 8u; ++i)
				{
					const uint32_t va = kVaMatchPlayerSetupBase + i * kMatchPlayerSetupStride + 0x0Fu;
					if (memory_isAddressRangeAccessible(va, 1u))
						WriteU8(va, savedTeam[i]);
				}
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		else
		{
			// Never let local offline Smash inherit Waiting Room BattleModeInfo 0x14
			// or online/replay DLC BGM bypass flag; preserve non-0x14 vanilla modes.
			SetSoundMgrOnlineAllowDlcBgm(ctx, false);
			RestoreMeleeBattleModeInGuest(/*onlyIfWaitingRoomMode=*/true);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageManagerOnLoadComplete(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// Deterministic MasterPrng reseed + BattleInfo StageSyncData canonicalization right before
		// StageManager::onLoadComplete dispatches Stage::loadComplete (Village2/XVillage ToD,
		// Wii Fit Studio 7-activity shuffle bag +0x18E4..+0x18EB, XStadium leader +0x18D8..+0x18DA).
		// Preserves +0x1904..+0x190F (StgMarioMaker already canonically rolled by 0x03010DC4).
		const State st = g_state.load(std::memory_order_acquire);
		const bool isResim = Rollback::IsResimulating();
		if (st == State::LaunchingMatch && !isResim)
		{
			LogPreFrame0PrngDiagnostic("StageOnLoadComplete");
			const bool applyV0326 = ShouldApplyV0326PreFrame0HardeningNow();
			if (ShouldCanonicalizeBattleInfoToDOnStageLoad(st, applyV0326, isResim) &&
			    IsGuestWritable(kVaBattleInfoToDState, kBattleInfoToDStateBytes))
			{
				uint8_t* dst = memory_getPointerFromVirtualOffset(kVaBattleInfoToDState);
				Rollback::EnsureWritable(dst, kBattleInfoToDStateBytes);
				CanonicalizeBattleInfoToDBuffer(dst);
			}
			const bool applyV0330 = ShouldApplyV0330PreFrame0HardeningNow();
			if (ShouldCanonicalizeBattleInfoToDOnStageLoad(st, applyV0330, isResim))
			{
				if (IsGuestWritable(kVaBattleInfoXStadiumLeader, kBattleInfoXStadiumLeaderBytes))
				{
					uint8_t* dst = memory_getPointerFromVirtualOffset(kVaBattleInfoXStadiumLeader);
					Rollback::EnsureWritable(dst, kBattleInfoXStadiumLeaderBytes);
					CanonicalizeBattleInfoXStadiumLeaderBuffer(dst);
				}
				if (IsGuestWritable(kVaBattleInfoStageSyncMid, kBattleInfoStageSyncMidBytes))
				{
					uint8_t* dst = memory_getPointerFromVirtualOffset(kVaBattleInfoStageSyncMid);
					Rollback::EnsureWritable(dst, kBattleInfoStageSyncMidBytes);
					CanonicalizeBattleInfoStageSyncMidBuffer(dst);
				}
			}
			Smash4Online::ReseedMatchPrngNow();
		}
		UpdateOutputShaderStageFlagsFromGuest();
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMarioMakerRollThemeAndSeed(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// Deterministic StgMarioMaker (stage_id=52, kind=0x76) theme & 32-bit terrain seed setup
		// at 0x03010DC4 (called from StageSetup 0x03014700 -> 0x030110D0 during LaunchMelee, BEFORE
		// StageLoader 0x03161AD4 and StgMarioMaker::onLoadComplete 0x02482310 consume BattleInfo+0x1904..0x190F).
		// Wipes persistent local theme history and seeds MasterPrng with a dedicated match-seed salt
		// so retail 0x03010DC4 -> 0x02A7BF70 produces identical themes and terrain across all peers & replays.
		if (g_state.load(std::memory_order_acquire) == State::LaunchingMatch &&
		    !Rollback::IsResimulating() &&
		    ShouldApplyV0330PreFrame0HardeningNow())
		{
			LogPreFrame0PrngDiagnostic("MarioMakerStageSetup");
			if (IsGuestWritable(kVaBattleInfoMarioMakerState, kBattleInfoMarioMakerStateBytes))
			{
				uint8_t* dst = memory_getPointerFromVirtualOffset(kVaBattleInfoMarioMakerState);
				Rollback::EnsureWritable(dst, kBattleInfoMarioMakerStateBytes);
				CanonicalizeBattleInfoMarioMakerBuffer(dst);
			}
			Smash4Online::ReseedMatchPrngWithSalt(kSaltMarioMakerStageSetup);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookAcStageOnLoadComplete(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// Deterministic MasterPrng reseed right at XVillage/Village2 (normal + Omega StageEnd)
		// onLoadComplete entry before AC stage ToD/Villager initialization.
		if (g_state.load(std::memory_order_acquire) == State::LaunchingMatch &&
		    !Rollback::IsResimulating() &&
		    ShouldApplyV0326PreFrame0HardeningNow())
		{
			LogPreFrame0PrngDiagnostic("AcStageOnLoadComplete");
			Smash4Online::ReseedMatchPrngWithSalt(kSaltAcLoadComplete);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookBattleLoaderState5(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// Deterministic MasterPrng reseed at BattleLoader::State5 (0x02863804) after async worker
		// State 4 completes, sealing 0x0286371C -> 0x02E46100 -> 0x02DE2F18 Slot-0 draws.
		if (g_state.load(std::memory_order_acquire) == State::LaunchingMatch &&
		    !Rollback::IsResimulating() &&
		    ShouldApplyV0330PreFrame0HardeningNow())
		{
			LogPreFrame0PrngDiagnostic("BattleLoaderState5");
			Smash4Online::ReseedMatchPrngWithSalt(kSaltBattleLoaderState5);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookBattleLoaderState7(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// Deterministic MasterPrng reseed at BattleLoader::State7 (0x02863834) after async worker
		// State 6 completes, sealing ItemManager::init (0x030549C8 -> 0x02885D7C -> 0x03082E3C).
		if (g_state.load(std::memory_order_acquire) == State::LaunchingMatch &&
		    !Rollback::IsResimulating() &&
		    ShouldApplyV0330PreFrame0HardeningNow())
		{
			LogPreFrame0PrngDiagnostic("BattleLoaderState7");
			Smash4Online::ReseedMatchPrngWithSalt(kSaltBattleLoaderState7);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookBattleLoaderState7PreStageInit(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// Deterministic MasterPrng reseed immediately before BattleLoader::State7 dispatches
		// Stage::vt+0x74 and Stage::vt+0x7c (0x028648D8). Seals all 67 stages' vt+0x74 init
		// draws, including Pupupuland64 (0x023F4068 Normal) and Pupupuland64End (0x023CA6E4 Omega)
		// BG flyer countdown timers ([3000.0, 4000.0] frames).
		if (g_state.load(std::memory_order_acquire) == State::LaunchingMatch &&
		    !Rollback::IsResimulating() &&
		    ShouldApplyV0330PreFrame0HardeningNow())
		{
			LogPreFrame0PrngDiagnostic("StageInitVt74");
			Smash4Online::ReseedMatchPrngWithSalt(kSaltStageInitVt74);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageManagerInitPostLoad(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// Deterministic MasterPrng reseed right before StageManager::initPostLoad runs initial
		// Stage::update(0.0f) before BattleScene::OnSimStart.
		if (g_state.load(std::memory_order_acquire) == State::LaunchingMatch && !Rollback::IsResimulating())
		{
			LogPreFrame0PrngDiagnostic("StageInitPostLoad");
			Smash4Online::ReseedMatchPrngNow();
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookStageManagerUpdateMainStage(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Lock pre-Frame-0 StageManager::updateMainStage (0x03164B80) real tick count during
		// LaunchingMatch (net/replay/spectate) to exactly kCanonicalPreFrame0StageUpdateTicks (12:
		// 2 before BattleScene::state 0x6A + 10 after state 0x6A), ignore paused no-op calls where
		// StageManager+0xD0 != 0, and reseed MasterPrng right before Tick #1 (0->1) and Tick #3
		// (2->3, first post-6A tick) so zero upstream loading/UI Slot 0 draws shift Villager timers.
		const uint32_t callerLr = ctx.lr ? *ctx.lr : 0u;
		if (g_state.load(std::memory_order_acquire) == State::LaunchingMatch &&
		    callerLr == kVaBattleAppUpdateStageCallerLr)
		{
			if (!ShouldApplyV0322PreFrame0HardeningNow())
				return PoyoBridge::GuestHookAction::RunOriginal;
			const bool isNetOrReplay = IsOnlineOrPlaybackMatchLaunch();
			const uint32_t stageMgr = ctx.gpr[3];
			const bool stagePaused = (stageMgr >= 0x10000000u && stageMgr < 0x50000000u &&
			                          memory_isAddressRangeAccessible(stageMgr + kStageManagerPausedFlagOff, 1u))
				? (ReadU8(stageMgr + kStageManagerPausedFlagOff) != 0u)
				: false;
			const bool gateOnPost6A = g_preFrame0LaunchSync.hasPostMiiHudBustHook.load(std::memory_order_acquire);
			const bool post6AReached = g_preFrame0LaunchSync.postMiiHudBustReached.load(std::memory_order_acquire);
			const uint32_t prevTicks = g_preFrame0StageUpdateTicks.load(std::memory_order_acquire);
			uint32_t ticks = prevTicks;
			const bool allow = EvaluatePreFrame0StageTickGate(
				true, isNetOrReplay, true, ticks, kCanonicalPreFrame0StageUpdateTicks,
				stagePaused, gateOnPost6A, post6AReached, kCanonicalPreState6AStageUpdateTicks);
			g_preFrame0StageUpdateTicks.store(ticks, std::memory_order_release);
			if (!allow)
				return PoyoBridge::GuestHookAction::Return;
			const uint64_t tickSalt = SelectPreFrame0StageTickReseedSalt(
				allow, stagePaused, ShouldApplyV0326PreFrame0HardeningNow(),
				Rollback::IsResimulating(), prevTicks, ticks);
			if (tickSalt != 0ull)
			{
				LogPreFrame0PrngDiagnostic(tickSalt == kSaltAcTick1 ? "StageTick1Pre" : "StageTick3Pre");
				Smash4Online::ReseedMatchPrngWithSalt(tickSalt);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookBattleScenePostMiiHudBust(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Retail BattleScene::state 0x6A (0x02FF27A4) executes once on the very first frame after
		// state 0x69 (MiiHudBust) finishes all async Core-1 3D Mii bust captures (isDone() == 1).
		// Synchronizing UnpausedArm + pre-Frame-0 stage ticks on state 0x6A and canonicalizing any
		// residual MiiHudBust pose (0x25A/0x256/0x260) MotionModule cursors + battleScene+0x0C
		// eliminates Core-1 / cold-Vulkan shader compile frame drift across Mii matches.
		if (g_state.load(std::memory_order_acquire) != State::LaunchingMatch)
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!ShouldApplyV0322PreFrame0HardeningNow())
			return PoyoBridge::GuestHookAction::RunOriginal;
		if (!g_preFrame0LaunchSync.TryMarkPostMiiHudBustReached())
			return PoyoBridge::GuestHookAction::RunOriginal;

		bool isNetOrReplay = Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled();
		uint32_t rawUnpaused = 0u;
		{
			std::lock_guard lk(g_mtx);
			if (!isNetOrReplay)
				isNetOrReplay = g_activeSetup.startNetSession;
			rawUnpaused = g_unpausedTickCount;
		}
		if (isNetOrReplay)
		{
			LogPreFrame0PrngDiagnostic("State6A");
			const uint32_t miiCanonicalized = Smash4Online::CanonicalizeMiiHudBustResidualMotionsAtState6A(ctx.gpr[3]);
			g_preFrame0LaunchSync.canonicalizedMiiMotionCount.store(miiCanonicalized, std::memory_order_release);
			cemuLog_log(LogType::Force,
				"[Smash4Online] BattleScene::State6A_PostMiiHudBust (0x02FF27A4) reached at bootFrame={} rawUnpaused={} stageTicks={} miiMotionsCanonicalized={}",
				Rollback::GetBootSwapCount(),
				rawUnpaused,
				g_preFrame0StageUpdateTicks.load(std::memory_order_acquire),
				miiCanonicalized);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookOnSimStart(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		CloseCssMiiSpecialsPickerIfOpen();
		ClearMatchLaunchTransitionCurtain();
		if (g_state.load(std::memory_order_acquire) != State::InMatchRollback)
			g_matchCtrlThis.store(0u, std::memory_order_release);
		g_liveMatchFrameCached.store(0u, std::memory_order_release);
		g_meleeIntroAbortGate.Reset();
		if (!g_inPracticeQueue.load(std::memory_order_acquire))
		{
			g_inMeleeScene.store(true, std::memory_order_release);
			if (!Rollback::HasBaseSnapshot() &&
			    g_state.load(std::memory_order_acquire) != State::LaunchingMatch)
			{
				g_visitedOffline3dBeforeBaseSnapshot.store(true, std::memory_order_release);
			}
		}
		g_currentSceneIsResult.store(false, std::memory_order_release);
		UpdateOutputShaderStageFlagsFromGuest();
		bool onlineCssNowForDelay = false;
		bool inRoomNowForDelay = false;
		{
			std::lock_guard lk(g_mtx);
			g_onCssLive = false;
			onlineCssNowForDelay = g_onlineCssSession;
			inRoomNowForDelay = g_inRoomSessionMode;
			BumpFilterSnapEpoch();
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			const State stNow = g_state.load(std::memory_order_acquire);
			const bool offlineMatchNow =
				!g_inPracticeQueue.load(std::memory_order_acquire) &&
				!onlineCssNowForDelay &&
				!inRoomNowForDelay &&
				(stNow == State::LocalCssIdle || stNow == State::Booting) &&
				!Rollback::IsSessionRunning() &&
				!Rollback::IsReplayPlaybackActive();
			ForGloryOnline::Extensions::SetOfflineDelayMatchActive(offlineMatchNow);
		}
#endif
		if (g_state.load(std::memory_order_relaxed) == State::LaunchingMatch)
		{
			VulkanRenderer_ResetMatchStats();
			Rollback::ResetMatchPerfTelemetry();
			g_vulkanShaderMatchObsArmed.store(true, std::memory_order_release);
			bool deferToUnpaused = false;
			bool pauseAllowed = false;
			bool startNetNow = false;
			{
				std::lock_guard lk(g_mtx);
				startNetNow = g_activeSetup.startNetSession;
				deferToUnpaused = startNetNow ||
					Rollback::IsReplayPlaybackActive() ||
					Smash4Spectate::IsEnabled() ||
					Rollback::IsTestWaitingStart();
				pauseAllowed = ResolveEffectiveMatchPauseEnabled(
					g_inRoomSessionMode, g_roomRules.pauseNormal, g_activeSetup.pauseEnabled);
				g_activeSetup.pauseEnabled = pauseAllowed;
				g_unpausedTickCount = 0;
				g_preFrame0Forensics = {};
				ResetMatchEndGateLocked();
				if (!deferToUnpaused)
					g_pendingOnSimStartEngage = true;
			}
			g_preFrame0StageUpdateTicks.store(0u, std::memory_order_release);
			g_preFrame0LaunchSync.ResetForLaunch();
			g_onSimStartReached.store(true, std::memory_order_release);
			g_activeMatchPauseEnabled.store(pauseAllowed, std::memory_order_release);
			// Pin *(BattleScene + 0x1E4) to canonical battleInitSeed so 0x02FF6A0C -> 0x02D87E00 ->
			// MasterPrng::SeedAll(0x105759C0, *(BattleScene + 0x1E4)) never clobbers ReseedMatchPrngNow()
			// with unseeded/per-machine state (#273/#275, 0322_ac_prng_desync_re.md Bug #1).
			const uint32_t battleScenePtr = ctx.gpr[3];
			if (ShouldApplyV0322PreFrame0HardeningNow() &&
			    battleScenePtr >= 0x10000000u && IsGuestWritable(battleScenePtr + 0x1E4u, 4u))
			{
				const uint64_t seed64 = g_activeMatchSeedAtomic.load(std::memory_order_acquire);
				WriteBE32(battleScenePtr + 0x1E4u, ComputeCanonicalBattleInitSeed(seed64));
			}
			LogPreFrame0PrngDiagnostic("OnSimStart");
			Smash4Online::ReseedMatchPrngNow();
			// Start WiiuNet UDP hole-punch + SM4R relay + handshake + pre-match RTT/jitter probes
			// asynchronously right when BattleScene begins loading so stage load overlaps connect!
			if (startNetNow && !Rollback::IsNetConnected())
				(void)Rollback::StartPreMatchAsync(30000);
			if (!deferToUnpaused)
			{
				cemuLog_log(LogType::Force, "[Smash4Online] BattleScene::OnSimStart (0x02FF69A8) reached at bootFrame={} - arming Frame-0 Local Gameplay Rollback",
					Rollback::GetBootSwapCount());
			}
			else
			{
				cemuLog_log(LogType::Force, "[Smash4Online] BattleScene::OnSimStart (0x02FF69A8) reached at bootFrame={} - waiting for post-load MeleePause::State_Unpaused to arm Network/Replay Rollback",
					Rollback::GetBootSwapCount());
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookSetSlotKeyConfig(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const State st = g_state.load(std::memory_order_relaxed);
		if (st != State::LaunchingMatch && st != State::InMatchRollback && !g_inPracticeQueue.load(std::memory_order_relaxed))
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint32_t mapperPtr = ctx.gpr[3];
		const uint32_t slot = ctx.gpr[4];
		if (slot >= 8 || mapperPtr < 0x10000000u)
			return PoyoBridge::GuestHookAction::RunOriginal;

		bool hasKc = false;
		std::array<uint8_t, 60> kc{};
		{
			std::lock_guard lk(g_mtx);
			if (g_activeSetup.players[slot].hasKeyConfig)
			{
				hasKc = true;
				kc = g_activeSetup.players[slot].keyConfig;
			}
		}
		if (!hasKc)
			return PoyoBridge::GuestHookAction::RunOriginal;

		// Copy 60-byte KeyConfig into mapper + slot * 60 AND write derived action9_mask at mapper + 0x2C8 + slot * 4.
		const uint32_t dstAddr = mapperPtr + slot * 60u;
		if (IsGuestWritable(dstAddr, 60))
		{
			uint8_t* dst = memory_getPointerFromVirtualOffset(dstAddr);
			Rollback::EnsureWritable(dst, 60);
			std::memcpy(dst, kc.data(), 60);
		}
		WriteBE32(mapperPtr + 0x2C8u + slot * 4u, ComputeAction9Mask(kc));
		return PoyoBridge::GuestHookAction::Return;
	}

	// Guard PadDeviceMapper::CheckAndRebindSlot (USA v304 0x02A476FC): during active
	// online LaunchingMatch / InMatchRollback, return an empty PadHandle (r3 = 0) so
	// retail hot-unplug/rebind scanning can never unbind MatchPlayer+0x09 or hijack
	// BattleInputManager::slotPadIndex. Offline gameplay, menus, and PracticeScene are untouched.
	PoyoBridge::GuestHookAction HookPadDeviceMapperCheckAndRebindSlot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const State st = g_state.load(std::memory_order_acquire);
		if (st == State::LaunchingMatch || st == State::InMatchRollback)
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	namespace
	{
		struct MatchEndGateRuntime
		{
			MatchEndResultGateState gate{};
			std::atomic<int32_t> confirmedSimFrame{ -1 };
			std::atomic<bool> hasNativeFadeOutFns{ false };
		};
		MatchEndGateRuntime g_matchEndGateRuntime{};
	}

	void ResetMatchEndGateLocked() noexcept
	{
		g_matchEndGateRuntime.gate.reset();
		g_matchEndGateRuntime.confirmedSimFrame.store(-1, std::memory_order_release);
	}

	bool IsMatchEndResultEnteredLocked() noexcept
	{
		return g_matchEndGateRuntime.gate.result_entered;
	}

	bool IsMatchEndInSuddenDeathLocked() noexcept
	{
		return g_matchEndGateRuntime.gate.in_sudden_death_at_end;
	}

	bool IsMatchEndPostKoDesyncSuppressedLocked(int32_t desyncFrame) noexcept
	{
		return ShouldSuppressPostMatchDesync(
			g_matchEndGateRuntime.gate.match_result_committed,
			g_matchEndGateRuntime.gate.match_end_candidate_sim_frame,
			desyncFrame);
	}

	bool DoesMatchEndOutcomeAllowViewingResultsLocked() noexcept
	{
		return (g_matchEndGateRuntime.gate.end_reason != kEndReasonNoContest) &&
		       (g_matchEndGateRuntime.gate.is_team_battle ||
		        !g_matchEndGateRuntime.gate.has_result_outcome ||
		        g_matchEndGateRuntime.gate.num_winners == 1u);
	}

	namespace
	{
		bool ReadGuestInSuddenDeath(uint32_t battleCtrlPtr) noexcept
		{
			if (battleCtrlPtr < 0x10000000u ||
			    !memory_isAddressRangeAccessible(battleCtrlPtr + kBattleCtrlRuleSetupPtrOff, 4u))
			{
				return false;
			}
			const uint32_t ruleSetupPtr = ReadBE32(battleCtrlPtr + kBattleCtrlRuleSetupPtrOff);
			if (ruleSetupPtr < 0x10000000u ||
			    !memory_isAddressRangeAccessible(ruleSetupPtr + kMatchRuleSetupInSdOff, 4u))
			{
				return false;
			}
			return ReadBE32(ruleSetupPtr + kMatchRuleSetupInSdOff) != 0u;
		}

		bool ReadGuestNeedsSuddenDeath(uint32_t battleCtrlPtr) noexcept
		{
			if (battleCtrlPtr < 0x10000000u ||
			    !memory_isAddressRangeAccessible(battleCtrlPtr + kBattleCtrlRuleSetupPtrOff, 4u) ||
			    !memory_isAddressRangeAccessible(battleCtrlPtr + kBattleCtrlMatchResultPtrOff, 4u))
			{
				return false;
			}
			const uint32_t ruleSetupPtr = ReadBE32(battleCtrlPtr + kBattleCtrlRuleSetupPtrOff);
			const uint32_t matchResultPtr = ReadBE32(battleCtrlPtr + kBattleCtrlMatchResultPtrOff);
			if (ruleSetupPtr < 0x10000000u || matchResultPtr < 0x10000000u ||
			    !memory_isAddressRangeAccessible(ruleSetupPtr + kMatchRuleSetupRulesAOff, 0x48u) ||
			    !memory_isAddressRangeAccessible(matchResultPtr + kMatchResultIsTeamOff, 0x14u))
			{
				return false;
			}
			const uint32_t rulesA14 = ReadBE32(ruleSetupPtr + kMatchRuleSetupRulesAOff);
			const uint32_t flags18 = ReadBE32(ruleSetupPtr + kMatchRuleSetupFlagsOff);
			const uint32_t inSd58 = ReadBE32(ruleSetupPtr + kMatchRuleSetupInSdOff);
			const bool isTeam = (ReadU8(matchResultPtr + kMatchResultIsTeamOff) != 0u);
			const uint8_t numWinners = ReadU8(matchResultPtr + kMatchResultNumWinnersOff);
			const uint8_t numWinTeams = ReadU8(matchResultPtr + kMatchResultNumWinTeamsOff);
			return IsRetailNeedsSuddenDeath(rulesA14, flags18, inSd58, isTeam, numWinners, numWinTeams);
		}

		bool IsNativeFadeCompleteGuest() noexcept
		{
			if (!memory_isAddressRangeAccessible(kVaFadeManagerGlobalPtr, 4u))
				return true;
			const uint32_t fadeMgr = ReadBE32(kVaFadeManagerGlobalPtr);
			if (fadeMgr < 0x10000000u || !memory_isAddressRangeAccessible(fadeMgr, 1u))
				return true;
			return ReadU8(fadeMgr) != 0u;
		}
	}

	void NotifyMatchEndResultOutcomeLocked(uint8_t endReason, uint8_t numWinners, bool isTeamBattle) noexcept
	{
		g_matchEndGateRuntime.gate.on_result_outcome_observed(endReason, numWinners, isTeamBattle);
	}

	bool EvaluateHostPostMatchDetachLocked(bool rollbackActive,
	                                       bool startNetSession,
	                                       bool aborting,
	                                       bool saltyRunback,
	                                       bool matchResultLatched,
	                                       bool peerDisconnected,
	                                       uint64_t stallMs,
	                                       uint64_t elapsedSinceMatchResultMs) noexcept
	{
		return g_matchEndGateRuntime.gate.should_host_force_detach(
			rollbackActive,
			startNetSession,
			aborting,
			saltyRunback,
			matchResultLatched,
			peerDisconnected,
			stallMs,
			elapsedSinceMatchResultMs);
	}

	void CommitConfirmedMatchResultIfReadyLocked(bool forceOnExit) noexcept
	{
		const uint32_t gameNum = (g_activeGameNumber == 0u) ? 1u : g_activeGameNumber;
		if (g_recordedResultForGame == gameNum)
		{
			g_matchEndGateRuntime.gate.mark_match_result_committed();
			return;
		}
		const bool netRollbackActive = Rollback::IsActive() && g_activeSetup.startNetSession;
		const bool isResim = Rollback::IsResimulating();
		const int32_t confirmed = g_matchEndGateRuntime.confirmedSimFrame.load(std::memory_order_acquire);
		const bool peerDisc = g_peerDisconnectedLatched;
		if (!g_matchEndGateRuntime.gate.should_commit_match_result(
		        confirmed, isResim, netRollbackActive, forceOnExit, peerDisc))
		{
			return;
		}
		RecordMatchResultFromGuestLocked();
		if (g_recordedResultForGame == gameNum)
		{
			g_matchEndGateRuntime.gate.mark_match_result_committed();
			// Match end is confirmed past the rollback horizon: permanently freeze combat shader
			// stall tracking and capture the combat perf snapshot before Victory Results run.
			VulkanShaderObs::NotifyMatchResultEntered();
			(void)Rollback::SnapshotAndResetMatchPerfTelemetry();
		}
	}

	PoyoBridge::GuestHookAction HookOnEnterResult(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const MatchLifecyclePhase phase = GetMatchLifecyclePhase();
		bool skipRetailOnEnter = false;
		bool startNativeExitFade = false;
		int32_t slot71Frames = -1;
		if (phase == MatchLifecyclePhase::InMatchActive ||
		    phase == MatchLifecyclePhase::MatchEndedPendingExit ||
		    phase == MatchLifecyclePhase::ViewingResults ||
		    phase == MatchLifecyclePhase::ReturningToCss)
		{
			const bool aborting = g_abortingToCss.load(std::memory_order_acquire);
			const int32_t curSim = static_cast<int32_t>(Rollback::GetSimFrame());
			const bool isResim = Rollback::IsResimulating();
			std::lock_guard lk(g_mtx);
			if (phase == MatchLifecyclePhase::InMatchActive ||
			    phase == MatchLifecyclePhase::MatchEndedPendingExit)
			{
				g_matchEndGateRuntime.gate.on_sim_frame_observed(curSim);
				g_matchEndGateRuntime.gate.on_enter_result(curSim, isResim);
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/false);
				if (g_matchEndGateRuntime.gate.resolve_on_enter_result_telemetry_action(isResim) ==
				    MatchEndResultGateState::TelemetryAction::kPauseSpeculative)
				{
					// Unconfirmed speculative KO/Results entry: pause combat shader/perf tracking
					// non-destructively (keeps g_matchPerfArmed=true and prior samples intact so
					// OnRollbackBeforeRestore cleanly resumes if rollback rewinds the KO).
					VulkanShaderObs::SetSpeculativeResultPaused(true);
					Rollback::SetMatchPerfSpeculativePaused(true);
				}
			}
			skipRetailOnEnter = ShouldSkipRetailOnEnterResult(aborting, g_activeSetup.saltyRunback);
			if (!skipRetailOnEnter && !isResim && g_matchEndGateRuntime.gate.native_no_result_armed)
			{
				startNativeExitFade = true;
				if (g_matchEndGateRuntime.gate.match_end_candidate_sim_frame >= 0 &&
				    curSim >= g_matchEndGateRuntime.gate.match_end_candidate_sim_frame)
				{
					slot71Frames = curSim - g_matchEndGateRuntime.gate.match_end_candidate_sim_frame;
				}
			}
		}
		if (skipRetailOnEnter)
		{
			cemuLog_log(LogType::Force,
				"[Smash4Online] Skipping retail MeleeScene::onEnterResult on abort/runback exit (prevents stuck result overlay & HomeButton lock leak)");
			return PoyoBridge::GuestHookAction::Return;
		}
		if (startNativeExitFade)
		{
			// Run retail MeleeScene::onEnterResult (0x02FBC450): MatchRuleSetup+0x18 bit 16 == 1
			// skips xscene_result.xtal cleanly (0x02FBC710 -> 0x02FBC97C) with zero Victory-model
			// disk load and zero disable_display_buffer_swap freeze, then start native FadeManager
			// black fade-out (mirroring retail 0x02FBC9BC..0x02FBC9D4) for a smooth CSS transition.
			PoyoBridge::CallOriginal(ctx);
			bool fadeStarted = false;
			if (g_matchEndGateRuntime.hasNativeFadeOutFns.load(std::memory_order_acquire) &&
			    memory_isAddressRangeAccessible(kVaFadeManagerGlobalPtr, 4u))
			{
				const uint32_t fadeMgr = ReadBE32(kVaFadeManagerGlobalPtr);
				if (fadeMgr >= 0x10000000u && memory_isAddressRangeAccessible(fadeMgr, 0x34u))
				{
					PoyoBridge::CallGuest(ctx, kVaFadeManagerSetMode, fadeMgr, 3u);
					PoyoBridge::CallGuest(ctx, kVaFadeManagerStartDefault, fadeMgr, 1u, 0u);
					fadeStarted = true;
				}
			}
			if (fadeStarted)
			{
				std::lock_guard lk(g_mtx);
				g_matchEndGateRuntime.gate.mark_native_fade_started();
			}
			cemuLog_log(LogType::Force,
				"[Smash4Online] Native Slot 0x71 GAME!/TIME! completed ({}f) - skipped xscene_result, started native fadeout={}",
				slot71Frames, fadeStarted ? 1 : 0);
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// Opt-in Room Show Results Screen (USA v304):
	// MeleeViewResultScene::onEnter (0x02182360) runs setupResultData (0x02180C54) and immediately
	// calls initControllers (0x02181DCC). Setting this->0x150 = 1 and clearing every slot's
	// padPortIndex (slot->0x344 = -1, slot->0x340 = NULL) BEFORE initControllers runs preserves
	// retail's coupled invariant (slot->0x344 != -1 ==> slot->0x340 != NULL), preventing NULL
	// dereferences in updateStatsScroll (0x0218870C) and 0x02187A48 while natively switching
	// isPerPlayerReadyMode (0x02181D68), canSaveReplay (0x02186DD8), canViewProfile (0x02181FA4),
	// and gold-reward footer (0x02183D14) to single-viewer all-controller mode.
	PoyoBridge::GuestHookAction HookResultInitControllers(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const MatchLifecyclePhase phase = GetMatchLifecyclePhase();
		const uint32_t sceneVa = ctx.gpr[3];
		const auto outcome = ApplyResultSceneSingleViewerInit(
			phase,
			sceneVa,
			[](uint32_t va, uint32_t bytes) noexcept { return memory_isAddressRangeAccessible(va, bytes); },
			[](uint32_t va) noexcept { return ReadBE32(va); },
			[](uint32_t va, uint8_t v) noexcept { WriteU8(va, v); },
			[](uint32_t va, uint32_t v) noexcept { WriteBE32(va, v); });
		if (outcome.applied)
		{
			g_resultSingleViewerAppliedSceneVa.store(sceneVa, std::memory_order_release);
			cemuLog_log(LogType::Force,
				"[Smash4Online] MeleeViewResultScene::initControllers armed single-viewer invariant (scene=0x{:08x}, clearedSlots={})",
				sceneVa, outcome.clearedSlots);
		}
		else if (phase == MatchLifecyclePhase::ViewingResults)
		{
			g_resultSingleViewerAppliedSceneVa.store(0u, std::memory_order_release);
			cemuLog_log(LogType::Force,
				"[Smash4Online] MeleeViewResultScene::initControllers failed validation (scene=0x{:08x}) - failing closed to retail mode",
				sceneVa);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// Belt-and-suspenders guard on MeleeViewResultScene::isPerPlayerReadyMode (0x02181D68):
	// fails closed unless HookResultInitControllers already enforced this->0x150 = 1 and
	// slot[i]->0x344 = -1 for this scene instance so 0x0218870C / 0x02187A48 can never deref NULL.
	PoyoBridge::GuestHookAction HookResultIsPerPlayerReadyMode(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t sceneVa = ctx.gpr[3];
		const bool appliedForScene =
			sceneVa != 0u &&
			g_resultSingleViewerAppliedSceneVa.load(std::memory_order_acquire) == sceneVa;
		if (ShouldOverrideResultIsPerPlayerReadyMode(
		        GetMatchLifecyclePhase(),
		        g_hasResultInitControllersHook,
		        appliedForScene))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// Hide retail "Y: Save Replay" on opt-in Room ResultScene so native Wii U .bin saves
	// never open blocking modals or pollute system_data.bin (4Glory records .sm4rep natively).
	PoyoBridge::GuestHookAction HookResultCanSaveReplay(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (GetMatchLifecyclePhase() == MatchLifecyclePhase::ViewingResults)
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookUpdateResult(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const MatchLifecyclePhase phase = GetMatchLifecyclePhase();
		if (phase == MatchLifecyclePhase::ViewingResults)
		{
			if (!g_abortingToCss.load(std::memory_order_relaxed))
			{
				std::lock_guard lk(g_mtx);
				if (g_viewingResultsFrames < UINT32_MAX)
					++g_viewingResultsFrames;
				return PoyoBridge::GuestHookAction::RunOriginal;
			}
			return PoyoBridge::GuestHookAction::Return;
		}
		if (phase == MatchLifecyclePhase::InMatchActive ||
		    phase == MatchLifecyclePhase::MatchEndedPendingExit ||
		    phase == MatchLifecyclePhase::ReturningToCss)
		{
			const bool aborting = g_abortingToCss.load(std::memory_order_relaxed);
			const uint32_t meleeScenePtr = ctx.gpr[3];
			const bool wipeStillPending =
				(meleeScenePtr >= 0x10000000u &&
				 memory_isAddressRangeAccessible(meleeScenePtr + kMeleeSceneResultWipePendingOff, 1u))
					? (ReadU8(meleeScenePtr + kMeleeSceneResultWipePendingOff) != 0u)
					: false;
			const bool wipeStartedFlag =
				(meleeScenePtr >= 0x10000000u &&
				 memory_isAddressRangeAccessible(meleeScenePtr + kMeleeSceneResultWipeStartedOff, 1u))
					? (ReadU8(meleeScenePtr + kMeleeSceneResultWipeStartedOff) != 0u)
					: false;
			const bool scriptLoaded =
				(meleeScenePtr >= 0x10000000u &&
				 memory_isAddressRangeAccessible(meleeScenePtr + kMeleeSceneResultScriptPtrOff, 4u))
					? (ReadBE32(meleeScenePtr + kMeleeSceneResultScriptPtrOff) != 0u)
					: false;
			const bool rollbackActive = Rollback::IsActive();
			const bool isResim = Rollback::IsResimulating();
			const int32_t curSim = static_cast<int32_t>(Rollback::GetSimFrame());
			const int32_t confirmedSim = g_matchEndGateRuntime.confirmedSimFrame.load(std::memory_order_acquire);
			const auto netHud = Rollback::GetNetHudMetrics();
			const bool livePeerDisc = netHud.peerDisconnected;
			const bool fadeDoneGuest = IsNativeFadeCompleteGuest();
			UpdateResultAction action = UpdateResultAction::kRunRetailResult;
			bool shouldArmDetach = false;
			{
				std::lock_guard lk(g_mtx);
				const bool peerDisc = g_peerDisconnectedLatched || livePeerDisc;
				const bool nativeFadeComplete =
					!g_matchEndGateRuntime.gate.native_fade_started || fadeDoneGuest;
				g_matchEndGateRuntime.gate.on_sim_frame_observed(curSim);
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/false);
				action = g_matchEndGateRuntime.gate.on_update_result(
					rollbackActive,
					isResim,
					g_activeSetup.startNetSession,
					aborting,
					g_activeSetup.saltyRunback,
					curSim,
					confirmedSim,
					g_activeSetup.autoSkipResults,
					wipeStillPending,
					wipeStartedFlag,
					scriptLoaded,
					peerDisc,
					nativeFadeComplete);
				g_resultUpdateTicks = g_matchEndGateRuntime.gate.post_detach_update_ticks;
				g_gameEndSlowMoCompleted = g_matchEndGateRuntime.gate.auto_skip_finished;
				shouldArmDetach = (action == UpdateResultAction::kTriggerDetachAndHold) &&
					(phase == MatchLifecyclePhase::InMatchActive ||
					 phase == MatchLifecyclePhase::MatchEndedPendingExit) &&
					g_activeSetup.startNetSession && !g_activeSetup.saltyRunback && !aborting;
			}
			// Arm network rollback detach BEFORE any early return so both peers detach symmetrically
			// ahead of xscene_result.xtal (and never deadlock if a peer quit out / disconnected).
			if (shouldArmDetach)
				g_pendingResultsNetDetach.store(true, std::memory_order_release);
			if (action == UpdateResultAction::kHoldForRollbackDetach ||
			    action == UpdateResultAction::kTriggerDetachAndHold ||
			    action == UpdateResultAction::kSkipImmediate)
			{
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookIsResultFinished(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const MatchLifecyclePhase phase = GetMatchLifecyclePhase();
		if (phase == MatchLifecyclePhase::ViewingResults)
		{
			bool forceExit = g_abortingToCss.load(std::memory_order_relaxed);
			if (!forceExit)
			{
				std::lock_guard lk(g_mtx);
				forceExit = ShouldAutoExitViewingResults(g_viewingResultsBo3, g_viewingResultsFrames);
			}
			if (forceExit)
			{
				ctx.gpr[3] = 1u;
				return PoyoBridge::GuestHookAction::Return;
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}
		if (phase == MatchLifecyclePhase::InMatchActive ||
		    phase == MatchLifecyclePhase::MatchEndedPendingExit ||
		    phase == MatchLifecyclePhase::ReturningToCss)
		{
			const bool aborting = g_abortingToCss.load(std::memory_order_relaxed);
			const uint32_t meleeScenePtr = ctx.gpr[3];
			const bool wipeStillPending =
				(meleeScenePtr >= 0x10000000u &&
				 memory_isAddressRangeAccessible(meleeScenePtr + kMeleeSceneResultWipePendingOff, 1u))
					? (ReadU8(meleeScenePtr + kMeleeSceneResultWipePendingOff) != 0u)
					: false;
			const bool wipeStartedFlag =
				(meleeScenePtr >= 0x10000000u &&
				 memory_isAddressRangeAccessible(meleeScenePtr + kMeleeSceneResultWipeStartedOff, 1u))
					? (ReadU8(meleeScenePtr + kMeleeSceneResultWipeStartedOff) != 0u)
					: false;
			const bool scriptLoaded =
				(meleeScenePtr >= 0x10000000u &&
				 memory_isAddressRangeAccessible(meleeScenePtr + kMeleeSceneResultScriptPtrOff, 4u))
					? (ReadBE32(meleeScenePtr + kMeleeSceneResultScriptPtrOff) != 0u)
					: false;
			const bool rollbackActive = Rollback::IsActive();
			const auto netHud = Rollback::GetNetHudMetrics();
			const bool livePeerDisc = netHud.peerDisconnected;
			const bool fadeDoneGuest = IsNativeFadeCompleteGuest();
			IsResultFinishedAction action = IsResultFinishedAction::kRunOriginal;
			{
				std::lock_guard lk(g_mtx);
				const bool peerDisc = g_peerDisconnectedLatched || livePeerDisc;
				const bool nativeFadeComplete =
					!g_matchEndGateRuntime.gate.native_fade_started || fadeDoneGuest;
				action = g_matchEndGateRuntime.gate.on_is_result_finished(
					rollbackActive,
					g_activeSetup.startNetSession,
					aborting,
					g_activeSetup.saltyRunback,
					g_activeSetup.autoSkipResults,
					wipeStillPending,
					wipeStartedFlag,
					scriptLoaded,
					peerDisc,
					nativeFadeComplete);
			}
			if (action == IsResultFinishedAction::kReturnTrue)
			{
				ctx.gpr[3] = 1u;
				return PoyoBridge::GuestHookAction::Return;
			}
			if (action == IsResultFinishedAction::kReturnFalse)
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}


	PoyoBridge::GuestHookAction HookCheckMatchEnd(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (ctx.gpr[3] >= 0x10000000u)
		{
			g_matchCtrlThis.store(ctx.gpr[3], std::memory_order_release);
			if (memory_isAddressRangeAccessible(ctx.gpr[3] + 0x314u, 4u))
				g_liveMatchFrameCached.store(ReadBE32(ctx.gpr[3] + 0x314u), std::memory_order_release);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// 0.3.30 Competitive Stock-mode TIME! tiebreak (USA v304 BattleController::ComputeMatchRanks 0x02FD4A48):
	// Runs right after retail ranking inside BattleController::OnMatchEnd (0x02FD6420), strictly
	// BEFORE BattleController::NeedsSuddenDeath (0x02FD1934) and MatchResult::FinalizeWinner (0x02FD5158).
	// When stocks are tied on TIME! (endReason == 1) in ANY live mode (Online or Offline Local Smash)
	// or sim_version >= 4 replay, awards the win to the lower displayed integer percent (or lower
	// summed surviving team percent in 2v2 Teams) inside CoW-tracked MatchResult MEM2 so retail Smash 4
	// cleanly skips Sudden Death across peers, replays (sim_version >= 4), live spectate, and local play.
	PoyoBridge::GuestHookAction HookComputeMatchRanks(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t bcPtr = ctx.gpr[3];
		PoyoBridge::CallOriginal(ctx);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (bcPtr < 0x10000000u)
			return PoyoBridge::GuestHookAction::Return;

		bool applyTiebreak = true;
		{
			const bool isReplay = Rollback::IsReplayPlaybackActive();
			const uint32_t replaySimVer = isReplay ? GetActiveReplaySimVersion() : 0u;
			bool setupFlag = true;
			uint8_t sdMode = 0u;
			{
				std::lock_guard lk(g_mtx);
				setupFlag = g_activeSetup.competitiveTimeoutTiebreak || g_activeSetup.rankedMode;
				const bool inOnlineOrPlayback = g_onlineCssSession || isReplay || Smash4Spectate::IsEnabled();
				if (inOnlineOrPlayback)
					sdMode = g_activeSetup.casual.sudden_death_mode;
			}
			applyTiebreak = ShouldApplyCompetitiveTimeoutTiebreakNow(setupFlag, isReplay, replaySimVer, sdMode);
		}
		if (!applyTiebreak)
			return PoyoBridge::GuestHookAction::Return;

		if (!memory_isAddressRangeAccessible(bcPtr + kBattleCtrlRuleSetupPtrOff, 4u) ||
		    !memory_isAddressRangeAccessible(bcPtr + kBattleCtrlMatchResultPtrOff, 4u))
		{
			return PoyoBridge::GuestHookAction::Return;
		}
		const uint32_t ruleSetupPtr = ReadBE32(bcPtr + kBattleCtrlRuleSetupPtrOff);
		const uint32_t mrPtr = ReadBE32(bcPtr + kBattleCtrlMatchResultPtrOff);
		namespace gl = smash4_online::guest_layout;
		if (ruleSetupPtr < 0x10000000u || mrPtr < 0x10000000u ||
		    !memory_isAddressRangeAccessible(ruleSetupPtr + gl::kMatchRuleSetupInSdOff, 4u) ||
		    !memory_isAddressRangeAccessible(mrPtr, 0x28u) ||
		    !memory_isAddressRangeAccessible(mrPtr + gl::kMatchResultEndReasonOff, 1u))
		{
			return PoyoBridge::GuestHookAction::Return;
		}
		// Never apply lower-percent Stock tiebreak in Stamina mode (higher remaining HP wins).
		if (memory_isAddressRangeAccessible(ruleSetupPtr + 0x14u, 4u) &&
		    (ReadBE32(ruleSetupPtr + 0x14u) & kMatchRuleSetupStaminaBit) != 0u)
		{
			return PoyoBridge::GuestHookAction::Return;
		}

		gl::CompetitiveTimeoutTiebreakInput in{};
		in.enabled = true;
		in.match_style = ReadU8(mrPtr + gl::kMatchResultStyleOff);
		in.is_team_battle = (ReadU8(mrPtr + gl::kMatchResultIsTeamOff) != 0u);
		in.num_winners = ReadU8(mrPtr + gl::kMatchResultNumWinnersOff);
		in.num_win_teams = ReadU8(mrPtr + gl::kMatchResultNumWinTeamsOff);
		in.end_reason = ReadU8(mrPtr + gl::kMatchResultEndReasonOff);
		in.in_sudden_death = ReadBE32(ruleSetupPtr + gl::kMatchRuleSetupInSdOff);

		const uint32_t fmPtr = memory_isAddressRangeAccessible(kVaFighterManagerPtr, 4u)
			? ReadBE32(kVaFighterManagerPtr)
			: 0u;
		for (uint32_t s = 0u; s < 8u; ++s)
		{
			const uint32_t pbase = mrPtr + gl::kMatchResultPlayersOff +
			                       s * static_cast<uint32_t>(gl::kMatchResultPlayerStride);
			if (!memory_isAddressRangeAccessible(pbase, 0x18u))
				break;
			const int8_t kind = static_cast<int8_t>(ReadU8(pbase + gl::kMatchResultPlayerKindOff));
			if (kind == 2)
				continue;
			auto& sl = in.slots[s];
			sl.active = true;
			sl.team_id = ReadU8(pbase + gl::kMatchResultPlayerTeamIdOff);
			sl.stamina_mode = (ReadU8(pbase + gl::kMatchResultPlayerStaminaFlagOff) != 0u);
			sl.rank_raw = ReadU8(pbase + gl::kMatchResultPlayerRankRawOff);
			sl.rank_final = ReadU8(pbase + gl::kMatchResultPlayerRankFinalOff);
			sl.stocks = static_cast<int8_t>(ReadU8(pbase + gl::kMatchResultPlayerStocksOff));
			if (fmPtr >= 0x10000000u &&
			    memory_isAddressRangeAccessible(fmPtr + gl::kFighterMgrEntriesOff + s * 4u, 4u))
			{
				const uint32_t entry = ReadBE32(fmPtr + gl::kFighterMgrEntriesOff + s * 4u);
				if (entry >= 0x10000000u &&
				    memory_isAddressRangeAccessible(entry + gl::kFighterEntryStocksOff, 4u) &&
				    memory_isAddressRangeAccessible(entry + gl::kFighterEntryUseAltDamageOff, 1u))
				{
					sl.stocks = static_cast<int32_t>(ReadBE32(entry + gl::kFighterEntryStocksOff));
					const bool useAlt = (ReadU8(entry + gl::kFighterEntryUseAltDamageOff) != 0u);
					const uint32_t dmgOff = useAlt ? gl::kFighterEntryDamageAltOff
					                               : gl::kFighterEntryDamageMainOff;
					const uint32_t dmgBits = ReadBE32(entry + dmgOff);
					float dmg = 0.0f;
					std::memcpy(&dmg, &dmgBits, sizeof(dmg));
					sl.damage = dmg;
				}
			}
		}
		if (in.is_team_battle &&
		    memory_isAddressRangeAccessible(mrPtr + gl::kMatchResultTeamsOff, 4u * gl::kMatchResultTeamStride))
		{
			for (uint32_t t = 0u; t < 4u; ++t)
			{
				const uint32_t tbase = mrPtr + gl::kMatchResultTeamsOff +
				                       t * gl::kMatchResultTeamStride;
				in.team_active[t] = (ReadU8(tbase + gl::kMatchResultTeamActiveOff) != 0u);
				in.team_rank_raw[t] = ReadU8(tbase + gl::kMatchResultTeamRankRawOff);
				in.team_rank_final[t] = ReadU8(tbase + gl::kMatchResultTeamRankFinalOff);
			}
		}

		const auto res = gl::resolve_competitive_stock_timeout_tiebreak(in);
		if (!res.resolved)
			return PoyoBridge::GuestHookAction::Return;

		auto cowWriteU8 = [](uint32_t va, uint8_t val) noexcept {
			if (!IsGuestWritable(va, 1u))
				return;
			uint8_t* p = memory_getPointerFromVirtualOffset(va);
			Rollback::EnsureWritable(p, 1u);
			*p = val;
		};
		cowWriteU8(mrPtr + gl::kMatchResultNumWinnersOff, res.new_num_winners);
		cowWriteU8(mrPtr + gl::kMatchResultMaxPlayerRankOff, res.new_max_player_rank);
		cowWriteU8(mrPtr + gl::kMatchResultWinnerSlotsOff, res.winner_slot);
		for (uint32_t s = 0u; s < 8u; ++s)
		{
			if (!in.slots[s].active)
				continue;
			const uint32_t pbase = mrPtr + gl::kMatchResultPlayersOff +
			                       s * static_cast<uint32_t>(gl::kMatchResultPlayerStride);
			cowWriteU8(pbase + gl::kMatchResultPlayerRankRawOff, res.new_player_rank_raw[s]);
			cowWriteU8(pbase + gl::kMatchResultPlayerRankFinalOff, res.new_player_rank_final[s]);
		}
		if (res.is_team_battle)
		{
			cowWriteU8(mrPtr + gl::kMatchResultNumWinTeamsOff, res.new_num_win_teams);
			cowWriteU8(mrPtr + gl::kMatchResultMaxTeamRankOff, res.new_max_team_rank);
			cowWriteU8(mrPtr + gl::kMatchResultWinnerTeamsOff, res.winner_team);
			for (uint32_t t = 0u; t < 4u; ++t)
			{
				if (!in.team_active[t])
					continue;
				const uint32_t tbase = mrPtr + gl::kMatchResultTeamsOff +
				                       t * gl::kMatchResultTeamStride;
				cowWriteU8(tbase + gl::kMatchResultTeamRankRawOff, res.new_team_rank_raw[t]);
				cowWriteU8(tbase + gl::kMatchResultTeamRankFinalOff, res.new_team_rank_final[t]);
			}
		}
		if (!Rollback::IsResimulating())
		{
			cemuLog_log(LogType::Force,
				"[Smash4Online] Competitive Stock TIME! tiebreak resolved (team={}, winnerSlot={}, winnerTeam={}, winPct={}%, oppPct={}%) -> Sudden Death skipped",
				res.is_team_battle ? 1 : 0,
				static_cast<unsigned>(res.winner_slot),
				static_cast<unsigned>(res.winner_team),
				res.winner_percent,
				res.runner_up_percent);
		}
#endif
		return PoyoBridge::GuestHookAction::Return;
	}

	namespace
	{
		// Tracks the active BattleController* during BattleController::OnMatchEnd (0x02FD6420)
		// so nested HookFinalizeWinner (0x02FD5158) observes live MatchRuleSetup+0x58
		// (inSuddenDeath) instead of stale pre-HookOnMatchEnd gate state (#449/#450).
		thread_local uint32_t g_activeOnMatchEndBcPtr = 0u;

		struct ScopedActiveOnMatchEndBcPtr
		{
			uint32_t prev;
			explicit ScopedActiveOnMatchEndBcPtr(uint32_t bcPtr) noexcept
				: prev(g_activeOnMatchEndBcPtr)
			{
				g_activeOnMatchEndBcPtr = bcPtr;
			}
			~ScopedActiveOnMatchEndBcPtr() noexcept
			{
				g_activeOnMatchEndBcPtr = prev;
			}
			ScopedActiveOnMatchEndBcPtr(const ScopedActiveOnMatchEndBcPtr&) = delete;
			ScopedActiveOnMatchEndBcPtr& operator=(const ScopedActiveOnMatchEndBcPtr&) = delete;
		};
	}

	PoyoBridge::GuestHookAction HookFinalizeWinner(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t mrPtr = ctx.gpr[3];
		PoyoBridge::CallOriginal(ctx);
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			const int32_t curSim = static_cast<int32_t>(Rollback::GetSimFrame());
			const bool isResim = Rollback::IsResimulating();
			const bool guestInSuddenDeath = ReadGuestInSuddenDeath(g_activeOnMatchEndBcPtr);
			bool deferForSuddenDeath = false;
			bool hasMatchResultFields = false;
			uint8_t endReason = 0u;
			bool isTeam = false;
			uint8_t numWinners = 0u;
			uint8_t numWinTeams = 1u;
			if (mrPtr >= 0x10000000u &&
			    memory_isAddressRangeAccessible(mrPtr + kMatchResultIsTeamOff, 0x14u))
			{
				hasMatchResultFields = true;
				endReason = memory_isAddressRangeAccessible(mrPtr + 0x127D4u, 1u)
					? ReadU8(mrPtr + 0x127D4u)
					: 0u;
				isTeam = (ReadU8(mrPtr + kMatchResultIsTeamOff) != 0u);
				numWinners = ReadU8(mrPtr + kMatchResultNumWinnersOff);
				numWinTeams = ReadU8(mrPtr + kMatchResultNumWinTeamsOff);
			}
			const bool inMelee = g_inMeleeScene.load(std::memory_order_acquire);
			std::lock_guard lk(g_mtx);
			const bool inSuddenDeathNow = guestInSuddenDeath || IsMatchEndInSuddenDeathLocked();
			if (hasMatchResultFields)
			{
				deferForSuddenDeath = ShouldDeferMatchResultLatch(
					endReason, numWinners, isTeam, inMelee,
					IsMatchEndResultEnteredLocked(), false, numWinTeams,
					inSuddenDeathNow);
			}
			if (deferForSuddenDeath)
			{
				g_matchEndGateRuntime.gate.on_sudden_death_entered();
			}
			else
			{
				g_finalizeWinnerSeen = true;
				g_matchEndGateRuntime.gate.on_sim_frame_observed(curSim);
				g_matchEndGateRuntime.gate.on_finalize_winner(curSim, isResim, inSuddenDeathNow);
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/false);
			}
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookOnMatchEnd(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t bcPtr = ctx.gpr[3];
		{
			ScopedActiveOnMatchEndBcPtr bcScope(bcPtr);
			PoyoBridge::CallOriginal(ctx);
		}
		if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			const int32_t curSim = static_cast<int32_t>(Rollback::GetSimFrame());
			const bool isResim = Rollback::IsResimulating();
			const bool aborting = g_abortingToCss.load(std::memory_order_acquire);
			const bool needsSuddenDeath = ReadGuestNeedsSuddenDeath(bcPtr);
			const bool inSuddenDeath = ReadGuestInSuddenDeath(bcPtr);
			bool armNativeNoResult = false;
			if (needsSuddenDeath)
			{
				{
					std::lock_guard lk(g_mtx);
					g_matchEndGateRuntime.gate.on_sim_frame_observed(curSim);
					g_matchEndGateRuntime.gate.on_sudden_death_entered();
				}
				if (!isResim)
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] Entering Sudden Death (simFrame={}) - deferring match result until Sudden Death finishes",
						curSim);
				}
				return PoyoBridge::GuestHookAction::Return;
			}
			{
				const bool playbackMatchActive = Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled();
				std::lock_guard lk(g_mtx);
				g_matchEndedSeen = true;
				g_matchEndGateRuntime.gate.on_sim_frame_observed(curSim);
				g_matchEndGateRuntime.gate.on_finalize_winner(curSim, isResim, inSuddenDeath);
				armNativeNoResult = ShouldArmNativeNoResultGameEnd(
					g_activeSetup.startNetSession || playbackMatchActive,
					g_activeSetup.autoSkipResults,
					aborting,
					g_activeSetup.saltyRunback,
					needsSuddenDeath);
				if (armNativeNoResult)
					g_matchEndGateRuntime.gate.on_native_no_result_armed(curSim, isResim);
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/false);
			}
			// Arm retail MatchRuleSetup+0x18 bit 16 (0x8000) inside per-match MeleeScene+0x13C
			// (CoW-tracked MEM2): BattleController (0x02FD77EC/0x02FD7A34) immediately runs native
			// 0x02FD29C0 ("GAME!"/"TIME!" + announcer + slow(4)) on Frame 1 with zero pre-GAME!
			// stall, and onEnterResult (0x02FBC710) skips xscene_result.xtal cleanly.
			if (armNativeNoResult && bcPtr >= 0x10000000u &&
			    memory_isAddressRangeAccessible(bcPtr + kBattleCtrlRuleSetupPtrOff, 4u))
			{
				const uint32_t ruleSetupPtr = ReadBE32(bcPtr + kBattleCtrlRuleSetupPtrOff);
				if (ruleSetupPtr >= 0x10000000u &&
				    memory_isAddressRangeAccessible(ruleSetupPtr + kMatchRuleSetupFlagsOff, 4u))
				{
					const uint32_t curFlags = ReadBE32(ruleSetupPtr + kMatchRuleSetupFlagsOff);
					if ((curFlags & kMatchRuleSetupNoResultsBit16) == 0u)
						WriteBE32(ruleSetupPtr + kMatchRuleSetupFlagsOff, curFlags | kMatchRuleSetupNoResultsBit16);
				}
			}
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookBattleCtrlMatchEndBanner(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const MatchLifecyclePhase phase = GetMatchLifecyclePhase();
		if (phase == MatchLifecyclePhase::InMatchActive ||
		    phase == MatchLifecyclePhase::MatchEndedPendingExit)
		{
			const uint32_t bcPtr = ctx.gpr[3];
			const bool rollbackActive = Rollback::IsActive();
			const bool isResim = Rollback::IsResimulating();
			const bool aborting = g_abortingToCss.load(std::memory_order_acquire);
			const bool needsSuddenDeath = ReadGuestNeedsSuddenDeath(bcPtr);
			const int32_t curSim = static_cast<int32_t>(Rollback::GetSimFrame());
			const int32_t confirmedSim = g_matchEndGateRuntime.confirmedSimFrame.load(std::memory_order_acquire);
			const auto netHud = Rollback::GetNetHudMetrics();
			UpdateResultAction action = UpdateResultAction::kRunRetailResult;
			bool shouldArmDetach = false;
			{
				std::lock_guard lk(g_mtx);
				const bool peerDisc = g_peerDisconnectedLatched || netHud.peerDisconnected;
				g_matchEndGateRuntime.gate.on_sim_frame_observed(curSim);
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/false);
				action = g_matchEndGateRuntime.gate.on_match_end_banner_state(
					rollbackActive,
					isResim,
					g_activeSetup.startNetSession,
					aborting,
					g_activeSetup.saltyRunback,
					needsSuddenDeath,
					curSim,
					confirmedSim,
					peerDisc);
				shouldArmDetach = (action == UpdateResultAction::kTriggerDetachAndHold) &&
					g_activeSetup.startNetSession && !g_activeSetup.saltyRunback && !aborting;
			}
			if (shouldArmDetach)
				g_pendingResultsNetDetach.store(true, std::memory_order_release);
			if (action == UpdateResultAction::kHoldForRollbackDetach ||
			    action == UpdateResultAction::kTriggerDetachAndHold)
			{
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookBattleCtrlMatchEndWait(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const MatchLifecyclePhase phase = GetMatchLifecyclePhase();
		if (phase == MatchLifecyclePhase::InMatchActive ||
		    phase == MatchLifecyclePhase::MatchEndedPendingExit)
		{
			const uint32_t bcPtr = ctx.gpr[3];
			const bool aborting = g_abortingToCss.load(std::memory_order_acquire);
			const int32_t curSim = static_cast<int32_t>(Rollback::GetSimFrame());
			bool nativeArmed = false;
			bool salty = false;
			{
				std::lock_guard lk(g_mtx);
				g_matchEndGateRuntime.gate.on_sim_frame_observed(curSim);
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/false);
				nativeArmed = g_matchEndGateRuntime.gate.native_no_result_armed;
				salty = g_activeSetup.saltyRunback;
			}
			if (nativeArmed && bcPtr >= 0x10000000u &&
			    memory_isAddressRangeAccessible(bcPtr + kBattleCtrlEndWaitCounterOff, 4u))
			{
				const uint32_t waitFrames = ReadBE32(bcPtr + kBattleCtrlEndWaitCounterOff);
				if (ShouldHoldNativeNoResultWait(nativeArmed, aborting, salty, waitFrames) ||
				    (!aborting && Smash4Spectate::IsActiveMatchPlayback()))
				{
					WriteBE32(bcPtr + kBattleCtrlEndWaitCounterOff, waitFrames + 1u);
					return PoyoBridge::GuestHookAction::Return;
				}
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCheckLras(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t meleePause = ctx.gpr[3];
		if (meleePause >= 0x10000000u)
			g_battleCtrlThis.store(meleePause, std::memory_order_release);
		if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire) && meleePause >= 0x10000000u)
		{
			if (!Rollback::IsResimulating())
				ClearActiveBattlePauseAndPopupIfNeeded(ctx);
			if (ApplyMeleeAbortFlags(meleePause))
			{
				bool expected = false;
				if (g_loggedLrasFadeAbort.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
				{
					cemuLog_log(LogType::Force, "[Smash4Online] State_CheckLRAS applied abort flags (+0x18C=0,+0x18A=1,+0x18B=1) on 0x{:08x}", meleePause);
				}
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookGetQuitState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t meleePause = ctx.gpr[3];
		if (meleePause >= 0x10000000u && g_battleCtrlThis.load(std::memory_order_relaxed) == 0u)
			g_battleCtrlThis.store(meleePause, std::memory_order_release);
		if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire) && meleePause >= 0x10000000u)
			(void)ApplyMeleeAbortFlags(meleePause);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMeleeSceneIntroWait(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		g_meleeIntroAbortGate.OnIntroWaitTick();
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMeleeSceneStateBattle(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		uint32_t deferredFrames = 0u;
		const bool wasIntro = g_meleeIntroAbortGate.OnBattleEntered(deferredFrames);
		if (wasIntro && g_pendingMeleeAbortFlags.load(std::memory_order_acquire))
		{
			cemuLog_log(LogType::Force,
				"[Smash4Online] MeleeScene::State_Battle entered after {}f intro deferral - applying native LRAS abort",
				deferredFrames);
			const uint32_t bc = g_battleCtrlThis.load(std::memory_order_acquire);
			if (bc >= 0x10000000u)
				(void)ApplyMeleeAbortFlags(bc);
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	namespace
	{
		bool IsOnlineOrPlaybackMatchExitActive() noexcept
		{
			const State st = g_state.load(std::memory_order_acquire);
			if (st == State::InMatchRollback || st == State::ViewingResults ||
			    st == State::ReturningToCss || st == State::LaunchingMatch)
				return true;
			if (g_abortingToCss.load(std::memory_order_acquire))
				return true;
			if (IsCliReplayModeEnabled() || Rollback::IsReplayPlaybackActive() || Smash4Spectate::IsEnabled())
				return true;
			std::lock_guard lk(g_mtx);
			return g_onlineCssSession;
		}
	}

	PoyoBridge::GuestHookAction HookOnExitResult(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		g_meleeIntroAbortGate.Reset();
		g_inMeleeScene.store(false, std::memory_order_release);
		ClearOutputShaderStageFlags();
		SetSoundMgrOnlineAllowDlcBgm(ctx, false);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			ForGloryOnline::Extensions::SetOfflineDelayMatchActive(false);
#endif
		const bool onlineOrPlaybackExit = IsOnlineOrPlaybackMatchExitActive();
		if (ShouldStopAllSeBanksOnMatchExit(onlineOrPlaybackExit, Rollback::IsResimulating()))
			StopAllSoundSeBanksIfAvailable(ctx, "onExitResult", /*unpauseIfPaused=*/false);
		if (!Rollback::IsResimulating() &&
		    (g_abortingToCss.load(std::memory_order_acquire) ||
		     g_state.load(std::memory_order_relaxed) == State::InMatchRollback))
		{
			ClearStuckBattlePopupIfNeeded(ctx);
		}
		// Universal Bug #5 safety guard: clear leaked disable_display_buffer_swap ([0x10423DCC]+0x2048,
		// retail 0x03301314) if xscene_result exited before end_disable_display_buffer_swap(), so video
		// buffer swaps can never remain frozen through MeleeScene teardown into CSS.
		if (memory_isAddressRangeAccessible(kVaDisplaySwapMgrPtr, 4u))
		{
			const uint32_t dispMgr = ReadBE32(kVaDisplaySwapMgrPtr);
			if (dispMgr >= 0x10000000u &&
			    memory_isAddressRangeAccessible(dispMgr + kDisplaySwapDisableFlagOff, 4u))
			{
				const uint32_t flag = ReadBE32(dispMgr + kDisplaySwapDisableFlagOff);
				if (ShouldClearDisplayBufferSwapDisable(flag))
				{
					WriteBE32(dispMgr + kDisplaySwapDisableFlagOff, 0u);
					cemuLog_log(LogType::Force,
						"[Smash4Online] Cleared leaked disable_display_buffer_swap flag on MeleeScene::onExitResult");
				}
			}
		}
		if (g_abortingToCss.load(std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "[Smash4Online] Native LRAS exit: MeleeScene::onExitResult");
		bool pendingSaltyRunback = false;
		if (ShouldSuppressActiveFighterMatchTeardown(Smash4Spectate::IsRoomWatchMode()))
		{
			Smash4Spectate::OnRoomWatchGuestMatchExit(/*reachedCss=*/false);
		}
		else if (GetMatchLifecyclePhase() == MatchLifecyclePhase::ViewingResults)
		{
			g_resultSingleViewerAppliedSceneVa.store(0u, std::memory_order_release);
			{
				std::lock_guard lk(g_mtx);
				const ExitDisposition disp = g_exitDisposition;
				TransitionPhaseLocked(MatchLifecyclePhase::ReturningToCss, disp);
				g_viewingResultsFrames = 0u;
				g_viewingResultsBo3 = false;
			}
			FinishPendingViewingResultsRoomReturn();
			cemuLog_log(LogType::Force, "[Smash4Online] ViewingResults -> ReturningToCss on MeleeScene::onExitResult");
		}
		else if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			EmitVulkanShaderMatchSummaryOnce();
			std::lock_guard lk(g_mtx);
			if (g_abortingToCss.load(std::memory_order_relaxed))
			{
				g_pendingSaltyRunback = false;
				g_pendingReturnToCss = true;
			}
			else
			{
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/true);
				if (g_pendingBo3NextGame || g_pendingReenterStageSelectAfterCss)
					g_pendingReturnToCss = true;
				else if (g_activeSetup.saltyRunback && !g_activeSetup.rankedMode)
				{
					g_pendingSaltyRunback = true;
					pendingSaltyRunback = true;
				}
				else
					g_pendingReturnToCss = true;
			}
		}
		if (onlineOrPlaybackExit && !pendingSaltyRunback)
			g_sceneReplaceFadeState.suppressCssEntryAnnouncer.store(true, std::memory_order_release);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookState5ReturnToCss(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		g_sceneReplaceFadeState.restoreMenuBgmOnCssPush.store(false, std::memory_order_release);
		g_sceneReplaceFadeState.stopAllSeBanksOnCssPush.store(false, std::memory_order_release);
		g_meleeIntroAbortGate.Reset();
		g_inMeleeScene.store(false, std::memory_order_release);
		g_currentSceneIsResult.store(false, std::memory_order_release);
		ClearOutputShaderStageFlags();
		SetSoundMgrOnlineAllowDlcBgm(ctx, false);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			ForGloryOnline::Extensions::SetOfflineDelayMatchActive(false);
#endif
		const bool onlineOrPlaybackExit = IsOnlineOrPlaybackMatchExitActive();
		if (ShouldStopAllSeBanksOnMatchExit(onlineOrPlaybackExit, Rollback::IsResimulating()))
			StopAllSoundSeBanksIfAvailable(ctx, "state5ReturnToCss", /*unpauseIfPaused=*/false);
		if (!Rollback::IsResimulating() &&
		    (g_abortingToCss.load(std::memory_order_acquire) ||
		     g_state.load(std::memory_order_relaxed) == State::InMatchRollback))
		{
			ClearStuckBattlePopupIfNeeded(ctx);
		}
		if (g_abortingToCss.load(std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "[Smash4Online] Native LRAS exit: MeleeLocalSequenceScene::State5_ReturnToCSS");
		if (ShouldSuppressActiveFighterMatchTeardown(Smash4Spectate::IsRoomWatchMode()))
		{
			Smash4Spectate::OnRoomWatchGuestMatchExit(/*reachedCss=*/false);
		}
		else if (GetMatchLifecyclePhase() == MatchLifecyclePhase::ViewingResults)
		{
			g_resultSingleViewerAppliedSceneVa.store(0u, std::memory_order_release);
			{
				std::lock_guard lk(g_mtx);
				const ExitDisposition disp = g_exitDisposition;
				TransitionPhaseLocked(MatchLifecyclePhase::ReturningToCss, disp);
				g_viewingResultsFrames = 0u;
				g_viewingResultsBo3 = false;
			}
			FinishPendingViewingResultsRoomReturn();
		}
		else if (g_state.load(std::memory_order_relaxed) == State::InMatchRollback)
		{
			EmitVulkanShaderMatchSummaryOnce();
			std::lock_guard lk(g_mtx);
			if (g_abortingToCss.load(std::memory_order_relaxed))
			{
				g_pendingSaltyRunback = false;
				g_pendingReturnToCss = true;
			}
			else
			{
				CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/true);
				if (g_pendingBo3NextGame || g_pendingReenterStageSelectAfterCss)
					g_pendingReturnToCss = true;
				else if (g_activeSetup.saltyRunback && !g_activeSetup.rankedMode)
				{
					g_pendingSaltyRunback = true;
					return PoyoBridge::GuestHookAction::Return;
				}
				else
					g_pendingReturnToCss = true;
			}
		}
		if (onlineOrPlaybackExit)
			g_sceneReplaceFadeState.suppressCssEntryAnnouncer.store(true, std::memory_order_release);
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPushCss(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		ProbeLocalDlcEntitlementFromGuestIfNeeded(ctx);
		SetSoundMgrOnlineAllowDlcBgm(ctx, false);
		ClearMatchLaunchTransitionCurtain();
		g_onlineMenuTransitionState.sssPreBuildSetup.store(false, std::memory_order_release);
		if (g_state.load(std::memory_order_acquire) != State::InMatchRollback)
			g_matchCtrlThis.store(0u, std::memory_order_release);
		g_liveMatchFrameCached.store(0u, std::memory_order_release);
		g_meleeIntroAbortGate.Reset();
		g_inMeleeScene.store(false, std::memory_order_release);
		g_currentSceneIsResult.store(false, std::memory_order_release);
		ClearOutputShaderStageFlags();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
			ForGloryOnline::Extensions::SetOfflineDelayMatchActive(false);
#endif
		g_activeMatchPauseEnabled.store(false, std::memory_order_release);
		g_inNativeRuleFlow.store(false, std::memory_order_release);
		ClearNativeRuleMsbtOverrides();
		g_sssLifecycle.store(SssSceneLifecycle::Inactive, std::memory_order_release);
		g_sssUpdateFrames.store(0u, std::memory_order_release);
		ResetSssAbortReturnTracker();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::Extensions::RefreshGcTriggerFixAutoYield();
			// Guarantee SaveUnlockPlugin retries live save patching on every online & offline CSS entry
			// (covers brand-new blank saves whose SaveManager init completed after early boot scenes).
			ForGloryOnline::Extensions::OnSceneChange("CharacterSelectNormalScene");
		}
#endif
		bool isOnlineCss = false;
		bool armedBaseCapture = false;
		{
			std::lock_guard lk(g_mtx);
			g_cssSceneThis = 0u;
			ClearCssLumenWidgetCachesAndPickerLocked();
			if (!g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				g_sssSceneThis = 0u;
				g_sssIconGridPtr = 0u;
			}
			g_desyncDetectedInGame = false;
			g_desyncCountdownFrames = 0;
			if (IsCliReplayModeEnabled() || Smash4Spectate::IsEnabled())
				g_onlineCssSession = true;
			isOnlineCss = g_onlineCssSession;
			g_onCssLive = false;
			g_cssExitingToMenu = false;
			if (isOnlineCss)
			{
				g_cssEntryLifecycle.OnCssPush(Rollback::GetBootSwapCount());
#if defined(ENABLE_4GLORY_PLUGIN)
				ResetAllOfflineCssMiiSpecialsLocked();
#endif
			}
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_cssVisitMiiRestore.Reset();
			if (isOnlineCss)
			{
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_lastCommittedPanel.fill({});
				g_cssCoinPosSync.ResetAll();
			}
			if (isOnlineCss && !g_seenCssEnterState && !LaunchSettings::IsTrainingModpackLaunch())
			{
				g_seenCssEnterState = true;
				g_cssEnteredBootFrame = Rollback::GetBootSwapCount();
				g_pendingBaseCapture = true;
				g_baseCaptureBackoff.Reset();
				armedBaseCapture = true;
				cemuLog_log(LogType::Force, "[Smash4Online] MeleeLocalSequenceScene::PushCSS (0x02176FAC) at bootFrame={} (this=0x{:08x}) - arming BaseSnapshot capture",
					g_cssEnteredBootFrame, g_seqSceneThis);
			}
		}
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetOnlineMode(isOnlineCss);
		if (!isOnlineCss)
		{
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
				"offline_scene_enter",
				Rollback::GetBootSwapCount(),
				"CharacterSelectNormalScene",
				false,
				StateToString(g_state.load(std::memory_order_acquire)),
				"{\"context\":\"offline_css\"}");
		}
		else
		{
			const bool returningNow = (GetMatchLifecyclePhase() == MatchLifecyclePhase::ReturningToCss);
			const std::string fields =
				std::string("{\"returning\":") + (returningNow ? "true" : "false") +
				",\"arming_base_capture\":" + (armedBaseCapture ? "true" : "false") + "}";
			ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Emit(
				"push_css",
				Rollback::GetBootSwapCount(),
				"CharacterSelectNormalScene",
				true,
				StateToString(g_state.load(std::memory_order_acquire)),
				fields);
		}
		if (isOnlineCss)
		{
			EnsureMenuCommonFullModeIfNeeded(ctx);
			ApplyOnlineCssRulesAndAutoJoin(true);
			EnsureMenuBgmRestoredIfNeeded(ctx);
		}
		const bool stopSeFromReplace =
			g_sceneReplaceFadeState.stopAllSeBanksOnCssPush.exchange(false, std::memory_order_acq_rel);
		const bool roomWatchSuppress =
			ShouldSuppressActiveFighterMatchTeardown(Smash4Spectate::IsRoomWatchMode());
		if (roomWatchSuppress)
			Smash4Spectate::OnRoomWatchGuestMatchExit(/*reachedCss=*/true);
		if (!roomWatchSuppress && GetMatchLifecyclePhase() == MatchLifecyclePhase::ViewingResults)
		{
			g_resultSingleViewerAppliedSceneVa.store(0u, std::memory_order_release);
			{
				std::lock_guard lk(g_mtx);
				const ExitDisposition disp = g_exitDisposition;
				TransitionPhaseLocked(MatchLifecyclePhase::ReturningToCss, disp);
				g_viewingResultsFrames = 0u;
				g_viewingResultsBo3 = false;
			}
			FinishPendingViewingResultsRoomReturn();
		}
		const bool returningToCssNow =
			!roomWatchSuppress && (GetMatchLifecyclePhase() == MatchLifecyclePhase::ReturningToCss);
		if (isOnlineCss && (returningToCssNow || stopSeFromReplace))
		{
			if (ShouldStopAllSeBanksOnMatchExit(true, Rollback::IsResimulating()))
			{
				StopAllSoundSeBanksIfAvailable(
					ctx,
					returningToCssNow ? "pushCssReturn" : "pushCssSceneReplace",
					/*unpauseIfPaused=*/true);
			}
			g_sceneReplaceFadeState.suppressCssEntryAnnouncer.store(true, std::memory_order_release);
		}
		if (returningToCssNow)
		{
			// Guarantee FadeManager is never left faded out (solid white from 0x02FC6300 LRAS abort) on CSS entry,
			// force-close any leaked battle PopupManager dialog (e.g. "End the battle?" from Pause + LRAS),
			// and restore MenuCommonMgr full mode if a forced SceneReplace bypassed SystemIngameCallScene::OnExit.
			ClearStuckFadeOutIfNeeded(ctx);
			ClearStuckBattlePopupIfNeeded(ctx);
			EnsureMenuCommonFullModeIfNeeded(ctx);
			EnsureMenuBgmRestoredIfNeeded(ctx);
			// Release HomeButtonMgr result-screen lock bit 0x12 ([0x102F706C]) on every return to CSS
			// so early abort/result teardown can never leave Home/menu state locked.
			if (g_hasHomeButtonSetLock && memory_isAddressRangeAccessible(kVaHomeButtonMgrPtr, 4u))
			{
				const uint32_t hbMgr = ReadBE32(kVaHomeButtonMgrPtr);
				if (hbMgr >= 0x10000000u)
				{
					const uint32_t sr3 = ctx.gpr[3];
					const uint32_t sr4 = ctx.gpr[4];
					const uint32_t sr5 = ctx.gpr[5];
					PoyoBridge::CallGuest(ctx, kVaHomeButtonSetLock, hbMgr, 0x12u, 0u);
					ctx.gpr[3] = sr3;
					ctx.gpr[4] = sr4;
					ctx.gpr[5] = sr5;
				}
			}
			// Restore remembered local player CSS selection on return to local CSS.
			int retSlot = 0;
			bool inRoomNow = false;
			{
				std::lock_guard lk(g_mtx);
				inRoomNow = g_inRoomSessionMode;
			}
			BrawlOnlineCore::RoomSnapshot rmRet{};
			if (inRoomNow)
			{
				rmRet = GetEffectiveRoomSnapshot();
				if (rmRet.localSlot >= 0 && rmRet.localSlot < 4)
					retSlot = rmRet.localSlot;
			}
			// Restore appState + 0xB58 + retSlot*12 + 0 AND GameState + 0x4AC + retSlot to the real
			// local controller padSlot ONLY when retSlot is already Human (kind == 2), clearing all
			// other slots to 0xFF so CharacterSelectNormalScene activates cursors[retSlot] cleanly
			// without ever saturating 1v1 maxCursors==1 on an Empty slot.
			const uint32_t sb0 = kVaCssSelectionBlock + static_cast<uint32_t>(retSlot) * kCssSlotStride;
			const bool retSlotIsHuman = (ReadU8(sb0 + 0x18u + 0x06u) == 2u);
			WriteCssPadSlotsToGuest(retSlot, retSlotIsHuman);
			bool stayPairedActive = false;
			bool pendingPostStrikeCharPick = false;
			uint8_t remFid = 0xFFu;
			uint8_t remCid = 0u;
			uint32_t remMiiSlot = ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
			uint8_t remRoomHcIdx = 0u;
			bool roomCustomFightersRet = false;
			{
				std::lock_guard lk(g_mtx);
				stayPairedActive = (g_pairedRematchState != PairedRematchState::Idle);
				pendingPostStrikeCharPick = g_postStrikeCharPick.active;
				remFid = g_rememberedFighterId;
				remCid = g_rememberedCostumeId;
				remMiiSlot = g_rememberedMiiSlot;
				remRoomHcIdx = g_rememberedRoomHandicapIdx;
				roomCustomFightersRet = ResolveEffectiveRoomCustomFighters(inRoomNow, g_roomRules.customFighters);
			}
			const bool wasAbortReturn = g_abortingToCss.load(std::memory_order_acquire);
			(void)stayPairedActive;
			(void)pendingPostStrikeCharPick;
			(void)wasAbortReturn;
			// 0.3.21 Native Local Smash CSS parity: preserve fighter/costume/Mii/tag across all
			// post-match CSS returns within an active online session (letting retail 0x0204F5A8
			// place the coin on the live tile and 0x0204F80C place the hand at the home panel).
			const bool keepFighterBetweenMatches =
				ShouldPreserveNativeLocalCssPickOnMatchReturn(isOnlineCss, remFid);
			{
				std::lock_guard lk(g_mtx);
				g_returningFromRoomMatch = (inRoomNow && keepFighterBetweenMatches);
				if (keepFighterBetweenMatches)
					g_cssCoinEntrySnapPending = false;
			}
			const uint8_t resetFid = ComputePostMatchCssSlotFighter(remFid, keepFighterBetweenMatches);
			const uint8_t resetCid = (resetFid != 0xFFu) ? remCid : 0u;
			WriteU8(sb0 + 0x18u + 0x02u, resetFid);
			WriteU8(sb0 + 0x18u + 0x03u, ResolvePostMatchCssHolderSlot(retSlot, resetFid));
			WriteU8(sb0 + 0x18u + 0x04u, resetCid);
			WriteU8(sb0 + 0x18u + 0x07u, resetFid);
			WriteU8(sb0 + 0x18u + 0x08u, resetCid);
			if (inRoomNow)
			{
				// Prevent stale Slot 0 Mario / remote portrait flash on Match -> CSS frames 0..21
				// before Room localSlot transition commits: seed each non-local Room slot from
				// rmRet or clear it cleanly to Empty (kind=1, fid=0xFF, non-Mii +0x38/+0x3C/+0x40 cleared).
				const bool wantTeamsRet = (rmRet.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa);
				for (int s = 0; s < 4; ++s)
				{
					if (s == retSlot)
						continue;
					const bool slotPresent = rmRet.inRoom && s < static_cast<int>(rmRet.slots.size());
					const auto seed = ResolveOnlineCssOtherSlotSeed(
						true,
						rmRet.inRoom,
						static_cast<uint32_t>(s),
						slotPresent,
						slotPresent ? rmRet.slots[s].occupied : false,
						slotPresent ? rmRet.slots[s].sittingOut : false,
						slotPresent ? rmRet.slots[s].watching : false,
						slotPresent ? rmRet.slots[s].fighterId : 0xFFu,
						slotPresent ? rmRet.slots[s].costumeId : 0u,
						wantTeamsRet,
						slotPresent ? rmRet.slots[s].team : 0u,
						rmRet.set.game,
						rmRet.roomStatus);
					const uint32_t sbOther = kVaCssSelectionBlock + static_cast<uint32_t>(s) * kCssSlotStride;
					if (IsGuestWritable(sbOther + 0x18u, 0x44u))
					{
						WriteU8(sbOther + 0x18u + 0x02u, seed.fighterId);
						WriteU8(sbOther + 0x18u + 0x03u, 0xFFu);
						WriteU8(sbOther + 0x18u + 0x04u, seed.costumeId);
						WriteU8(sbOther + 0x18u + 0x05u, seed.team);
						WriteU8(sbOther + 0x18u + 0x06u, seed.kind);
						WriteU8(sbOther + 0x18u + 0x07u, seed.fighterId);
						WriteU8(sbOther + 0x18u + 0x08u, seed.costumeId);
						WriteU8(sbOther + 0x18u + 0x09u, static_cast<uint8_t>(s));
						ClearNonMiiCssSlotCustomMoveFields(sbOther, seed.kind, seed.fighterId, roomCustomFightersRet);
					}
					WriteLocalCssSlotNameTagUtf16Be(s, {});
				}
			}
			else
			{
				// In 1v1 modes (Unranked/Ranked/Direct), always clear non-local slots 1..3 cleanly
				// including custom-move fields (+0x38/+0x3C/+0x40) and UTF-16BE nametag (+0x5C) so
				// neither stale P2 fighter cards nor equip_mc rings survive, WITHOUT clobbering
				// retail appState + 0xDBC[1..3] (preserved non-destructively for Local Smash, T1).
				for (int s = 1; s < 4; ++s)
				{
					const uint32_t sbOther = kVaCssSelectionBlock + static_cast<uint32_t>(s) * kCssSlotStride;
					if (IsGuestWritable(sbOther + 0x18u, 0x44u))
					{
						WriteU8(sbOther + 0x18u + 0x02u, 0xFFu);
						WriteU8(sbOther + 0x18u + 0x03u, 0xFFu);
						WriteU8(sbOther + 0x18u + 0x04u, 0u);
						WriteU8(sbOther + 0x18u + 0x05u, 0u);
						WriteU8(sbOther + 0x18u + 0x06u, 1u);
						WriteU8(sbOther + 0x18u + 0x07u, 0xFFu);
						WriteU8(sbOther + 0x18u + 0x08u, 0u);
						WriteU8(sbOther + 0x18u + 0x09u, static_cast<uint8_t>(s));
						ClearNonMiiCssSlotCustomMoveFields(sbOther, 1u, 0xFFu);
					}
					WriteLocalCssSlotNameTagUtf16Be(s, {});
				}
				if (!stayPairedActive)
					g_forceClear1v1P2Panel.store(true, std::memory_order_release);
			}
			// Restore complete custom Mii selection fields (+0x0C..+0x40 + GuestMiiManager CSP)
			// alongside resetFid/resetCid so CSS rematch displays and launches the player's actual
			// custom Mii (e.g. BRAWLER1232) instead of reverting to default 1111 on Vanilla or 4xM.
			constexpr uint32_t kCssSelMiiSlotOffset = 0x40u;
			if (IsGuestWritable(sb0 + 0x18u + kCssSelMiiSlotOffset, 4u))
			{
				if (resetFid >= 1u && resetFid <= 3u)
				{
#if defined(ENABLE_4GLORY_PLUGIN)
					const smash4_online::CssMiiSpecialsOverride miiSpecSnap = SnapshotCssMiiSpecialsOverride();
					(void)ForGloryOnline::Extensions::RestoreCustomMiiToGuestCssSlot(
						static_cast<uint32_t>(retSlot),
						resetFid,
						remMiiSlot,
						GetActiveOnlineCustomMiiSize(),
						/*injectGuestMiiManager=*/true,
						miiSpecSnap.active ? &miiSpecSnap : nullptr);
#else
					const uint32_t liveMiiSlot = ReadBE32(sb0 + 0x18u + kCssSelMiiSlotOffset);
					const uint32_t restoredMiiSlot = ForGloryOnline::Hygiene::ResolvePostMatchCssMiiSaveSlot(
						resetFid, remMiiSlot, liveMiiSlot,
						[](uint32_t, uint8_t) noexcept { return true; });
					WriteBE32(sb0 + 0x18u + kCssSelMiiSlotOffset, restoredMiiSlot);
#endif
				}
				else
				{
					ClearNonMiiCssSlotCustomMoveFields(sb0, (resetFid == 0xFFu) ? 1u : 2u, resetFid, roomCustomFightersRet);
				}
			}
			// Preserve clamped Room/Direct handicap across post-match return; zero strictly outside handicap-enabled modes.
			{
				const EffectiveHandicapPolicy hcPol = GetActiveOnlineHandicapPolicy();
				const uint8_t restoredHcIdx = (hcPol.handicapMode == 2u && hcPol.maxHandicapPct > 0u)
					? ClampHandicapIdxForPolicy(remRoomHcIdx, hcPol)
					: 0u;
				WriteU8(sb0 + 0x18u + 0x00u, restoredHcIdx);
				const uint16_t hcDmg = RetailHandicapDamageForIdx(restoredHcIdx);
				if (IsGuestWritable(kVaCssSelectionBlock + 0x448u + static_cast<uint32_t>(retSlot) * 2u, 2u))
					WriteBE16(kVaCssSelectionBlock + 0x448u + static_cast<uint32_t>(retSlot) * 2u, hcDmg);
				if (IsGuestWritable(kVaCssGlobalHandicapIdx, 4u))
					WriteBE32(kVaCssGlobalHandicapIdx, static_cast<uint32_t>(restoredHcIdx));
				std::lock_guard lk(g_mtx);
				g_rememberedRoomHandicapIdx = restoredHcIdx;
				g_roomHandicapCssTracker.observedFid = resetFid;
				g_roomHandicapCssTracker.observedCoinHeld = (resetFid == 0xFFu);
			}
			g_restoredPortColorThisCssVisit.store(false, std::memory_order_release);
			g_restoredNameTagThisCssVisit.store(false, std::memory_order_release);
			g_cssVisitMiiRestore.Reset();
			(void)RestoreRememberedNameTagToCssSlot(retSlot);
			g_pendingLrasAbort.store(false, std::memory_order_release);
			g_pendingMeleeAbortFlags.store(false, std::memory_order_release);
			g_pendingResultsNetDetach.store(false, std::memory_order_release);
			g_loggedUnpausedAbort.store(false, std::memory_order_release);
			g_loggedLrasFadeAbort.store(false, std::memory_order_release);
			g_abortingToCss.store(false, std::memory_order_release);
			g_battleCtrlThis.store(0u, std::memory_order_release);
			{
				std::lock_guard lk(g_mtx);
				g_lrasHoldFrames = 0;
				g_lrasLastSimFrame = UINT64_MAX;
				g_lrasAbortSimFrame = -1;
				g_remoteLrasAbortLatched = false;
				g_peerDisconnectedLatched = false;
				g_disconnectCountdownFrames = 0;
				g_abortReturnDeadlineFrame = 0;
				g_deferredQueue.Clear();
				g_onlineCssLock = false;
				g_roomLocalReady = false;
				g_lastReportedRoomReady = false;
				g_lastReportedRoomCoinPlaced = false;
				g_lastReportedRoomCoinFid = 0xFFu;
				g_lastReportedRoomCoinCid = 0u;
				g_cssLastRoomLockSig = 0u;
				g_finalizeWinnerSeen = false;
				g_matchEndedSeen = false;
				ResetMatchEndGateLocked();
				TransitionPhaseLocked(MatchLifecyclePhase::CssInteractive, ExitDisposition::None);
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode() && inRoomNow)
				ForGloryOnline::CoreBackend::RoomNotifyReturnedToLobby();
#endif
			cemuLog_log(LogType::Force, "[Smash4Online] Native return complete: PushCSS entered (state -> local_css_idle)");
			if (isOnlineCss)
				UpdateOnlineCssMsbtOverrides();
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCssFinalize(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t cssThis = ctx.gpr[3];
		{
			std::lock_guard lk(g_mtx);
			if (g_cssSceneThis == cssThis || cssThis == 0u)
			{
				g_cssSceneThis = 0u;
				g_onCssLive = false;
				g_cssUpdateFrame = 0u;
				g_cssExitingToMenu = true;
				g_cssEntryLifecycle.OnCssFinalize();
				ClearCssLumenWidgetCachesAndPickerLocked();
			}
			else
			{
				CloseCssMiiSpecialsPickerIfOpenLocked();
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			ClearOfflineCssMiiSpecialsRuntimeLocked(cssThis);
#endif
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookMeleePauseUnpaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t meleePause = ctx.gpr[3];
		if (meleePause >= 0x10000000u)
		{
			g_battleCtrlThis.store(meleePause, std::memory_order_release);
			if (g_pendingMeleeAbortFlags.load(std::memory_order_acquire))
			{
				if (ApplyMeleeAbortFlags(meleePause))
				{
					bool expected = false;
					if (g_loggedUnpausedAbort.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
					{
						cemuLog_log(LogType::Force, "[Smash4Online] MeleePause::State_Unpaused applied abort flags (+0x18C=0,+0x18A=1,+0x18B=1) on 0x{:08x}", meleePause);
					}
				}
			}
		}
		const State stUnpaused = g_state.load(std::memory_order_relaxed);
		if (stUnpaused == State::InMatchRollback && meleePause >= 0x10000000u)
		{
			PauseHookDecision decision{};
			{
				std::lock_guard lk(g_mtx);
				decision = EvaluateOnlinePauseUnpausedHook(
					stUnpaused, g_inRoomSessionMode, g_roomRules.pauseNormal,
					g_activeSetup.pauseEnabled, g_activeSetup.rankedMode, g_activeSetup.startNetSession,
					Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive());
			}
			if (decision.blockPauseEntryFlag && IsGuestWritable(meleePause + 0x18Eu, 1u))
				WriteU8(meleePause + 0x18Eu, 0u);
		}
		if (stUnpaused == State::LaunchingMatch)
		{
			static const uint32_t kTestWarmupTicks = []() -> uint32_t {
				if (const char* v = std::getenv("CEMU_ROLLBACK_TEST_WARMUP_TICKS"); v && v[0])
				{
					const unsigned long n = std::strtoul(v, nullptr, 10);
					return static_cast<uint32_t>(std::min<unsigned long>(n, 1800ul));
				}
				return 300u;
			}();
			bool shouldArmNet = false;
			uint32_t unpausedTick = 0;
			uint32_t post6ATick = 0;
			{
				std::lock_guard lk(g_mtx);
				const bool isReplayNow = Rollback::IsReplayPlaybackActive();
				const bool isSpectateNow = Smash4Spectate::IsEnabled();
				const bool isNetOrReplay =
					g_activeSetup.startNetSession ||
					isReplayNow ||
					isSpectateNow;
				const bool testWarmup = !isNetOrReplay && Rollback::IsTestWaitingStart();
				const bool applyV0322 = ShouldApplyV0322PreFrame0DeterminismPins(
					g_activeSetup.startNetSession || isSpectateNow,
					isReplayNow,
					isReplayNow ? Smash4Online::GetActiveReplayFormatVersion() : 0u);
				uint32_t post6ATicksLocal = g_preFrame0LaunchSync.postMiiHudBustUnpausedTicks.load(std::memory_order_acquire);
				const PreFrame0UnpausedArmDecision armDec = EvaluatePreFrame0UnpausedArmGate(
					isNetOrReplay,
					testWarmup,
					g_pendingOnSimStartEngage,
					applyV0322 && g_preFrame0LaunchSync.hasPostMiiHudBustHook.load(std::memory_order_acquire),
					g_preFrame0LaunchSync.postMiiHudBustReached.load(std::memory_order_acquire),
					applyV0322 && g_hasStageUpdateMainHook.load(std::memory_order_acquire),
					g_preFrame0StageUpdateTicks.load(std::memory_order_acquire),
					kTestWarmupTicks,
					g_unpausedTickCount,
					post6ATicksLocal);
				g_preFrame0LaunchSync.postMiiHudBustUnpausedTicks.store(post6ATicksLocal, std::memory_order_release);
				unpausedTick = armDec.rawUnpausedTicks;
				post6ATick = armDec.postMiiHudBustTicks;
				if (armDec.shouldArm)
				{
					g_pendingOnSimStartEngage = true;
					shouldArmNet = true;
				}
			}
			if (shouldArmNet)
			{
				LogPreFrame0PrngDiagnostic("UnpausedArm");
				Smash4Online::ReseedMatchPrngNow();
				Smash4Online::CanonicalizePreFrame0MatchTimers();
				cemuLog_log(LogType::Force, "[Smash4Online] Post-load MeleePause::State_Unpaused tick={} (post6ATick={}, 0x{:08x}) at bootFrame={} loopTopDrained={} - arming Frame-0 Rollback!",
					unpausedTick, post6ATick, meleePause, Rollback::GetBootSwapCount(), GX2::IsLoopTopDrained() ? 1 : 0);
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	// Hook retail CSS::setNameTagIdx (0x028B70A0) across BOTH Online CSS and Offline CSS
	// (Local Smash 1P-8P & Training Mode, T2/T3/T4) so explicit user dropdown clicks
	// (caller LR 0x028B7B2C) keep active tag + KeyConfig + cross-boot tag-selection.json in sync
	// across every menu, while automatic online panelNametag_refresh wipes never clobber custom controls.
	PoyoBridge::GuestHookAction HookCssSetNameTagIdx(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		if (!g_enabled.load(std::memory_order_relaxed) ||
		    g_inPracticeQueue.load(std::memory_order_acquire) ||
		    !ForGloryOnline::Hygiene::ShouldAllowLocalTagPersistenceMutation(
		        IsCliReplayModeEnabled(),
		        Rollback::IsReplayPlaybackActive(),
		        Smash4Spectate::IsEnabled(),
		        Smash4Spectate::IsActiveMatchPlayback(),
		        false))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t widgetPtr = ctx.gpr[3];
		if (widgetPtr < 0x10000000u || !memory_isAddressRangeAccessible(widgetPtr + 0x18u, 1u))
			return PoyoBridge::GuestHookAction::RunOriginal;
		const int panelSlot = static_cast<int>(static_cast<int8_t>(ReadU8(widgetPtr + 0x18u)));
		if (panelSlot < 0 || panelSlot >= 8)
			return PoyoBridge::GuestHookAction::RunOriginal;

		const uint8_t reqTagIdx = static_cast<uint8_t>(ctx.gpr[4] & 0xFFu);
		const uint32_t callerLr = ctx.lr ? *ctx.lr : 0u;

		bool isOnlineSession = false;
		bool canHandleOnline = false;
		bool testOverride = false;
		uint8_t remIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
		std::string remTag;
		{
			std::lock_guard lk(g_mtx);
			isOnlineSession = g_onlineCssSession;
			testOverride = g_testKeyConfigOverride;
			const int localCssSlot = (g_inRoomSessionMode && g_lastRoomLocalSlot >= 0 && g_lastRoomLocalSlot < 4)
				? g_lastRoomLocalSlot : 0;
			canHandleOnline = isOnlineSession && g_onCssLive && !testOverride && (panelSlot == localCssSlot);
			remIdx = g_rememberedNameTagIdx;
			remTag = g_rememberedNameTag;
		}

		// Offline Local Smash (1P-8P) / Training Mode CSS: observe explicit user dropdown picks
		// so slot 0 tag changes flow seamlessly into Online CSS and cross-boot persistence (T2/T4),
		// without ever interfering with retail offline panel refresh or P2-P8 tags!
		if (!isOnlineSession)
		{
			if (!testOverride && IsExplicitUserCssNameTagCall(callerLr))
			{
				if (panelSlot == 0)
				{
					if (reqTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
					{
						{
							std::lock_guard lk(g_mtx);
							g_persistentTagOverlay.OnOfflineSlotTagSelected(0, ForGloryOnline::Hygiene::kNoNameTagIdx);
							g_rememberedNameTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
							g_hasRememberedKeyConfig = false;
							g_rememberedKeyConfig.fill(0);
							g_rememberedNameTag.clear();
							g_tagPersistenceSync.userExplicitlyPickedTagThisBoot = true;
							g_tagPersistenceSync.currentTagIsBootSeeded = false;
							g_tagPersistenceSync.userExplicitlyClearedOfflineSlot0 = true;
							g_tagPersistenceSync.bootInitialTag.reset();
						}
						g_activeTagRumbleMask.store(0xFFFFFFFFu, std::memory_order_release);
						QueueSaveActiveNameTag(std::string{});
					}
					else
					{
						uint8_t resolvedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
						std::array<uint8_t, 60> liveKc{};
						std::string liveTag;
						uint32_t liveRumbleMask = kNameTagDefaultRumbleMask;
						if (LookupSaveDataNameTagEntry(reqTagIdx, std::string{}, resolvedIdx, liveKc, liveTag, &liveRumbleMask) &&
						    resolvedIdx == reqTagIdx)
						{
							{
								std::lock_guard lk(g_mtx);
								g_persistentTagOverlay.OnOfflineSlotTagSelected(0, resolvedIdx);
								g_rememberedNameTagIdx = resolvedIdx;
								g_hasRememberedKeyConfig = true;
								g_rememberedKeyConfig = liveKc;
								g_rememberedNameTag = liveTag;
								g_tagPersistenceSync.userExplicitlyPickedTagThisBoot = true;
								g_tagPersistenceSync.currentTagIsBootSeeded = false;
								g_tagPersistenceSync.userExplicitlyClearedOfflineSlot0 = false;
								g_tagPersistenceSync.bootInitialTag.reset();
							}
							g_activeTagRumbleMask.store(liveRumbleMask, std::memory_order_release);
							QueueSaveActiveNameTag(liveTag);
						}
					}
				}
				else
				{
					std::lock_guard lk(g_mtx);
					g_persistentTagOverlay.OnOfflineSlotTagSelected(panelSlot, reqTagIdx);
				}
			}
			return PoyoBridge::GuestHookAction::RunOriginal;
		}

		const State curState = g_state.load(std::memory_order_acquire);
		if (!IsInteractiveCssNameTagState(curState) || !canHandleOnline)
			return PoyoBridge::GuestHookAction::RunOriginal;

		if (IsExplicitUserCssNameTagCall(callerLr))
		{
			if (reqTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
			{
				{
					std::lock_guard lk(g_mtx);
					if (g_onlineCssSession && g_onCssLive && !g_testKeyConfigOverride)
					{
						g_persistentTagOverlay.OnOnlineLocalTagChanged(ForGloryOnline::Hygiene::kNoNameTagIdx);
						g_rememberedNameTagIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
						g_hasRememberedKeyConfig = false;
						g_rememberedKeyConfig.fill(0);
						g_rememberedNameTag.clear();
						g_cssMsbtRefreshPending = true;
						g_tagPersistenceSync.userExplicitlyPickedTagThisBoot = true;
						g_tagPersistenceSync.currentTagIsBootSeeded = false;
						g_tagPersistenceSync.userExplicitlyClearedOfflineSlot0 = true;
						g_tagPersistenceSync.bootInitialTag.reset();
					}
				}
				g_activeTagRumbleMask.store(0xFFFFFFFFu, std::memory_order_release);
				QueueSaveActiveNameTag(std::string{});
				g_restoredNameTagThisCssVisit.store(true, std::memory_order_release);
			}
			else
			{
				uint8_t resolvedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				std::array<uint8_t, 60> liveKc{};
				std::string liveTag;
				uint32_t liveRumbleMask = kNameTagDefaultRumbleMask;
				if (LookupSaveDataNameTagEntry(reqTagIdx, std::string{}, resolvedIdx, liveKc, liveTag, &liveRumbleMask) &&
				    resolvedIdx == reqTagIdx)
				{
					{
						std::lock_guard lk(g_mtx);
						if (g_onlineCssSession && g_onCssLive && !g_testKeyConfigOverride)
						{
							g_persistentTagOverlay.OnOnlineLocalTagChanged(resolvedIdx);
							g_rememberedNameTagIdx = resolvedIdx;
							g_hasRememberedKeyConfig = true;
							g_rememberedKeyConfig = liveKc;
							g_rememberedNameTag = liveTag;
							g_cssMsbtRefreshPending = true;
							g_tagPersistenceSync.userExplicitlyPickedTagThisBoot = true;
							g_tagPersistenceSync.currentTagIsBootSeeded = false;
							g_tagPersistenceSync.userExplicitlyClearedOfflineSlot0 = false;
							g_tagPersistenceSync.bootInitialTag.reset();
						}
					}
					g_activeTagRumbleMask.store(liveRumbleMask, std::memory_order_release);
					QueueSaveActiveNameTag(liveTag);
				}
			}
		}
		else if (reqTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
		{
			if (remIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
			{
				// panelNametag_refresh init tried to wipe the local slot back to 0x78 ("No Name"):
				// preserve remembered nametag index so retail CSS::setNameTagIdx commits our tag cleanly.
				ctx.gpr[4] = remIdx;
			}
			else if (!remTag.empty())
			{
				// Fast --boot-to-css path: cross-boot name-only tag may reach panelNametag_refresh
				// before TrySeedBootInitialNameTagFromPersistence resolves its index.
				uint8_t resolvedIdx = ForGloryOnline::Hygiene::kNoNameTagIdx;
				std::array<uint8_t, 60> liveKc{};
				std::string liveTag;
				if (LookupSaveDataNameTagEntry(ForGloryOnline::Hygiene::kNoNameTagIdx, remTag, resolvedIdx, liveKc, liveTag) &&
				    resolvedIdx < ForGloryOnline::Hygiene::kNoNameTagIdx)
				{
					{
						std::lock_guard lk(g_mtx);
						if (g_onlineCssSession && g_onCssLive && !g_testKeyConfigOverride &&
						    g_rememberedNameTagIdx >= ForGloryOnline::Hygiene::kNoNameTagIdx)
						{
							g_rememberedNameTagIdx = resolvedIdx;
							g_hasRememberedKeyConfig = true;
							g_rememberedKeyConfig = liveKc;
							g_rememberedNameTag = liveTag;
							g_tagPersistenceSync.bootInitialTag.reset();
						}
					}
					ctx.gpr[4] = resolvedIdx;
				}
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPauseUpdatePaused(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		const uint32_t meleePause = ctx.gpr[3];
		const bool pendingAbort = g_pendingMeleeAbortFlags.load(std::memory_order_acquire);
		if (meleePause >= 0x10000000u)
		{
			if (g_battleCtrlThis.load(std::memory_order_relaxed) == 0u)
				g_battleCtrlThis.store(meleePause, std::memory_order_release);
			if (pendingAbort)
			{
				if (!Rollback::IsResimulating())
					ClearActiveBattlePauseAndPopupIfNeeded(ctx);
				(void)ApplyMeleeAbortFlags(meleePause);
				// Clear *(meleePause + 0xD0) so retail UpdatePaused (0x02FC5A80) exits State_Paused
				// into State_Unpaused where +0x189..+0x18B triggers BeginQuit (fixes #257 Direct 1v1 LRAS).
				if (IsGuestWritable(meleePause + 0xD0u, 1u))
					WriteU8(meleePause + 0xD0u, 0u);
				return PoyoBridge::GuestHookAction::RunOriginal;
			}
		}
		const State st = g_state.load(std::memory_order_relaxed);
		if (st == State::InMatchRollback)
		{
			PauseHookDecision decision{};
			{
				std::lock_guard lk(g_mtx);
				const bool peerDisc = g_peerDisconnectedLatched || Rollback::HasPeerDisconnected();
				decision = EvaluateOnlinePauseUpdatePausedHook(
					st, g_inRoomSessionMode, g_roomRules.pauseNormal,
					g_activeSetup.pauseEnabled, g_activeSetup.rankedMode, g_activeSetup.startNetSession,
					peerDisc, pendingAbort,
					Rollback::IsReplayPlaybackActive() || Rollback::IsSpectatePlaybackActive());
			}
			if (decision.forceUnpauseFlag && meleePause >= 0x10000000u && IsGuestWritable(meleePause + 0xD0u, 1u))
				WriteU8(meleePause + 0xD0u, 0u);
			if (decision.clearGlobalPauseMask)
			{
				constexpr uint32_t kVaGlobalPauseMask = 0x10496A48u;
				if (memory_isAddressRangeAccessible(kVaGlobalPauseMask, 4u))
					WriteBE32(kVaGlobalPauseMask, 0u);
			}
			// NEVER return GuestHookAction::Return from UpdatePaused: retail 0x02FC5A80..0x02FC5B10
			// must run with *(meleePause + 0xD0) == 0 to execute the native unpause pipeline.
			return PoyoBridge::GuestHookAction::RunOriginal;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookCanTakeSnapshot(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Suppress Pause-menu screenshot/snapshot trigger during online netplay matches so
		// Wii U Album/SD writes never stall or desync rollback.
		const State st = g_state.load(std::memory_order_relaxed);
		if (st == State::InMatchRollback || st == State::ViewingResults ||
		    st == State::LaunchingMatch || st == State::ReturningToCss)
		{
			bool blockSnapshot = false;
			{
				std::lock_guard lk(g_mtx);
				blockSnapshot = g_activeSetup.startNetSession || g_activeSetup.rankedMode;
			}
			if (blockSnapshot)
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookBattleSpawnFighters(PoyoBridge::GuestHookContext&, void*) noexcept
	{
		// BattleScene::spawnFightersFromMatchPlayerSetup (0x02FF141C -> 0x02FF1624):
		// Runs unconditionally for 1v1, 2v2 Teams, FFA, 3P-8P, and Training Mode AFTER BattleScene::init
		// (0x02FF6090 / 0x02FF5F80) and AFTER BattleScene::initManagers (0x02FF6774 -> 0x02EA5BC0) has
		// loaded fighter_param_etc.bin into GlobalFighterParam ([0x102FF448] + 0xE44), immediately before
		// MatchPlayerSetup is copied into FighterCreateParam -> Fighter::init.
		// Online same-skin sub-colors stay strictly gated to online/replay/spectate; offline/Training
		// Mii Specials overrides apply strictly to matching offline/Training Human Mii slots 0..3.
		if (g_state.load(std::memory_order_acquire) == State::LaunchingMatch &&
		    !Rollback::IsResimulating() &&
		    IsOnlineOrPlaybackMatchLaunch())
		{
			ApplyOnlineSameSkinSubColorsToGuestMatchPlayers(/*onlineMatchEnabled=*/true);
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		else if (!IsOnlineOrPlaybackMatchLaunch() &&
		         !Rollback::IsSessionRunning() &&
		         !Rollback::IsResimulating())
		{
			ApplyOfflineCssMiiSpecialsToGuestMatchPlayers();
		}
#endif
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookItemManagerCanDropReward(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Online SaveData firewall for ItemManager::CanDropReward (0x03055D10):
		// Retail suppresses CD / Custom Bag / Trophy reward drops only when ItemManager+0x94 == 2 or 4
		// (Nintendo Online/Tourney). Because online matches run in Offline VS Mode (+0x94 == 1),
		// unguarded callers query local SaveData [0x102FDCFC] and desync whenever peers differ in
		// unlocked CDs/trophies. Must return 0 identically on both live and rollback resim frames.
		const State st = g_state.load(std::memory_order_acquire);
		if (st == State::LaunchingMatch || st == State::InMatchRollback)
		{
			if (ShouldSuppressRewardItemDropsInMatch(st, ShouldApplyV0330PreFrame0HardeningNow()))
			{
				ctx.gpr[3] = 0u;
				return PoyoBridge::GuestHookAction::Return;
			}
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookOlvMgrStartDownloadMiiverseStagePosts(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Online nn_olv2 firewall for Miiverse stage-post downloads (0x02A107D0):
		// Standard BYOF peers without console credentials immediately return 0 (olvMgr+0x67 == 0).
		// Returning 0 unconditionally during online, spectate, and replay matches prevents a peer
		// with Pretendo/NNID credentials from launching an async nn_olv2 download thread and
		// firing MiiversePostMgr callbacks mid-match while keeping offline Miiverse untouched.
		const State st = g_state.load(std::memory_order_acquire);
		if (ShouldSuppressMiiverseStagePostDownload(st, IsOnlineOrPlaybackMatchLaunch()))
		{
			ctx.gpr[3] = 0u;
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	PoyoBridge::GuestHookAction HookPhotoSaveTaskStart(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// #373: Retail PauseMenu State 3 -> State 4 -> State 6 (0x02677FEC) starts PhotoSaveTask
		// (0x02652EB8 -> worker 0x02652904) directly without consulting CanTakeSnapshot (0x02677778).
		// PhotoSaveTask::Run opens a non-dismissible MmenPopupExt_Writing dialog and spins forever
		// if GPU readback (0x03452E14 -> 0x0370C624) or SD mount fails - softlocking BOTH offline
		// and online matches. Completing the task cleanly as cancelled (running=0, finished=1,
		// result=-1) lets PauseMenu State 6 (0x02678004..0x02678080) destroy the task and restore
		// interactive Pause (State 3) with zero softlock and zero rollback desync.
		if (!ShouldInterceptPhotoSaveTaskStart())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t taskVa = ctx.gpr[3];
		if (taskVa >= 0x10000000u && IsGuestWritable(taskVa, 0x14u))
		{
			uint8_t* ptr = memory_getPointerFromVirtualOffset(taskVa);
			Rollback::EnsureWritable(ptr, 0x14u);
			CompleteCancelledPhotoSaveTaskBytes(ptr, 0x14u);
		}
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookPhotoSaveTaskRun(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// #373 defensive guard on PhotoSaveTask::Run (0x02652904): never enter the infinite
		// framebuffer readback / SD wait spin loop.
		if (!ShouldInterceptPhotoSaveTaskStart())
			return PoyoBridge::GuestHookAction::RunOriginal;
		const uint32_t taskVa = ctx.gpr[3];
		if (taskVa >= 0x10000000u && IsGuestWritable(taskVa, 0x14u))
		{
			uint8_t* ptr = memory_getPointerFromVirtualOffset(taskVa);
			Rollback::EnsureWritable(ptr, 0x14u);
			CompleteCancelledPhotoSaveTaskBytes(ptr, 0x14u);
		}
		ctx.gpr[3] = 0u;
		return PoyoBridge::GuestHookAction::Return;
	}

	PoyoBridge::GuestHookAction HookPracticeUpdateMatchState(PoyoBridge::GuestHookContext& ctx, void*) noexcept
	{
		// Prevent PracticeScene's native NEX matchmaking state machine from interfering while queuing online,
		// and drain queued Waiting Room Hold-START ascending click / cancel UI SFX inside PracticeScene.
		if (g_inPracticeQueue.load(std::memory_order_acquire))
		{
			uint32_t seCode = 0u;
			int32_t pitchCents = 0;
			if (g_practiceCancelSfx.Drain(seCode, pitchCents))
				PlayUiSfxPitched(ctx, seCode, pitchCents);
			return PoyoBridge::GuestHookAction::Return;
		}
		return PoyoBridge::GuestHookAction::RunOriginal;
	}

	MatchSetup BuildSelfTestSetup()
	{
		MatchSetup s{};
		s.stageId = 1;       // Battlefield (UI stage ID 1)
		s.stageForm = 0;     // Normal
		s.bgmId = 0xFF;
		s.stockCount = 2;
		s.timeMinutes = 6;
		s.pauseEnabled = false;
		s.autoSkipResults = ResolveDefaultAutoSkipResults();
		s.saltyRunback = false;
		s.startNetSession = false;
		s.matchSeed = 0x534D345300000001ULL;
		// Slot 0: Mario (CSS ID 4), Alt 0
		s.players[0].active = true;
		s.players[0].isCpu = false;
		s.players[0].fighterId = 4u;
		s.players[0].costumeId = 0;
		s.players[0].padSlot = 0;
		s.players[0].nametag.clear();
		s.players[0].displayName = "P1TEST";
		s.players[0].connectCode = "TEST#001";
		// Slot 1: Luigi (CSS ID 12), Alt 0
		s.players[1].active = true;
		s.players[1].isCpu = false;
		s.players[1].fighterId = 12u;
		s.players[1].costumeId = 0;
		s.players[1].padSlot = 1;
		s.players[1].nametag.clear();
		s.players[1].displayName = "P2TEST";
		s.players[1].connectCode = "TEST#002";
		return s;
	}

} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	void OnTitleLoaded()
	{
		if (!IsGameplayRollbackEnvSet())
			return;
#if defined(BUILD_VERSION_STRING)
		ForGloryOnline::TerminateDiagnostics::InstallHandlers(
			ActiveSettings::GetUserDataPath("crashdump"), BUILD_VERSION_STRING);
#else
		ForGloryOnline::TerminateDiagnostics::InstallHandlers(
			ActiveSettings::GetUserDataPath("crashdump"), "unknown");
#endif
		if (!PoyoBridge::IsEnabled())
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Gameplay-only rollback requires Poyo JIT - staying disabled");
			return;
		}

		const uint64_t titleId = CafeSystem::GetForegroundTitleId();
		const uint32_t updHash = CafeSystem::GetRPXHashUpdated();
		if (titleId != kSmash4UsaTitleId || updHash != kSmash4UsaV304RpxHash)
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Title/RPX mismatch (titleId={:016x} updHash={:08x}) - failing closed to whole-machine rollback",
				titleId, updHash);
			return;
		}

		// Verify every required sig4 before arming a single hook (4xM / Project 4 safety gate).
		size_t verified = 0;
		for (const auto& h : kV304Hooks)
		{
			if (!PoyoBridge::VerifyGuestSig4(h.va, h.sig4))
			{
				cemuLog_log(LogType::Force, "[Smash4Online] sig4 mismatch at 0x{:08x} ({}) - failing closed to whole-machine rollback",
					h.va, h.name);
				if (h.required)
					return;
			}
			else
			{
				++verified;
			}
		}

		// Allocate dynamic CODE_CAVE scratch arena via RPLLoader_AllocateCodeCaveMem (zero overlap with 4xM patches.txt).
		if (!AllocateScratchArena())
		{
			cemuLog_log(LogType::Force, "[Smash4Online] Dynamic CODE_CAVE scratch arena allocation failed - failing closed");
			return;
		}
		g_localSourceExplicitlyChosen.store(false, std::memory_order_release);
		g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::Vpad), std::memory_order_release);
		g_activeLocalGcPort.store(0u, std::memory_order_release);
		g_modalCloseDrainMask.store(0u, std::memory_order_release);
		g_currentSceneIsResult.store(false, std::memory_order_release);
		ClearOutputShaderStageFlags();

		// Install hooks (MainLoopSeam, ShouldRunMidFrameCatchupUpdate, and SceneChange use leaf=false).
		PoyoBridge::RegisterGuestHook(0x033F3868u, &HookMainLoopSeam, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x033F3AA8u, &HookShouldRunMidFrameCatchupUpdate, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x033B9F18u, &HookSceneChange, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x033BA034u, &HookSceneChange, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02177468u, &HookEnterState, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02176C80u, &HookSeqUpdate, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x0217721Cu, &HookLaunchMelee, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x02FF69A8u, &HookOnSimStart, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaStageManagerOnLoadComplete, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(kVaStageManagerOnLoadComplete, &HookStageManagerOnLoadComplete, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaXVillageOnLoadComplete, kSig4XVillageOnLoadComplete))
			PoyoBridge::RegisterGuestHook(kVaXVillageOnLoadComplete, &HookAcStageOnLoadComplete, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaVillage2OnLoadComplete, kSig4Village2OnLoadComplete))
			PoyoBridge::RegisterGuestHook(kVaVillage2OnLoadComplete, &HookAcStageOnLoadComplete, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaXVillageEndOnLoadComplete, kSig4XVillageEndOnLoadComplete))
			PoyoBridge::RegisterGuestHook(kVaXVillageEndOnLoadComplete, &HookAcStageOnLoadComplete, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaVillage2EndOnLoadComplete, kSig4Village2EndOnLoadComplete))
			PoyoBridge::RegisterGuestHook(kVaVillage2EndOnLoadComplete, &HookAcStageOnLoadComplete, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaBattleLoaderState5, kSig4BattleLoaderState5))
			PoyoBridge::RegisterGuestHook(kVaBattleLoaderState5, &HookBattleLoaderState5, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaBattleLoaderState7, kSig4BattleLoaderState7))
			PoyoBridge::RegisterGuestHook(kVaBattleLoaderState7, &HookBattleLoaderState7, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaBattleLoaderState7PreStageInit, kSig4BattleLoaderState7PreStageInit))
			PoyoBridge::RegisterGuestHook(kVaBattleLoaderState7PreStageInit, &HookBattleLoaderState7PreStageInit, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaMarioMakerRollThemeAndSeed, kSig4MarioMakerRollThemeAndSeed))
			PoyoBridge::RegisterGuestHook(kVaMarioMakerRollThemeAndSeed, &HookMarioMakerRollThemeAndSeed, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaItemManagerCanDropReward, kSig4ItemManagerCanDropReward))
			PoyoBridge::RegisterGuestHook(kVaItemManagerCanDropReward, &HookItemManagerCanDropReward, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaOlvMgrStartDownloadMiiverseStagePosts, kSig4OlvMgrStartDownloadMiiverseStagePosts))
			PoyoBridge::RegisterGuestHook(kVaOlvMgrStartDownloadMiiverseStagePosts, &HookOlvMgrStartDownloadMiiverseStagePosts, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaBattleSpawnFighters, kSig4BattleSpawnFighters))
			PoyoBridge::RegisterGuestHook(kVaBattleSpawnFighters, &HookBattleSpawnFighters, nullptr, true);
		if (LaunchSettings::IsTrainingModpackLaunch() &&
		    PoyoBridge::VerifyGuestSig4(kVaModelDeferredDestroyQueueUpdate, kSig4ModelDeferredDestroyQueueUpdate))
		{
			PoyoBridge::RegisterGuestHook(kVaModelDeferredDestroyQueueUpdate, &HookModelDeferredDestroyQueueUpdate, nullptr, false);
			cemuLog_log(LogType::Force,
				"[Smash4Online] Installed training-modpack ModelDeferredDestroyQueue::Update GC un-starvation guard (0x{:08x})",
				kVaModelDeferredDestroyQueueUpdate);
		}
		if (PoyoBridge::VerifyGuestSig4(kVaStageManagerInitPostLoad, { 0x7C0802A6u, 0x9421FFE0u, 0xDBE10010u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(kVaStageManagerInitPostLoad, &HookStageManagerInitPostLoad, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaStageManagerUpdateMainStage, { 0x9421FFA8u, 0x93810008u, 0x7C0802A6u, 0xDBA10028u }))
		{
			PoyoBridge::RegisterGuestHook(kVaStageManagerUpdateMainStage, &HookStageManagerUpdateMainStage, nullptr, true);
			g_hasStageUpdateMainHook.store(true, std::memory_order_release);
		}
		if (PoyoBridge::VerifyGuestSig4(kVaBattleSceneState6APostMiiHudBust, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
		{
			PoyoBridge::RegisterGuestHook(kVaBattleSceneState6APostMiiHudBust, &HookBattleScenePostMiiHudBust, nullptr, true);
			g_preFrame0LaunchSync.hasPostMiiHudBustHook.store(true, std::memory_order_release);
		}
		if (PoyoBridge::VerifyGuestSig4(kVaCssSetNameTagIdx, { 0x7C0802A6u, 0x9421FF78u, 0x93C10080u, 0x93E10084u }))
		{
			PoyoBridge::RegisterGuestHook(kVaCssSetNameTagIdx, &HookCssSetNameTagIdx, nullptr, true);
			g_hasCssSetNameTagIdxHook.store(true, std::memory_order_release);
		}
		PoyoBridge::RegisterGuestHook(0x030B6B74u, &HookSetSlotKeyConfig, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02A476FCu, { 0x7C0802A6u, 0x9421FFC8u, 0x93E10034u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02A476FCu, &HookPadDeviceMapperCheckAndRebindSlot, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FBC450u, { 0x9421FFB0u, 0xBEA10024u, 0x7C0802A6u, 0x90010054u }))
			PoyoBridge::RegisterGuestHook(0x02FBC450u, &HookOnEnterResult, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x02FBC9F8u, &HookUpdateResult, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FBD100u, &HookIsResultFinished, nullptr, true);
		PoyoBridge::RegisterGuestHook(0x02FBD1E0u, &HookOnExitResult, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x021773A8u, &HookState5ReturnToCss, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x02176FACu, &HookPushCss, nullptr, false);
		PoyoBridge::RegisterGuestHook(0x02FC5A24u, &HookPauseUpdatePaused, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02677778u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x489A9695u }))
			PoyoBridge::RegisterGuestHook(0x02677778u, &HookCanTakeSnapshot, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaPhotoSaveTaskStart, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(kVaPhotoSaveTaskStart, &HookPhotoSaveTaskStart, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaPhotoSaveTaskRun, { 0x9421EA28u, 0xBEE115B4u, 0x7C0802A6u, 0x900115DCu }))
			PoyoBridge::RegisterGuestHook(kVaPhotoSaveTaskRun, &HookPhotoSaveTaskRun, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02FC5D54u, { 0x9421FFC0u, 0xBF210024u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FC5D54u, &HookMeleePauseUnpaused, nullptr, true);
		// Layer A/C Phase 4: MatchResult winner finalization, BattleController end & LRAS/abort hooks
		if (PoyoBridge::VerifyGuestSig4(kVaBattleControllerComputeMatchRanks, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(kVaBattleControllerComputeMatchRanks, &HookComputeMatchRanks, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02FD5158u, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }))
			PoyoBridge::RegisterGuestHook(0x02FD5158u, &HookFinalizeWinner, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02FD6420u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FD6420u, &HookOnMatchEnd, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02FD53ACu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FD53ACu, &HookCheckMatchEnd, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaBattleCtrlMatchEndBanner, { 0x9421FFE0u, 0x7C0802A6u, 0xBF61000Cu, 0x90010024u }))
			PoyoBridge::RegisterGuestHook(kVaBattleCtrlMatchEndBanner, &HookBattleCtrlMatchEndBanner, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaBattleCtrlMatchEndWait, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(kVaBattleCtrlMatchEndWait, &HookBattleCtrlMatchEndWait, nullptr, true);
		g_matchEndGateRuntime.hasNativeFadeOutFns.store(
			PoyoBridge::VerifyGuestSig4(kVaFadeManagerSetMode, { 0x90830004u, 0x4E800020u, 0x8983002Du, 0x2C0C0000u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFadeManagerStartDefault, { 0x38C00001u, 0x4BFFFF58u, 0x38A00000u, 0x4BFFFFF4u }),
			std::memory_order_release);
		if (PoyoBridge::VerifyGuestSig4(0x02FC6300u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasStateLrasDone = true;
		if (PoyoBridge::VerifyGuestSig4(0x02FC6374u, { 0x7C0802A6u, 0x9421FFC0u, 0x93C10038u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x02FC6374u, &HookCheckLras, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02FC577Cu, { 0x8803018Cu, 0x2C000000u, 0x4182000Cu, 0x38600000u }))
			PoyoBridge::RegisterGuestHook(0x02FC577Cu, &HookGetQuitState, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaMeleeSceneIntroWait, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(kVaMeleeSceneIntroWait, &HookMeleeSceneIntroWait, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaMeleeSceneStateBattle, { 0x9421F510u, 0xBF010AD0u, 0x7C0802A6u, 0x90010AF4u }))
			PoyoBridge::RegisterGuestHook(kVaMeleeSceneStateBattle, &HookMeleeSceneStateBattle, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaMenuCommonSwitchMode, { 0x9421FFE8u, 0x7C0802A6u, 0xBF810008u, 0x7C7E1B78u }))
			g_hasMenuCommonSwitchMode = true;
		if (PoyoBridge::VerifyGuestSig4(kVaMenuCommonLoadSync, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasMenuCommonLoadSync = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSoundMgrSetMenuBgmFlag, { 0x80630000u, 0x4BFFFFF4u, 0x81830000u, 0x886C02F4u }))
			g_hasSoundMgrSetMenuBgmFlag = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSoundMgrPlayBgmGroup, { 0x80630000u, 0x4BFFF080u, 0x38000009u, 0x3D601016u }))
			g_hasSoundMgrPlayBgmGroup = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSoundMgrSetOnlineAllowDlcBgm, { 0x81830000u, 0x988C034Cu, 0x4E800020u, 0x39800000u }))
			g_hasSoundMgrSetOnlineAllowDlcBgm = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSoundSeMgrStopAllBanks, { 0x80630000u, 0x4BFFFF98u, 0x90830314u, 0x4E800020u }))
			g_hasSoundSeMgrStopAllBanks = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSoundSeMgrUnpauseAll, { 0x80630000u, 0x4BFFFFF4u, 0x9421FF70u, 0x7C0802A6u }))
			g_hasSoundSeMgrUnpauseAll = true;
		if (PoyoBridge::VerifyGuestSig4(kVaCssBaseIsFirstEntry, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x80630000u }))
			g_hasCssBaseIsFirstEntry = true;
		if (PoyoBridge::VerifyGuestSig4(kVaUnlockIsFighterAvailable, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7E1B78u }))
			g_hasUnlockIsFighterAvailable = true;
		if (PoyoBridge::VerifyGuestSig4(kVaUnlockIsStageAvailable, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7E1B78u }))
			g_hasUnlockIsStageAvailable = true;
		InitDlcEntitlementFallbackFromEnv();
		// Layer C: Runtime MSBT override + Online menu button hooks (verified above)
		if (PoyoBridge::VerifyGuestSig4(0x0337A100u, { 0x7C0802A6u, 0x9421FFE8u, 0xBF810008u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x0337A100u, &HookMsbtGetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x036720BCu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x036720BCu, &HookMsbtGetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029ABBE8u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x029ABBE8u, &HookMenuDecideSlot, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x029ABDF0u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029ABDF0u, &HookMenuViewUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x029ABF58u, { 0x9421FFE0u, 0xBFA10014u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x029ABF58u, &HookMenuSetActive, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x029AD320u, { 0x9421FFE8u, 0xBFA1000Cu, 0x7C0802A6u, 0x9001001Cu }))
		{
			// Registered non-leaf (false) so HookMenuBtnSeqUpdate can invoke
			// MenuButtonSequenceScene::switchView (0x029ACEA4) via CallGuest after ConnectOnlineConfirm.
			PoyoBridge::RegisterGuestHook(0x029AD320u, &HookMenuBtnSeqUpdate, nullptr, false);
			g_hasMenuBtnSeqUpdate = true;
		}
		if (PoyoBridge::VerifyGuestSig4(kVaMenuButtonSwitchView, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			g_hasMenuBtnSwitchView = true;
		if (PoyoBridge::VerifyGuestSig4(0x029ABC68u, { 0x81430144u, 0x554C103Au, 0x7D636214u, 0x7D835214u }))
			PoyoBridge::RegisterGuestHook(0x029ABC68u, &HookMenuViewAddButtonEntry, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaLayoutCtrlGetRootHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C9F2378u }))
			g_hasLayoutCtrlGetRootHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcDtor, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcDtor = true;
		if (PoyoBridge::VerifyGuestSig4(0x029ACE04u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029ACE04u, &HookMenuButtonOpenView, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02028920u, { 0x7C0802A6u, 0x9421FF58u, 0x93E100A4u, 0x93A1009Cu }))
			PoyoBridge::RegisterGuestHook(0x02028920u, &HookBootSeqEnterState, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02C881D4u, { 0x9421FF40u, 0xBF2100A4u, 0x7C0802A6u, 0x7C7F1B78u }))
		{
			PoyoBridge::RegisterGuestHook(0x02C881D4u, &HookMenuSeqTransition, nullptr, true);
			g_hasMenuSeqTransition = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x029EE0A0u, { 0x3D80102Fu, 0x818C79E0u, 0x880C0001u, 0x2C000000u }))
			PoyoBridge::RegisterGuestHook(0x029EE0A0u, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE2A4u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x029EE2A4u, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EB78Cu, { 0x3D801034u, 0x818C08F4u, 0x886C0000u, 0x4E800020u }))
			PoyoBridge::RegisterGuestHook(0x029EB78Cu, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE0E8u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x029EE0E8u, &HookReturnVoid, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029ED8A8u, { 0x3D830001u, 0x800C3794u, 0x68000001u, 0x7C000034u }))
			PoyoBridge::RegisterGuestHook(0x029ED8A8u, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x029EE23Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x39600001u }))
			PoyoBridge::RegisterGuestHook(0x029EE23Cu, &HookReturnOne, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0223FE40u, { 0x7C0802A6u, 0x9421FFE0u, 0xBF810010u, 0x7C7F1B79u }))
			PoyoBridge::RegisterGuestHook(0x0223FE40u, &HookStageSelectCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0231811Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B79u }))
			PoyoBridge::RegisterGuestHook(0x0231811Cu, &HookFriendListCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0293B030u, { 0x9421FFD0u, 0xBF61001Cu, 0x7C0802A6u, 0x7CBE2B78u }))
			PoyoBridge::RegisterGuestHook(0x0293B030u, &HookIsMenuButtonEnabled, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02946220u, { 0x80C30000u, 0x38600001u, 0x2C060000u, 0x4D820020u }))
			PoyoBridge::RegisterGuestHook(0x02946220u, &HookIsMenuButtonEnabled, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301C8F4u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }))
			PoyoBridge::RegisterGuestHook(0x0301C8F4u, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301C96Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x0301C96Cu, &HookReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0301CA00u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }))
			PoyoBridge::RegisterGuestHook(0x0301CA00u, &HookReturnZero, nullptr, true);
		// Layer C: Native Online CSS integration hooks
		if (PoyoBridge::VerifyGuestSig4(0x020469A0u, { 0x9421FFC8u, 0xBF410020u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x020469A0u, &HookCssNormalSetupLayout, nullptr, false);
		// Note: 0x02049D14 is a shared 31-vtable CSS event lookup, NOT btn_03 - never hook/block it!
		if (PoyoBridge::VerifyGuestSig4(kVaCssBtn03ClickRules, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
		{
			PoyoBridge::RegisterGuestHook(kVaCssBtn03ClickRules, &HookCssBtn03ClickRules, nullptr, true);
			g_hasCssBtn03ClickRules = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x028AD898u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }))
			PoyoBridge::RegisterGuestHook(0x028AD898u, &HookCssBtn02Click, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCssStockNumberClick, { 0x7C0802A6u, 0x90010004u, 0x9421FFE0u, 0x3D601049u }))
			PoyoBridge::RegisterGuestHook(kVaCssStockNumberClick, &HookCssStockDecClick, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCssStockDecClick, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D601049u }))
			PoyoBridge::RegisterGuestHook(kVaCssStockDecClick, &HookCssStockDecClick, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCssStockIncClick, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3CA01049u }))
			PoyoBridge::RegisterGuestHook(kVaCssStockIncClick, &HookCssStockIncClick, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCssSetupStockStepper, { 0x7C0802A6u, 0x9421FFC0u, 0x93C10038u, 0x7C7E1B78u }))
			g_hasCssSetupStockStepper = true;
		if (PoyoBridge::VerifyGuestSig4(kVaCssBtnSetEnabled, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasCssBtnSetEnabled = true;
		if (PoyoBridge::VerifyGuestSig4(0x028AB1B8u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }))
			PoyoBridge::RegisterGuestHook(0x028AB1B8u, &HookCssBtn08Click, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02051650u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02051650u, &HookCssBlockOfflineExitReturnZero, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x020523B8u, { 0x9421F518u, 0x7C0802A6u, 0xBF610AD4u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x020523B8u, &HookCssBlockOfflineExitVoid, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCssBaseFinalize, { 0x9421FDB8u, 0xBF610234u, 0x7C0802A6u, 0x9001024Cu }))
		{
			g_hasCssBaseFinalize = true;
			PoyoBridge::RegisterGuestHook(kVaCssBaseFinalize, &HookCssFinalize, nullptr, true);
		}
		if (PoyoBridge::VerifyGuestSig4(0x020532A4u, { 0x9421FFD8u, 0xBF410010u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x020532A4u, &HookCssUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02051A58u, { 0x7C0802A6u, 0x9421FFB8u, 0x93C10040u, 0x93A1003Cu }))
			PoyoBridge::RegisterGuestHook(0x02051A58u, &HookCssOnReadyBannerPressed, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0290CD88u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }))
			PoyoBridge::RegisterGuestHook(0x0290CD88u, &HookCssIsReadyToFight, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02049BC0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x02049BC0u, &HookCssSetReadyBanner, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028954F4u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x028954F4u, &HookLumenSetTextUtf16, nullptr, true);
		// Layer C Phase 2: Native 4-Panel Room CSS panel click, nametag & team color hooks
		if (PoyoBridge::VerifyGuestSig4(0x028BB95Cu, { 0x9421FF48u, 0xBEE10094u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BB95Cu, &HookCssPanelNameClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BCD28u, { 0x7C0802A6u, 0x9421FF68u, 0x93E10094u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BCD28u, &HookCssTeamFlagClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B191Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x88630018u }))
			PoyoBridge::RegisterGuestHook(0x028B191Cu, &HookCssFace2CollideClick, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8A08u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028B8A08u, &HookCssPanelWidgetDispatch, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0290BB6Cu, { 0x9421FF78u, 0xBF21006Cu, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x0290BB6Cu, &HookCssRegisterSlotNametag, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BB4E4u, { 0x9421FF50u, 0xBF61009Cu, 0x7C0802A6u, 0x7CBE2B78u }))
			PoyoBridge::RegisterGuestHook(0x028BB4E4u, &HookCssPanelNameRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0309A41Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }))
			PoyoBridge::RegisterGuestHook(0x0309A41Cu, &HookCssLumenSetTextByLabel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BCE7Cu, { 0x9421FF88u, 0xBF610064u, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BCE7Cu, &HookCssTeamFlagUpdate, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8E98u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028B8E98u, &HookCssPanelFrameUpdateTeam, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8C64u, { 0x9421FF28u, 0xBF2100BCu, 0x7C0802A6u, 0x7C9F2378u }))
			PoyoBridge::RegisterGuestHook(0x028B8C64u, &HookCssPanelFrameBuildLabel, nullptr, true);
		// Online-only CSS same-skin selection hooks (zero offline/local Smash impact)
		if (PoyoBridge::VerifyGuestSig4(kVaCssIsCostumeOccupied, kSig4CssIsCostumeOccupied))
			PoyoBridge::RegisterGuestHook(kVaCssIsCostumeOccupied, &HookCssIsCostumeOccupied, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaCssDedupSlotCostume, kSig4CssDedupSlotCostume))
			PoyoBridge::RegisterGuestHook(kVaCssDedupSlotCostume, &HookCssDedupSlotCostume, nullptr, true);
		// Layer C Phase 3: Native StageSelectScene stage striking & counterpicking hooks
		if (PoyoBridge::VerifyGuestSig4(0x02176C04u, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x38610008u }))
			g_hasBuildMatchFromCss = true;
		if (PoyoBridge::VerifyGuestSig4(kVaStateMachineRequestState, { 0x80030040u, 0x540C103Au, 0x7C8C192Eu, 0x4BFFFFE8u }))
			g_hasStateStackReplaceTop = true;
		if (PoyoBridge::VerifyGuestSig4(0x02176FF0u, { 0x9421FF88u, 0x7C0802A6u, 0xBF410060u, 0x9001007Cu }))
		{
			PoyoBridge::RegisterGuestHook(0x02176FF0u, &HookEnterState2, nullptr, true);
			g_hasEnterState2 = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x0301B858u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x9001001Cu }))
			PoyoBridge::RegisterGuestHook(0x0301B858u, &HookShouldEnterStageSelect, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaStageSelectV11Init, { 0x9421FDD0u, 0xBE4101F8u, 0x7C0802A6u, 0x90010234u }))
			PoyoBridge::RegisterGuestHook(kVaStageSelectV11Init, &HookStageSelectInit, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaStageSelectV15Finalize, { 0x7C0802A6u, 0x9421FFE0u, 0xBF810010u, 0x90010024u }))
			PoyoBridge::RegisterGuestHook(kVaStageSelectV15Finalize, &HookStageSelectFinalize, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02246218u, { 0x9421FFE0u, 0xBF810010u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02246218u, &HookStageSelectUpdate, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaStageSelectChangePage, { 0x9421FFB8u, 0x7C0802A6u, 0xBFA1003Cu, 0x7C7F1B78u }))
			g_hasSssChangePage = true;
		if (PoyoBridge::VerifyGuestSig4(0x02245B18u, { 0x9421FF30u, 0xBE210084u, 0xDBE100C0u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x02245B18u, &HookStageSelectDecideStage, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaStageRandomPickStage, { 0x9421FEF8u, 0xBDC100C0u, 0x7C0802A6u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(kVaStageRandomPickStage, &HookStageRandomPickStage, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x02245840u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7CBF2B78u }))
			PoyoBridge::RegisterGuestHook(0x02245840u, &HookStageSelectCanSelect, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02244A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02244A44u, &HookStageSelectBlockCancel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02244CE0u, { 0x9421FD78u, 0xBFA1027Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x02244CE0u, &HookStageSelectBlockCancel, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x030A9354u, { 0x280400C7u, 0x81430000u, 0x3920FFFFu, 0x40810040u }))
			PoyoBridge::RegisterGuestHook(0x030A9354u, &HookStageParamGetMaxPlayers, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0298D068u, { 0x9421FCE8u, 0xBDC102D0u, 0x7D1C4378u, 0x7CFB3B78u }))
			PoyoBridge::RegisterGuestHook(0x0298D068u, &HookStageIconGridSetup, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x02896360u, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFFACu }))
			PoyoBridge::RegisterGuestHook(0x02896360u, &HookLumenSetTextByLabelBySlot, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaLumenSetTextUtf16BySlot, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFF98u }))
		{
			PoyoBridge::RegisterGuestHook(kVaLumenSetTextUtf16BySlot, &HookLumenSetTextUtf16BySlot, nullptr, true);
			g_hasLumenSetTextUtf16BySlot = true;
		}
		if (PoyoBridge::VerifyGuestSig4(0x028961FCu, { 0x9421F7E0u, 0xBF61080Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028961FCu, &HookLumenSetTextByLabelFmtBySlot, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCommitSlotEntry, { 0x9421F5F0u, 0x7C0802A6u, 0xBF0109F0u, 0x7C7E1B79u }))
			g_hasCommitSlotEntry = true;
		// Native 1:1 Room CSS cursor architecture: keep 0x0290953C/0x029098C4/0x02909BB4 unhooked (identity
		// cursorIdx == slot == visual panel), gate CursorManager::tryJoinPad & activateCursor strictly to
		// cursors[localSlot] (P1..P4), and enforce ownership guards on fighter click/unselect!
		if (PoyoBridge::VerifyGuestSig4(kVaCursorMgrTryJoinPad, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C9E2378u }))
			PoyoBridge::RegisterGuestHook(kVaCursorMgrTryJoinPad, &HookCursorMgrTryJoinPad, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(kVaCursorMgrActivateCursor, { 0x9421FD50u, 0xBEC10288u, 0x7C0802A6u, 0x7C9E2378u }))
		{
			PoyoBridge::RegisterGuestHook(kVaCursorMgrActivateCursor, &HookCursorMgrActivateCursor, nullptr, true);
			g_hasCursorMgrActivate = true;
		}
		if (PoyoBridge::VerifyGuestSig4(kVaCursorMgrDeactivateCursor, { 0x9421FD58u, 0xBF010288u, 0x7C0802A6u, 0x7C7B1B78u }))
			g_hasCursorMgrDeactivate = true;
		if (PoyoBridge::VerifyGuestSig4(kVaCssCoinSetPos, { 0x81840000u, 0x80040004u, 0x91830010u, 0x90030014u }))
			g_hasCssCoinSetPos = true;
		if (PoyoBridge::VerifyGuestSig4(kVaCssCoinSetFighterId, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7C1B78u }))
			g_hasCssCoinSetFighterId = true;
		if (PoyoBridge::VerifyGuestSig4(kVaPanelMgrGetFighterIconPos, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }))
			g_hasPanelMgrGetFighterIconPos = true;
		if (PoyoBridge::VerifyGuestSig4(kVaPanelMgrGetFighterIconSize, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }))
			g_hasPanelMgrGetFighterIconSize = true;
		if (PoyoBridge::VerifyGuestSig4(kVaPanelMgrHasFighterIcon, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x4BFFEC51u }))
			g_hasPanelMgrHasFighterIcon = true;
		if (PoyoBridge::VerifyGuestSig4(kVaMenuCtrlDecide, { 0x7C0802A6u, 0x9421FF90u, 0x93E1006Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(kVaMenuCtrlDecide, &HookMenuCtrlDecide, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaCssCoinMoveToward, { 0xD0230034u, 0x39800001u, 0x99830024u, 0x81650004u }))
			PoyoBridge::RegisterGuestHook(kVaCssCoinMoveToward, &HookCssCoinMoveToward, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaPadManagerGetPad, { 0x89830000u, 0x2C0C0000u, 0x41820020u, 0x2804001Au }))
			g_hasPadMgrGetPad = true;
		if (PoyoBridge::VerifyGuestSig4(kVaCssOnMiiSelected, { 0x7C0802A6u, 0x9421FFD8u, 0x93810018u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(kVaCssOnMiiSelected, &HookCssOnMiiSelected, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0204CC08u, { 0x9421FF50u, 0x7C0802A6u, 0xBF410098u, 0x7C9E2378u }))
			PoyoBridge::RegisterGuestHook(0x0204CC08u, &HookCssOnClickFighter, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x0204CD6Cu, { 0x7C0802A6u, 0x9421FF90u, 0x93C10068u, 0x93E1006Cu }))
			PoyoBridge::RegisterGuestHook(0x0204CD6Cu, &HookCssUnselectFighter, nullptr, true);
		// Native Smash 4 Rules, Stage Switch & Item Switch (RuleSequenceScene)
		if (PoyoBridge::VerifyGuestSig4(0x021F70C8u, { 0x7C0802A6u, 0x9421FF58u, 0x93810098u, 0x93A1009Cu }))
			PoyoBridge::RegisterGuestHook(0x021F70C8u, &HookRuleViewSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F4A14u, { 0x28050001u, 0x41800010u, 0x41820098u, 0x38600000u }))
			PoyoBridge::RegisterGuestHook(0x021F4A14u, &HookRuleViewIsRowEditable, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F7728u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F7728u, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FA928u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021FA928u, &HookRuleViewExitScene, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F48FCu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x38A00002u }))
			PoyoBridge::RegisterGuestHook(0x021F48FCu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8348u, { 0x9421FF98u, 0xBF610034u, 0x7C0802A6u, 0xDBC10048u }))
			PoyoBridge::RegisterGuestHook(0x021F8348u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F879Cu, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F879Cu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F88A8u, { 0x9421FFA0u, 0xBF410028u, 0x7C0802A6u, 0xDBE10050u }))
			PoyoBridge::RegisterGuestHook(0x021F88A8u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8B8Cu, { 0x7C0802A6u, 0x9421FFA0u, 0xDBC10040u, 0x13DEF4A0u }))
			PoyoBridge::RegisterGuestHook(0x021F8B8Cu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8F10u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }))
			PoyoBridge::RegisterGuestHook(0x021F8F10u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F8FD8u, { 0x7C0802A6u, 0x9421FF60u, 0xDBE10090u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x021F8FD8u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F9990u, { 0x7C0802A6u, 0x9421FFB0u, 0xDBE10040u, 0x13FFFCA0u }))
			PoyoBridge::RegisterGuestHook(0x021F9990u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FF994u, { 0x9421FF48u, 0x7C0802A6u, 0xBFA100ACu, 0x900100BCu }))
			PoyoBridge::RegisterGuestHook(0x021FF994u, &HookRuleStageSwitchSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x022005D4u, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x022005D4u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FFE8Cu, { 0x9421FFB0u, 0xBE010010u, 0x7C0802A6u, 0x7C771B78u }))
			PoyoBridge::RegisterGuestHook(0x021FFE8Cu, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021FFDB4u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x021FFDB4u, &HookRuleStageSwitchExit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2944u, { 0x9421FEB0u, 0xBEC10128u, 0x7C0802A6u, 0x90010154u }))
			PoyoBridge::RegisterGuestHook(0x021F2944u, &HookRuleItemSwitchSetupLayout, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F35CCu, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F35CCu, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2828u, { 0x9421FEB0u, 0x7C0802A6u, 0xBFA10144u, 0x7C9E2378u }))
			PoyoBridge::RegisterGuestHook(0x021F2828u, &HookRuleGuestBlockEdit, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2F74u, { 0x9421FFD0u, 0xBF210014u, 0x7C0802A6u, 0x7C7B1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F2F74u, &HookRuleGuestNoWrite, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x021F2E8Cu, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }))
			PoyoBridge::RegisterGuestHook(0x021F2E8Cu, &HookRuleItemSwitchExit, nullptr, true);
		// Native PopupManager (ui/lumen/popup2)
		g_hasNativePopup =
			PoyoBridge::VerifyGuestSig4(kVaPopupParamCtor, { 0x7C0802A6u, 0x9421FFE8u, 0xBFA1000Cu, 0x7C7F1B79u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerOpen, { 0x9421FE78u, 0xBDE10134u, 0xDBE10178u, 0x13FFFCA0u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerShow, { 0x39800001u, 0x91830AE0u, 0x4E800020u, 0x80630AD8u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerGetResult, { 0x80630AD8u, 0x4E800020u, 0x80630AD4u, 0x4E800020u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerClose, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x7C6A1B78u }) &&
			PoyoBridge::VerifyGuestSig4(kVaPopupManagerIsBusy, { 0x81630AE0u, 0x396BFFFEu, 0x280B0001u, 0x39800001u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFixedStrDtor, { 0x2C030000u, 0x4D820020u, 0x548007FFu, 0x4D820020u });
		// Native CSS Lumen polish (btn_08 wrench, panel nothing/ctr, win counter)
		if (PoyoBridge::VerifyGuestSig4(0x028AB270u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028AB270u, &HookBtn08CustomWidgetRefresh, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028BAF80u, { 0x9421FFD8u, 0x7C0802A6u, 0xBF610014u, 0x7C7E1B79u }))
			PoyoBridge::RegisterGuestHook(0x028BAF80u, &HookPanelNothingCtrCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028BC764u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C7F1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BC764u, &HookPanelNothingSetVisible, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028BC824u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028BC824u, &HookPanelCtrRefresh, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028B83F8u, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93E1001Cu }))
			PoyoBridge::RegisterGuestHook(0x028B83F8u, &HookPanelWinCtor, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B8508u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93A1000Cu }))
			PoyoBridge::RegisterGuestHook(0x028B8508u, &HookOnlineCssPanelWinRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B7430u, { 0x9421FE60u, 0xBEE1017Cu, 0x7C0802A6u, 0x7C7E1B78u }))
			PoyoBridge::RegisterGuestHook(0x028B7430u, &HookPanelNametagRefresh, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(0x028B204Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }))
			PoyoBridge::RegisterGuestHook(0x028B204Cu, &HookCpuDialRefresh, nullptr, false);
		if (PoyoBridge::VerifyGuestSig4(0x028B20E4u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x7C9F2378u }))
			PoyoBridge::RegisterGuestHook(0x028B20E4u, &HookCpuDialHitTest, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaCharaFaceOnEvent, { 0x7C0802A6u, 0x9421FFE0u, 0x93E1001Cu, 0x7C9F2378u }))
			PoyoBridge::RegisterGuestHook(kVaCharaFaceOnEvent, &HookCharaFaceOnEvent, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaCharaFaceOnHover, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }))
			PoyoBridge::RegisterGuestHook(kVaCharaFaceOnHover, &HookCharaFaceOnHover, nullptr, true);
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcCopyHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcCopyHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcSetVisible, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasLumenMcSetVisible = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenGetRoot, { 0x7C0802A6u, 0x9421FFF0u, 0x7C6C1B78u, 0x93E1000Cu }))
			g_hasLumenGetRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenWrapRoot, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }))
			g_hasLumenWrapRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenReleaseRawRoot, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasLumenReleaseRawRoot = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGetChildByPath, { 0x7C0802A6u, 0x9421FF78u, 0xBFA1007Cu, 0x7C7F1B78u }))
			g_hasLumenMcGetChildByPath = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLayoutGetMovieClip, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }))
			g_hasLayoutGetMovieClip = true;
		g_hasLumenTimelineTransform =
			memory_isAddressRangeAccessible(kVaDisplayListGetChildAtTimelineDepth, 16u) &&
			memory_isAddressRangeAccessible(kVaLumenStrongRelease, 16u) &&
			memory_isAddressRangeAccessible(kVaLumenSetX, 16u) &&
			memory_isAddressRangeAccessible(kVaLumenSetY, 16u) &&
			memory_isAddressRangeAccessible(kVaLumenSetScaleX, 16u) &&
			memory_isAddressRangeAccessible(kVaLumenSetScaleY, 16u);
		g_hasLumenTimelineFlush =
			PoyoBridge::VerifyGuestSig4(kVaDisplayListClear, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93810008u }) &&
			PoyoBridge::VerifyGuestSig4(kVaMovieClipRebuildFrame, { 0x9421FFE0u, 0x7C0802A6u, 0xBF410008u, 0x7C7E1B78u });
		g_hasLumenSetAlpha =
			PoyoBridge::VerifyGuestSig4(kVaLumenSetAlpha, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u });
		g_hasBtn02Refresh =
			PoyoBridge::VerifyGuestSig4(kVaBtn02Refresh, { 0x7C0802A6u, 0x9421FFD8u, 0x93E10024u, 0x7C7F1B78u });
		if (PoyoBridge::VerifyGuestSig4(kVaUiSfxPlay, { 0x80630000u, 0x4BFFFD84u, 0x9421FF70u, 0x7C0802A6u }))
			g_hasUiSfxPlay = true;
		if (PoyoBridge::VerifyGuestSig4(kVaUiSfxRelease, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasUiSfxRelease = true;
		if (PoyoBridge::VerifyGuestSig4(kVaUiSfxSetPitch, { 0x7C0802A6u, 0x9421FFD8u, 0xDBE10018u, 0x13FFFCA0u }))
			g_hasUiSfxSetPitch = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGetChild, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C9F2378u }))
			g_hasLumenMcGetChild = true;
		if (memory_isAddressRangeAccessible(kVaLumenMcSetLabel, 16u))
		{
			const std::array<uint32_t, 4> words = {
				ReadBE32(kVaLumenMcSetLabel + 0u),
				ReadBE32(kVaLumenMcSetLabel + 4u),
				ReadBE32(kVaLumenMcSetLabel + 8u),
				ReadBE32(kVaLumenMcSetLabel + 12u),
			};
			if (ForGloryOnline::Hygiene::IsValidLumenMcSetLabelEntry(words))
			{
				g_hasLumenMcSetLabel = true;
				if (words[0] != ForGloryOnline::Hygiene::kLumenMcSetLabelVanillaPrologue[0])
				{
					cemuLog_log(LogType::Force,
						"[Smash4Online] kVaLumenMcSetLabel (0x{:08x}) has valid PPC branch trampoline (0x{:08x}) - keeping native SSS/Lumen animations enabled",
						kVaLumenMcSetLabel, words[0]);
				}
			}
		}
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcGotoAndStop, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasLumenMcGotoAndStop = true;
		if (PoyoBridge::VerifyGuestSig4(kVaLumenMcReleaseHandle, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }))
			g_hasLumenMcReleaseHandle = true;
		if (PoyoBridge::VerifyGuestSig4(kVaGetGameState, { 0x9421FFE0u, 0xBF410008u, 0x7C0802A6u, 0x90010024u }))
			g_hasGetGameState = true;
		if (PoyoBridge::VerifyGuestSig4(kVaResolveAppState, { 0x7C0802A6u, 0x9421FFE8u, 0xBFA1000Cu, 0x9001001Cu }))
			g_hasResolveAppState = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSetTeamRules, { 0x7C0802A6u, 0x9421FB58u, 0xBFA1049Cu, 0x7C7E1B78u }))
			g_hasSetTeamRules = true;

		if (PoyoBridge::VerifyGuestSig4(0x033FD92Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasSceneReqSetName = true;
		if (PoyoBridge::VerifyGuestSig4(kVaMenuTearDown, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
			g_hasMenuTearDown = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSceneManagerPopScene, { 0x81830044u, 0x880C0051u, 0x2C000000u, 0x4C820020u }))
			g_hasPopScene = true;
		if (PoyoBridge::VerifyGuestSig4(kVaSceneManagerReplaceIfNamed, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }))
		{
			g_hasReplaceSceneIfNamed = true;
			PoyoBridge::RegisterGuestHook(kVaSceneManagerReplaceIfNamed, &HookSceneChange, nullptr, false);
		}
		if (PoyoBridge::VerifyGuestSig4(kVaSceneManagerResetAndReplaceScene, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }))
		{
			g_hasResetAndReplaceScene = true;
			PoyoBridge::RegisterGuestHook(kVaSceneManagerResetAndReplaceScene, &HookSceneChange, nullptr, false);
		}
		if (PoyoBridge::VerifyGuestSig4(kVaSceneManagerPushScene, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }))
			g_hasScenePush = true;
		if (PoyoBridge::VerifyGuestSig4(kVaStateQueueClear, { 0x39800000u, 0x91830008u, 0x99830010u, 0x9183000Cu }))
			g_hasStateQueueClear = true;
		if (PoyoBridge::VerifyGuestSig4(kVaStateQueuePush, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }))
			g_hasStateQueuePush = true;
		if (PoyoBridge::VerifyGuestSig4(kVaPracticeSceneUpdateMatchState, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }))
		{
			PoyoBridge::RegisterGuestHook(kVaPracticeSceneUpdateMatchState, &HookPracticeUpdateMatchState, nullptr, false);
			g_hasPracticeUpdateMatchState = true;
		}
		g_hasPracticeActivateHelpers =
			PoyoBridge::VerifyGuestSig4(kVaStageInit1, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }) &&
			PoyoBridge::VerifyGuestSig4(kVaStageInit2, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }) &&
			PoyoBridge::VerifyGuestSig4(kVaStageSetPractice, { 0x9421FEB8u, 0xBF610134u, 0x7C0802A6u, 0x7C7B1B78u }) &&
			PoyoBridge::VerifyGuestSig4(kVaStageInit3, { 0x9421FFD0u, 0xBEE1000Cu, 0x7C0802A6u, 0x90010034u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFighterForceWaitFromEntry, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFighterEnableControls, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }) &&
			PoyoBridge::VerifyGuestSig4(kVaFighterSetActive, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x7C9E2378u });
		g_hasStageInitCore = PoyoBridge::VerifyGuestSig4(
			kVaStageInitCore, { 0x9421FFD8u, 0x7C0802A6u, 0xBF21000Cu, 0x7C7F1B78u });
		g_hasFadeMgrFinishImmediate = PoyoBridge::VerifyGuestSig4(
			kVaFadeManagerFinishImmediate, { 0x39800001u, 0x99830000u, 0x81830008u, 0x2C0C0000u });
		g_hasFadeMgrFadeImmediate = PoyoBridge::VerifyGuestSig4(
			kVaFadeManagerFadeImmediate, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u });
		g_hasFadeMgrFadeInFast = PoyoBridge::VerifyGuestSig4(
			kVaFadeManagerFadeInFast, { 0x81830008u, 0x2C0C0000u, 0x4D820020u, 0x38800000u });
		g_hasFadeMgrFadeOutFast = PoyoBridge::VerifyGuestSig4(
			kVaFadeManagerFadeOutFast, { 0x81830008u, 0x2C0C0001u, 0x4D820020u, 0x38C00002u });
		g_hasHomeButtonSetLock = PoyoBridge::VerifyGuestSig4(
			kVaHomeButtonSetLock, { 0x7C0802A6u, 0x9421FFE8u, 0xBF810008u, 0x7C7F1B78u });
		g_hasPopupManagerForceClose = PoyoBridge::VerifyGuestSig4(
			kVaPopupManagerForceClose, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x7C6A1B78u });
		g_hasBattleHudClosePause = PoyoBridge::VerifyGuestSig4(
			kVaBattleHudClosePause, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u });
		g_hasApplyCustomSlotEquipment = PoyoBridge::VerifyGuestSig4(
			kVaApplyCustomSlotEquipment, kSig4ApplyCustomSlotEquipment);
		g_hasResultInitControllersHook = PoyoBridge::VerifyGuestSig4(
			kVaResultInitControllers, kSig4ResultInitControllers);
		if (g_hasResultInitControllersHook)
			PoyoBridge::RegisterGuestHook(kVaResultInitControllers, &HookResultInitControllers, nullptr, false);
		g_hasResultIsPerPlayerReadyHook = PoyoBridge::VerifyGuestSig4(
			kVaResultIsPerPlayerReadyMode, kSig4ResultIsPerPlayerReadyMode);
		if (g_hasResultIsPerPlayerReadyHook)
			PoyoBridge::RegisterGuestHook(kVaResultIsPerPlayerReadyMode, &HookResultIsPerPlayerReadyMode, nullptr, true);
		g_hasResultCanSaveReplayHook = PoyoBridge::VerifyGuestSig4(
			kVaResultCanSaveReplay, kSig4ResultCanSaveReplay);
		if (g_hasResultCanSaveReplayHook)
			PoyoBridge::RegisterGuestHook(kVaResultCanSaveReplay, &HookResultCanSaveReplay, nullptr, true);
		g_hasOsSleepMsWrapper = PoyoBridge::VerifyGuestSig4(
			kVaOsSleepMsWrapper, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u });
		if (g_hasOsSleepMsWrapper &&
		    PoyoBridge::VerifyGuestSig4(
		        kVaBattleResourceMgrDestroyAllSlots,
		        { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }))
		{
			PoyoBridge::RegisterGuestHook(
				kVaBattleResourceMgrDestroyAllSlots,
				&HookBattleResourceManagerDestroyAllSlots,
				nullptr,
				false);
		}

		if (const char* lm = std::getenv("CEMU_SMASH4_LOG_MSBT"); lm && lm[0] && lm[0] != '0')
			g_logMsbtLabels = true;

		g_selfTest.enabled = IsSelfTestEnvSet();
		bool bootToOnline = !LaunchSettings::IsForGloryOfflineOnlyLaunch();
		if (const char* bto = std::getenv("CEMU_SMASH4_BOOT_TO_ONLINE"); bto && bto[0] == '0' && bto[1] == '\0')
			bootToOnline = false;
		if (const char* fbto = std::getenv("FORGLORY_BOOT_TO_ONLINE"); fbto && fbto[0] == '0' && fbto[1] == '\0')
			bootToOnline = false;
		g_bootToOnlinePending.store(bootToOnline, std::memory_order_release);
		g_bootToOnlineWantWifiView.store(false, std::memory_order_release);
		g_returnToOnlineMenuOnExit.store(false, std::memory_order_release);
		g_onlineMenuTransitionState.ResetAll();
		g_activeMenuViewId.store(-1, std::memory_order_release);
		g_activeMenuViewVtbl.store(0u, std::memory_order_release);
		g_wifiHiddenBtnMask.store(0u, std::memory_order_release);
		g_baseSnapshotBootFrame.store(0u, std::memory_order_release);
		g_visitedOffline3dBeforeBaseSnapshot.store(false, std::memory_order_release);
		ResetActiveReplaySimVersion();
		ResetModGraphicPackActivationDiagnostic();
		{
			std::lock_guard lk(g_mtx);
			g_preFrame0Forensics = {};
		}
		g_eligible.store(true, std::memory_order_release);
		g_enabled.store(true, std::memory_order_release);
		TransitionPhase(MatchLifecyclePhase::Booting);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			ForGloryOnline::CoreBackend::SetActive(true);
			ForGloryOnline::CoreBackend::SetActiveManifestSha256(
				ForGloryOnline::Extensions::ResolveManifestSha256FromEnv());
		}
#endif
		EnsureBrawlOnlineCoreInit();
#if defined(ENABLE_4GLORY_PLUGIN)
		if (IsForGloryMode())
		{
			std::string onlineDirCopy;
			{
				std::lock_guard lk(g_mtx);
				onlineDirCopy = g_onlineDir;
			}
			ForGloryOnline::Extensions::OnTitleLoaded(onlineDirCopy);
		}
#endif
		SeedDefaultBrawlOnlineMsbtOverrides();
		Smash4Theme::RequestLoad();
		Smash4AudioRollback::ArmHooks();

		// Emit a clean Cafe OS loader trampoline at USA v304 0x04B7B710 -> relocated GX2Invalidate HLE stub
		// so mods calling the raw RPX trampoline address (e.g. PortColors_US_v288 _pcrHandFlushC) resolve
		// cleanly instead of sliding through zero-filled padding past .text.
		constexpr uint32_t kVaGx2InvalidateCallSite = 0x0341B660u;
		constexpr uint32_t kVaGx2InvalidateTrampoline = 0x04B7B710u;
		if (memory_isAddressRangeAccessible(0x0341B658u, 16u) &&
		    ReadBE32(0x0341B658u) == 0x38A000C0u &&
		    ReadBE32(0x0341B65Cu) == 0x38600044u &&
		    ReadBE32(0x0341B664u) == 0x39400030u &&
		    memory_isAddressRangeAccessible(kVaGx2InvalidateTrampoline, 16u) &&
		    ReadBE32(kVaGx2InvalidateTrampoline + 0u) == 0u &&
		    ReadBE32(kVaGx2InvalidateTrampoline + 4u) == 0u &&
		    ReadBE32(kVaGx2InvalidateTrampoline + 8u) == 0u &&
		    ReadBE32(kVaGx2InvalidateTrampoline + 12u) == 0u)
		{
			const uint32_t callInsn = ReadBE32(kVaGx2InvalidateCallSite);
			uint32_t target = 0u;
			if ((callInsn & 0xFC000001u) == 0x48000001u)
			{
				int32_t li = static_cast<int32_t>(callInsn & 0x03FFFFFCu);
				if (li & 0x02000000)
					li -= 0x04000000;
				const bool isAbs = (callInsn & 0x00000002u) != 0u;
				target = isAbs ? static_cast<uint32_t>(li)
				               : static_cast<uint32_t>(static_cast<int32_t>(kVaGx2InvalidateCallSite) + li);
			}
			if (target != 0u && target != kVaGx2InvalidateTrampoline && memory_isAddressRangeAccessible(target, 4u))
			{
				if (target < 0x02000000u)
				{
					// ba target (preserves all GPRs and LR)
					WriteBE32(kVaGx2InvalidateTrampoline, 0x48000002u | (target & 0x03FFFFFCu));
				}
				else
				{
					WriteBE32(kVaGx2InvalidateTrampoline + 0u, 0x3D800000u | ((target >> 16u) & 0xFFFFu));
					WriteBE32(kVaGx2InvalidateTrampoline + 4u, 0x618C0000u | (target & 0xFFFFu));
					WriteBE32(kVaGx2InvalidateTrampoline + 8u, 0x7D8903A6u);
					WriteBE32(kVaGx2InvalidateTrampoline + 12u, 0x4E800420u);
				}
				PPCRecompiler_invalidateRange(kVaGx2InvalidateTrampoline, kVaGx2InvalidateTrampoline + 16u);
				PoyoBridge::InvalidateRange(kVaGx2InvalidateTrampoline, kVaGx2InvalidateTrampoline + 16u);
				cemuLog_log(LogType::Force, "[Smash4Online] Installed USA v304 GX2Invalidate loader trampoline at 0x{:08x} -> 0x{:08x}",
					kVaGx2InvalidateTrampoline, target);
			}
		}

		cemuLog_log(LogType::Force, "[Smash4Online] Armed Gameplay-Only Rollback for Smash 4 USA v304 ({}/{} sig4 hooks verified, backend={}, selfTest={})",
			verified, std::size(kV304Hooks),
			IsForGloryMode() ? "4glory" : (BrawlOnlineCore::IsAvailable() ? "brawl_online_core" : "stub"),
			g_selfTest.enabled ? 1 : 0);
	}

	void OnRollbackConfirmedFrame(int32_t confirmedFrame) noexcept
	{
		if (confirmedFrame < 0)
			return;
		int32_t prev = Detail::g_matchEndGateRuntime.confirmedSimFrame.load(std::memory_order_acquire);
		while (confirmedFrame > prev &&
		       !Detail::g_matchEndGateRuntime.confirmedSimFrame.compare_exchange_weak(
			       prev, confirmedFrame, std::memory_order_acq_rel, std::memory_order_acquire))
		{
		}
		if (GetMatchLifecyclePhase() == MatchLifecyclePhase::InMatchActive)
		{
			std::lock_guard lk(Detail::g_mtx);
			Detail::CommitConfirmedMatchResultIfReadyLocked(/*forceOnExit=*/false);
		}
	}

	void OnRollbackBeforeRestore(int32_t targetSimFrame) noexcept
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		ForGloryOnline::Extensions::OnRollbackRestore(targetSimFrame);
#endif
		if (GetMatchLifecyclePhase() == MatchLifecyclePhase::InMatchActive)
		{
			std::lock_guard lk(Detail::g_mtx);
			if (Rollback::IsReplayPlaybackActive() &&
			    Detail::g_matchEndGateRuntime.gate.match_end_candidate_seen &&
			    targetSimFrame >= 0 &&
			    targetSimFrame <= Detail::g_matchEndGateRuntime.gate.match_end_candidate_sim_frame)
			{
				Detail::g_matchEndGateRuntime.gate.reset();
				Detail::g_matchEndedSeen = false;
				Detail::g_finalizeWinnerSeen = false;
				VulkanShaderObs::SetSpeculativeResultPaused(false);
				Rollback::SetMatchPerfSpeculativePaused(false);
				return;
			}
			const bool hadCandidate = Detail::g_matchEndGateRuntime.gate.match_end_candidate_seen;
			const bool hadResultEntered = Detail::g_matchEndGateRuntime.gate.result_entered;
			Detail::g_matchEndGateRuntime.gate.on_rollback_restore(targetSimFrame);
			if (hadCandidate && !Detail::g_matchEndGateRuntime.gate.match_end_candidate_seen &&
			    !Detail::g_matchEndGateRuntime.gate.match_result_committed)
			{
				Detail::g_matchEndedSeen = false;
				Detail::g_finalizeWinnerSeen = false;
			}
			const auto telemetryResume =
				Detail::g_matchEndGateRuntime.gate.resolve_post_rollback_restore_telemetry_action(
					hadCandidate, hadResultEntered);
			if (telemetryResume == MatchEndResultGateState::TelemetryAction::kResumeAfterRollback ||
			    (!Detail::g_matchEndGateRuntime.gate.result_entered &&
			     !Detail::g_matchEndGateRuntime.gate.match_result_committed &&
			     (VulkanShaderObs::IsSpeculativeResultPaused() || Rollback::IsMatchPerfSpeculativePaused())))
			{
				VulkanShaderObs::SetSpeculativeResultPaused(false);
				Rollback::SetMatchPerfSpeculativePaused(false);
			}
		}
	}

} // namespace Smash4Online
