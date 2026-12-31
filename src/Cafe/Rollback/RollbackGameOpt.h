#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace RollbackGameOpt
{
	struct ResimSkipHookDesc
	{
		uint32_t pc;
		bool zeroR3;
		const char* label;
		std::array<uint32_t, 4> sig4{ 0u, 0u, 0u, 0u };
	};

	// Verified USA v304 / v1.1.7 Level 1 resim-skip descriptor table (single source of truth).
	// NOTE: 0x028FA184 (BattleUiManager::update) is intentionally EXCLUDED because it updates
	// Banner::syncLayoutActiveFlag (bannerLayout+0x2B), which MeleeRule::SuddenDeathCheck polls
	// via BattleUiManager::getActiveBannerId() across TIME! -> Sudden Death transitions.
	// NOTE: 0x033027B4 (SceneManager::prepareRender2) is intentionally EXCLUDED because it calls
	// 0x03338554 -> 0x03340B7C to drain and free (0x03341674) the per-frame 20-byte std::list of
	// deferred scene-object registration/update/removal ops. Skipping it across multi-frame rollback
	// resimulation bursts leaves freed objects queued, causing a use-after-free 0xC0000005 crash
	// dereferencing vtable+0x9c in 0x0372FAAC on the next rendered frame.
	// NOTE: 0x02BF3C68 (BattleObjectManager::updateVisuals) is intentionally EXCLUDED from Level 1
	// (moved to Level 2) because it is the sole per-frame caller of MotionModule::vt[+0x174] ->
	// 0x0331630C -> 0x03316448 (`stb r0, 0xf1(r31)`) that clears FighterModel+0xF1 for every fighter
	// with SwingBone/cape/hair/dress data (+0xF0 == 1). Skipping it during rollback resimulation
	// leaves +0xF1 stuck at 1 across resim frames and into the next live frame, causing
	// FighterModel::stepSwingBone (0x03314FB8) to rewind SwingBone state back to the stale T-k
	// backup buffer via 0x036B726C instead of advancing (and also skips SwingBoneObj::vt[+0x2C]
	// at 0x036B5970 and ModelObj+0x74C reset at 0x0342485C).
	inline constexpr ResimSkipHookDesc kSmash4UsaV304Level1Descs[] = {
		{ 0x03333a48u, false, "core0_scene_render",                 { 0x9421ffb0u, 0xbee1000cu, 0xdbc10030u, 0x13def4a0u } },
		{ 0x03333060u, false, "RenderManager::renderMainCore1",     { 0x7c2b0b78u, 0x9421fef0u, 0xbeabffd4u, 0x7c0802a6u } },
		{ 0x03302748u, false, "SceneManager::prepareRender1",       { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x7c7f1b78u } },
		{ 0x0333100cu, false, "endRenderWait_gx2Flush",             { 0x7c0802a6u, 0x9421ffe0u, 0x93c10018u, 0x93e1001cu } },
		{ 0x037173ecu, false, "NU::CommandDrawModel::execute",      { 0x9421ffe0u, 0xbf410008u, 0x7c0802a6u, 0x7c7c1b78u } },
		{ 0x03717748u, false, "NU::CommandDrawCustomDraw::execute", { 0x9421ffe0u, 0x7c0802a6u, 0xbf61000cu, 0x7c7e1b78u } },
		{ 0x036decc4u, false, "NU3G::drawSubmitA",                  { 0x9421ffd0u, 0xbf410018u, 0x7c0802a6u, 0x7c7c1b78u } },
		{ 0x036df03cu, false, "NU3G::drawSubmitB",                  { 0x9421ffd0u, 0xbf61001cu, 0x7c0802a6u, 0x7c9f2378u } },
		{ 0x023a7fe0u, false, "MeleeScene::preUpdate1",             { 0x9421ffe0u, 0xbf61000cu, 0x7c0802a6u, 0x90010024u } },
		{ 0x02919e48u, false, "MeleeScene::preUpdate2_submitA",     { 0x7c0802a6u, 0x9421ffe8u, 0x93810008u, 0x93a1000cu } },
		{ 0x03023dc8u, false, "MeleeScene::preUpdate2_submitB",     { 0x7c0802a6u, 0x9421ffd0u, 0xdbe10020u, 0x13fffca0u } },
		{ 0x0287e96cu, false, "MeleeScene::preUpdate2_submitC",     { 0x9421ff80u, 0x93e1002cu, 0x7c0802a6u, 0xdb810040u } },
		{ 0x0309bef4u, false, "MeleeScene::preUpdate2_uiA",         { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x90010014u } },
		{ 0x0309bf60u, false, "MeleeScene::preUpdate2_uiB",         { 0x7c0802a6u, 0x90010004u, 0x9421fff8u, 0x81830000u } },
		{ 0x02fbd46cu, false, "BattleApp::preRenderUi",             { 0x7c0802a6u, 0x9421ffd8u, 0x93c10020u, 0x93a1001cu } },
		{ 0x02fca150u, false, "BattleApp::updateVisualList",        { 0x9421ffd0u, 0xbf210014u, 0x7c0802a6u, 0x90010034u } },
		{ 0x033fbe6cu, false, "BattleApp::runRenderCallbacks",      { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x7c7f1b78u } },
	};

	// Verified USA Base v16 (cross_f.rpx hash 0xdf40dcd0) Level 1 table.
	// NOTE: 0x030792FC (SceneManager::prepareRender2) is likewise EXCLUDED to prevent deferred queue UAF.
	inline constexpr ResimSkipHookDesc kSmash4UsaBaseLevel1Descs[] = {
		{ 0x030a9f90u, false, "core0_scene_render" },
		{ 0x030a95c8u, false, "RenderManager::renderMainCore1" },
		{ 0x03079290u, false, "SceneManager::prepareRender1" },
		{ 0x030a7588u, false, "endRenderWait_gx2Flush" },
		{ 0x0347fbf4u, false, "NU::CommandDrawModel::execute" },
		{ 0x0347ff50u, false, "NU::CommandDrawCustomDraw::execute" },
		{ 0x03447b8cu, false, "NU3G::drawSubmitA" },
		{ 0x03447f04u, false, "NU3G::drawSubmitB" },
		{ 0x022d3e60u, false, "MeleeScene::preUpdate1" },
		{ 0x02736c6cu, false, "MeleeScene::preUpdate2_submitA" },
		{ 0x02d8f460u, false, "MeleeScene::preUpdate2_submitB" },
		{ 0x0269be24u, false, "MeleeScene::preUpdate2_submitC" },
		{ 0x02e08070u, false, "MeleeScene::preUpdate2_uiA" },
		{ 0x02e080dcu, false, "MeleeScene::preUpdate2_uiB" },
		{ 0x02d3092cu, false, "BattleApp::preRenderUi" },
	};

	inline constexpr uint64_t kSmash4UsaTitleId = 0x0005000010144f00ULL;
	inline constexpr uint32_t kSmash4UsaBaseRpxHash = 0xdf40dcd0u; // v16 (base disc / Rev 10)
	inline constexpr uint32_t kSmash4UsaV304RpxHash = 0xc80dd694u; // v304 (v1.1.7 final update + DLC)

	// Verified NU::Graphics::flushQueues -> NU::GPUStreamOutSkinningManager::DrainBeginStreamOut
	// patch descriptors. Level-1 resim skip omits core0_scene_render (0x03333A48 / 0x030A9F90),
	// which was the sole caller of DrainBeginStreamOut, while submitFrame still calls flushQueues
	// and flips CommandManager+0x24's double-buffered bump arena. Draining GPUStreamOutSkinningManager
	// inside flushQueues before CommandManager::+0x7C eliminates dangling head_cmd arena UAF
	// (LR=0x0373141C in NU::CommandBeginGPUSkinningStreamOut::execute) with 0-byte visual diff.
	struct Smash4GpuStreamOutDrainProfile
	{
		uint32_t rpxHash;
		const char* versionLabel;
		uint32_t sig4Addr;
		uint32_t patchSite;
		uint32_t origCallee;
		uint32_t drainFn;
		std::array<uint32_t, 4> patchSig4;
		std::array<uint32_t, 4> drainSig4;
	};

	inline constexpr std::array<Smash4GpuStreamOutDrainProfile, 2> kSmash4GpuStreamOutDrainProfiles = {{
		{
			kSmash4UsaV304RpxHash,
			"USA v304/1.1.7",
			0x0371F14Cu,
			0x0371F150u,
			0x036E7BE4u,
			0x036E981Cu,
			{ 0x807f00b4u, 0x4bfc8a95u, 0x80ff00b4u, 0x80670010u },
			{ 0x7c0802a6u, 0x9421ffe8u, 0x93c10010u, 0x7c7e1b78u },
		},
		{
			kSmash4UsaBaseRpxHash,
			"USA base v16",
			0x03487954u,
			0x03487958u,
			0x03450AACu,
			0x034526E4u,
			{ 0x807f00b4u, 0x4bfc9155u, 0x80ff00b4u, 0x80670010u },
			{ 0x7c0802a6u, 0x9421ffe8u, 0x93c10010u, 0x7c7e1b78u },
		},
	}};

	inline constexpr const Smash4GpuStreamOutDrainProfile* ResolveSmash4GpuStreamOutDrainProfile(
		uint64_t titleId, uint32_t rpxHash) noexcept
	{
		if (titleId != kSmash4UsaTitleId)
			return nullptr;
		for (const auto& prof : kSmash4GpuStreamOutDrainProfiles)
		{
			if (prof.rpxHash == rpxHash)
				return &prof;
		}
		return nullptr;
	}

	inline constexpr bool IsPpcBranchInRange(uint32_t from, uint32_t to) noexcept
	{
		const int64_t diff = static_cast<int64_t>(to) - static_cast<int64_t>(from);
		return ((diff & 3LL) == 0LL) && diff >= -0x2000000LL && diff < 0x2000000LL;
	}

	inline constexpr uint32_t EncodePpcBl(uint32_t from, uint32_t to) noexcept
	{
		return 0x48000001u | (static_cast<uint32_t>(to - from) & 0x03fffffcu);
	}

	// Builds the 25-instruction PowerPC Wii U EABI code cave for NU::Graphics::flushQueues:
	//   1. Allocates 16-byte stack frame (no red-zone writes below r1) and saves LR at 0x14(r1).
	//   2. Calls original ShaderParameterBuffer flush (r3 = *(r31 + 0xB4), return value unused).
	//   3. Loads r3 = *(r31 + 0x158) (SkinningManagerContainer*), invokes vtable[+0x24](r3, 2)
	//      (GetSkinningManager(2)), and if non-null invokes DrainBeginStreamOut(r3).
	//   4. Restores LR and stack pointer and returns via blr.
	inline constexpr std::array<uint32_t, 25> BuildSmash4GpuStreamOutDrainCave(
		uint32_t origCallee, uint32_t drainFn) noexcept
	{
		return {
			0x7c0802a6u,                                             // [0]  mflr  r0
			0x9421fff0u,                                             // [1]  stwu  r1, -0x10(r1)
			0x90010014u,                                             // [2]  stw   r0, 0x14(r1)
			0x3d800000u | ((origCallee >> 16u) & 0xffffu),           // [3]  lis   r12, origCallee@h
			0x618c0000u | (origCallee & 0xffffu),                    // [4]  ori   r12, r12, origCallee@l
			0x7d8903a6u,                                             // [5]  mtctr r12
			0x4e800421u,                                             // [6]  bctrl
			0x807f0158u,                                             // [7]  lwz   r3, 0x158(r31)
			0x2c030000u,                                             // [8]  cmpwi r3, 0
			0x41820030u,                                             // [9]  beq   epilogue (+12 insns -> [21])
			0x81830000u,                                             // [10] lwz   r12, 0x0(r3)
			0x818c0024u,                                             // [11] lwz   r12, 0x24(r12)
			0x7d8903a6u,                                             // [12] mtctr r12
			0x38800002u,                                             // [13] li    r4, 2
			0x4e800421u,                                             // [14] bctrl
			0x2c030000u,                                             // [15] cmpwi r3, 0
			0x41820014u,                                             // [16] beq   epilogue (+5 insns -> [21])
			0x3d800000u | ((drainFn >> 16u) & 0xffffu),              // [17] lis   r12, drainFn@h
			0x618c0000u | (drainFn & 0xffffu),                       // [18] ori   r12, r12, drainFn@l
			0x7d8903a6u,                                             // [19] mtctr r12
			0x4e800421u,                                             // [20] bctrl
			0x80010014u,                                             // [21] lwz   r0, 0x14(r1)  ; epilogue
			0x7c0803a6u,                                             // [22] mtlr  r0
			0x38210010u,                                             // [23] addi  r1, r1, 0x10
			0x4e800020u,                                             // [24] blr
		};
	}

	template <typename ReadU32Fn, typename WriteU32Fn>
	inline bool TryInstallSmash4GpuStreamOutDrain(
		const Smash4GpuStreamOutDrainProfile& prof,
		uint32_t caveAddr,
		ReadU32Fn&& readU32,
		WriteU32Fn&& writeU32) noexcept
	{
		if (caveAddr == 0u || !IsPpcBranchInRange(prof.patchSite, caveAddr))
			return false;
		for (uint32_t i = 0u; i < 4u; ++i)
		{
			uint32_t word = 0u;
			if (!readU32(prof.sig4Addr + i * 4u, word) || word != prof.patchSig4[i])
				return false;
		}
		for (uint32_t i = 0u; i < 4u; ++i)
		{
			uint32_t word = 0u;
			if (!readU32(prof.drainFn + i * 4u, word) || word != prof.drainSig4[i])
				return false;
		}
		const auto cave = BuildSmash4GpuStreamOutDrainCave(prof.origCallee, prof.drainFn);
		for (uint32_t i = 0u; i < static_cast<uint32_t>(cave.size()); ++i)
		{
			if (!writeU32(caveAddr + i * 4u, cave[i]))
				return false;
		}
		return writeU32(prof.patchSite, EncodePpcBl(prof.patchSite, caveAddr));
	}

	inline constexpr std::span<const ResimSkipHookDesc> GetSmash4UsaV304Level1Descs() noexcept
	{
		return kSmash4UsaV304Level1Descs;
	}

	inline constexpr std::span<const ResimSkipHookDesc> GetSmash4UsaBaseLevel1Descs() noexcept
	{
		return kSmash4UsaBaseLevel1Descs;
	}

	// Default auto-SKIP_DSP policy on resimulation. Kept false by default so AX/DSP voice
	// cursors advance monotonically across rollback resimulation instead of pinning BGM/SFX
	// at the restored frame (machine-gun replay trap); CEMU_ROLLBACK_SKIP_DSP=1 remains opt-in.
	inline constexpr bool kDefaultAutoSkipDspOnResim = false;

	// Resolve active game-specific resim optimization profile for the loaded title + RPX hash.
	// Controlled by CEMU_ROLLBACK_GAME_OPT (or CEMU_SMASH4_RESIM_OPT):
	//   0 = disabled (general rollback only)
	//   1 = exact visuals (default ON for verified profiles; 0-byte 1080p pixel diff, autoSkipDsp=0)
	//   2 = aggressive BrawlOnline ResimHide-style (also skips decorative VFX/cloth/UV-scroll prep during resim)
	void OnRollbackArmed();

	// Whether the active profile recommends skipping Core 2 AX/DSP work during resimulation.
	bool ShouldSkipDspOnResim();

	// Default auto-enable policy for parallel Core 2 audio scheduling. Kept false by default
	// until determinism + mixed Core2-ON/OFF soak passes; opt-in via CEMU_PARALLEL_CORE2=1
	// (or CEMU_PARALLEL_CORE2_AUTO=1 for profile-gated auto-enable).
	inline constexpr bool kDefaultAutoEnableParallelCore2 = false;

	struct ParallelCore2AutoEnableInputs
	{
		bool autoOptIn = kDefaultAutoEnableParallelCore2;
		int optLevel = 0;
		bool isMachineSession = false;
		bool isReplayOrSpectate = false;
		bool gpRollbackDisabled = false;
		bool gpTestEnabled = false;
		bool skipDspDisabled = false;
		bool forceFullChecksum = false;
		bool fuzzVerify = false;
		unsigned int hardwareThreads = 0u;
		uint64_t titleId = 0ULL;
		uint32_t rpxHash = 0u;
	};

	inline constexpr bool EvaluateParallelCore2AutoEnable(const ParallelCore2AutoEnableInputs& in) noexcept
	{
		if (!in.autoOptIn)
			return false;
		if (in.optLevel <= 0)
			return false;
		if (in.isMachineSession || in.isReplayOrSpectate)
			return false;
		if (in.gpRollbackDisabled || in.gpTestEnabled || in.skipDspDisabled ||
		    in.forceFullChecksum || in.fuzzVerify)
			return false;
		if (in.hardwareThreads < 4u)
			return false;
		if (in.titleId != kSmash4UsaTitleId)
			return false;
		return in.rpxHash == kSmash4UsaBaseRpxHash || in.rpxHash == kSmash4UsaV304RpxHash;
	}

	inline constexpr bool EvaluateParallelCore2AudioThread(
		uint64_t titleId, uint32_t rpxHash, uint32_t entryPc, std::string_view threadName) noexcept
	{
		if (titleId != kSmash4UsaTitleId)
			return false;
		if (rpxHash == kSmash4UsaV304RpxHash && entryPc == 0x03699bdcu)
			return true;
		if (threadName == "nus::DeviceUpdateThread")
			return true;
		return false;
	}

	// Whether the active profile can safely auto-enable parallel Core 2 execution alongside
	// Cores 0+1 (gated OFF by default until determinism + mixed-mode soak passes).
	bool ShouldAutoEnableParallelCore2();

	// Whether a Core-2-exclusive guest thread is a verified audio-only worker eligible to run
	// on the parallel Core 2 host thread (keeps ResourceSystem, MultitaskEngine, render_parallel,
	// etc. deterministic on the main scheduler thread).
	bool IsParallelCore2AudioThread(uint32_t entryPc, const char* threadName);

	// Guest PCs to skip with a zero-overhead Poyo leaf hook while Rollback::IsResimulating() is true.
	std::span<const ResimSkipHookDesc> GetActiveResimSkipHooks();

	// Active optimization level (0 = off, 1 = exact visuals, 2 = aggressive ResimHide).
	int GetActiveOptLevel();

	// Apply optional Gecko-style RPX boot patches (e.g. --boot-to-css / --competitive-rules for Smash 4 v1.1.7).
	// Must be called after RPLLoader_Link() and before Poyo/recompiler compile guest code.
	void ApplyBootPatches();
	bool IsBootToCssApplied();
	bool IsCompetitiveRulesApplied();
}
