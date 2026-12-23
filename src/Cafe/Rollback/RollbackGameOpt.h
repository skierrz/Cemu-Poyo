#pragma once

#include <array>
#include <cstdint>
#include <span>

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
	inline constexpr ResimSkipHookDesc kSmash4UsaV304Level1Descs[] = {
		{ 0x03333a48u, false, "core0_scene_render",                 { 0x9421ffb0u, 0xbee1000cu, 0xdbc10030u, 0x13def4a0u } },
		{ 0x03333060u, false, "RenderManager::renderMainCore1",     { 0x7c2b0b78u, 0x9421fef0u, 0xbeabffd4u, 0x7c0802a6u } },
		{ 0x03302748u, false, "SceneManager::prepareRender1",       { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x7c7f1b78u } },
		{ 0x033027b4u, false, "SceneManager::prepareRender2",       { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x7c7f1b78u } },
		{ 0x0333100cu, false, "endRenderWait_gx2Flush",             { 0x7c0802a6u, 0x9421ffe0u, 0x93c10018u, 0x93e1001cu } },
		{ 0x037173ecu, false, "NU::CommandDrawModel::execute",      { 0x9421ffe0u, 0xbf410008u, 0x7c0802a6u, 0x7c7c1b78u } },
		{ 0x03717748u, false, "NU::CommandDrawCustomDraw::execute", { 0x9421ffe0u, 0x7c0802a6u, 0xbf61000cu, 0x7c7e1b78u } },
		{ 0x036decc4u, false, "NU3G::drawSubmitA",                  { 0x9421ffd0u, 0xbf410018u, 0x7c0802a6u, 0x7c7c1b78u } },
		{ 0x036df03cu, false, "NU3G::drawSubmitB",                  { 0x9421ffd0u, 0xbf41001cu, 0x7c0802a6u, 0x7c9f2378u } },
		{ 0x023a7fe0u, false, "MeleeScene::preUpdate1",             { 0x9421ffe0u, 0xbf61000cu, 0x7c0802a6u, 0x90010024u } },
		{ 0x02919e48u, false, "MeleeScene::preUpdate2_submitA",     { 0x7c0802a6u, 0x9421ffe8u, 0x93810008u, 0x93a1000cu } },
		{ 0x03023dc8u, false, "MeleeScene::preUpdate2_submitB",     { 0x7c0802a6u, 0x9421ffd0u, 0xdbe10020u, 0x13fffca0u } },
		{ 0x0287e96cu, false, "MeleeScene::preUpdate2_submitC",     { 0x9421ff80u, 0x93e1002cu, 0x7c0802a6u, 0xdb810040u } },
		{ 0x0309bef4u, false, "MeleeScene::preUpdate2_uiA",         { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x90010014u } },
		{ 0x0309bf60u, false, "MeleeScene::preUpdate2_uiB",         { 0x7c0802a6u, 0x90010004u, 0x9421fff8u, 0x81830000u } },
		{ 0x02fbd46cu, false, "BattleApp::preRenderUi",             { 0x7c0802a6u, 0x9421ffd8u, 0x93c10020u, 0x93a1001cu } },
		{ 0x02bf3c68u, false, "BattleObjectManager::updateVisuals", { 0x7c0802a6u, 0x9421fff0u, 0x93c10008u, 0x93e1000cu } },
		{ 0x02fca150u, false, "BattleApp::updateVisualList",        { 0x9421ffd0u, 0xbf210014u, 0x7c0802a6u, 0x90010034u } },
		{ 0x033fbe6cu, false, "BattleApp::runRenderCallbacks",      { 0x7c0802a6u, 0x9421fff0u, 0x93e1000cu, 0x7c7f1b78u } },
	};

	inline constexpr std::span<const ResimSkipHookDesc> GetSmash4UsaV304Level1Descs() noexcept
	{
		return kSmash4UsaV304Level1Descs;
	}

	// Resolve active game-specific resim optimization profile for the loaded title + RPX hash.
	// Controlled by CEMU_ROLLBACK_GAME_OPT (or CEMU_SMASH4_RESIM_OPT):
	//   0 = disabled (general rollback only)
	//   1 = exact visuals (default ON for verified profiles; 0-byte 1080p pixel diff + auto SKIP_DSP)
	//   2 = aggressive BrawlOnline ResimHide-style (also skips decorative VFX/cloth/UV-scroll prep during resim)
	void OnRollbackArmed();

	// Whether the active profile recommends skipping Core 2 AX/DSP work during resimulation.
	bool ShouldSkipDspOnResim();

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
