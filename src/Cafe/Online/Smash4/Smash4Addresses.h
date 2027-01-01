#pragma once

// Verified Super Smash Bros. for Wii U (USA Update v304 / v1.1.7, RPX hash 0xC80DD694)
// guest virtual addresses, 4-instruction big-endian signatures (sig4), CODE_CAVE scratch
// layouts, and canonical fighter/button constants.
//
// Isolating all version-specific addresses here keeps Smash4Online modules ready for
// future EUR / JPN version tables without touching game/UI logic.

#include <array>
#include <cstdint>

namespace Smash4Online::Addresses
{
	// Super Smash Bros. for Wii U (USA Update v304 / v1.1.7)
	constexpr uint64_t kSmash4UsaTitleId = 0x0005000010144F00ULL;
	constexpr uint32_t kSmash4UsaV304RpxHash = 0xC80DD694u;

	struct HookSpec
	{
		uint32_t va;
		std::array<uint32_t, 4> sig4;
		const char* name;
		bool required;
	};

	constexpr HookSpec kV304Hooks[] = {
		{ 0x033F3868u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }, "App::MainLoopSeam", true },
		{ 0x033F3AA8u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601043u }, "App::ShouldRunMidFrameCatchupUpdate", true },
		{ 0x033B9F18u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }, "SceneManager::replaceScene", true },
		{ 0x033BA034u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }, "SceneManager::pushScene", true },
		{ 0x033FD92Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "SceneRequest::setName", false },
		{ 0x02176C04u, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x38610008u }, "MeleeLocalSequenceScene::BuildMatchFromCSS", true },
		{ 0x02176C80u, { 0x9421FFE0u, 0x7C0802A6u, 0xBF410008u, 0x7C7C1B78u }, "MeleeLocalSequenceScene::Update", true },
		{ 0x02176FACu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "MeleeLocalSequenceScene::PushCSS", true },
		{ 0x0217721Cu, { 0x9421FF98u, 0xBF410050u, 0x7C0802A6u, 0x7C7E1B78u }, "MeleeLocalSequenceScene::LaunchMelee", true },
		{ 0x021773A8u, { 0x7C0802A6u, 0x9421FFE8u, 0xBFC10010u, 0x7C7F1B78u }, "MeleeLocalSequenceScene::State5_ReturnToCSS", true },
		{ 0x02177468u, { 0x9421FF50u, 0xBF410098u, 0x7C0802A6u, 0x900100B4u }, "MeleeLocalSequenceScene::EnterState", true },
		{ 0x02FF69A8u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x7C7E1B78u }, "BattleScene::OnSimStart", true },
		{ 0x02FBC450u, { 0x9421FFB0u, 0xBEA10024u, 0x7C0802A6u, 0x90010054u }, "MeleeScene::onEnterResult", false },
		{ 0x02FBC9F8u, { 0x9421FF38u, 0xBF0100A8u, 0x7C0802A6u, 0x900100CCu }, "MeleeScene::updateResult", true },
		{ 0x02FBD100u, { 0x7C0802A6u, 0x9421FFE0u, 0x93E1001Cu, 0x7C7F1B78u }, "MeleeScene::isResultFinished", true },
		{ 0x02FBD1E0u, { 0x7C0802A6u, 0x9421FFD8u, 0x93C10020u, 0x93810018u }, "MeleeScene::onExitResult", true },
		// Opt-In Room Results Screen (MeleeViewResultScene): native single-viewer init, single-local-controller advance & hide retail Save Replay
		{ 0x02181DCCu, { 0x9421FFE0u, 0xBF810010u, 0x7C0802A6u, 0x90010024u }, "MeleeViewResultScene::initControllers", false },
		{ 0x02181D68u, { 0x7C0802A6u, 0x90010004u, 0x7C691B78u, 0x9421FFF8u }, "MeleeViewResultScene::isPerPlayerReadyMode", false },
		{ 0x02186DD8u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x89830148u }, "MeleeViewResultScene::canSaveReplay", false },
		{ 0x02FC5A24u, { 0x9421FFA8u, 0xBF21003Cu, 0x7C0802A6u, 0x9001005Cu }, "MeleePause::UpdatePaused", true },
		{ 0x02FC5D54u, { 0x9421FFC0u, 0xBF210024u, 0x7C0802A6u, 0x7C7E1B78u }, "MeleePause::State_Unpaused", false },
		{ 0x02652EB8u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "PhotoSaveTask::Start", false },
		{ 0x02652904u, { 0x9421EA28u, 0xBEE115B4u, 0x7C0802A6u, 0x900115DCu }, "PhotoSaveTask::Run", false },
		{ 0x030B6B74u, { 0x1D64003Cu, 0x3900000Fu, 0x7CAA2B78u, 0x7D0903A6u }, "BattleMapper::SetSlotKeyConfig", true },
		// Layer C: Native Online UI & Runtime MSBT patching (non-fatal if modded out)
		{ 0x0337A100u, { 0x7C0802A6u, 0x9421FFE8u, 0xBF810008u, 0x7C7C1B78u }, "MessageManager::getTextByLabel", false },
		{ 0x036720BCu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "LMS_GetTextByLabel", false },
		{ 0x029ABBE8u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }, "MenuViewBase::onDecideSlot", false },
		{ 0x029ABC98u, { 0x9421FFD8u, 0xBF21000Cu, 0x7C0802A6u, 0x7C7E1B78u }, "MenuViewBase::registerButton", false },
		// Layer C: NetworkManager NEX bypass (unlocks native Online menus without Nintendo NEX)
		{ 0x029EE0A0u, { 0x3D80102Fu, 0x818C79E0u, 0x880C0001u, 0x2C000000u }, "NetworkManager::isOnline", false },
		{ 0x029EE2A4u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "NetworkManager::getConnectionState", false },
		{ 0x029EB78Cu, { 0x3D801034u, 0x818C08F4u, 0x886C0000u, 0x4E800020u }, "NetworkManager::isNexConnected", false },
		{ 0x029EE0E8u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "NetworkManager::startNexLogin", false },
		{ 0x029ED8A8u, { 0x3D830001u, 0x800C3794u, 0x68000001u, 0x7C000034u }, "NetworkManager::isConnectedReady", false },
		{ 0x029EE23Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x39600001u }, "NetworkManager::getAuthStatus", false },
		// Milestone 3: StageSelectScene & WifiViewFriendListScene hooks
		{ 0x0223FE40u, { 0x7C0802A6u, 0x9421FFE0u, 0xBF810010u, 0x7C7F1B79u }, "StageSelectScene::ctor", false },
		{ 0x0231811Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B79u }, "WifiViewFriendListScene::ctor", false },
		// Layer C: Disable unsupported Nintendo Online features & buttons cleanly in-app
		{ 0x0293B030u, { 0x9421FFD0u, 0xBF61001Cu, 0x7C0802A6u, 0x7CBE2B78u }, "MenuLayout::isButtonEnabled", false },
		{ 0x02946220u, { 0x80C30000u, 0x38600001u, 0x2C060000u, 0x4D820020u }, "MenuLayout::isButtonUnlocked", false },
		{ 0x029ABDF0u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }, "MenuViewBase::update", false },
		{ 0x029ABF58u, { 0x9421FFE0u, 0xBFA10014u, 0x7C0802A6u, 0x7C7E1B78u }, "MenuViewBase::setActive", false },
		{ 0x029AD320u, { 0x9421FFE8u, 0xBFA1000Cu, 0x7C0802A6u, 0x9001001Cu }, "MenuButtonSequenceScene::update", false },
		{ 0x029ABC68u, { 0x81430144u, 0x554C103Au, 0x7D636214u, 0x7D835214u }, "MenuViewBase::addButtonEntry", false },
		{ 0x0309A060u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C9F2378u }, "LayoutCtrl::getRootHandle", false },
		{ 0x03268A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }, "LumenMC::dtor", false },
		// Online Training / Waiting Room (PracticeScene) while queuing for Unranked/Ranked
		{ 0x02FDC244u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "PracticeSceneCtrl::updateMatchState", false },
		{ 0x033B9DD4u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }, "SceneManager::replaceSceneIfNamed", false },
		{ 0x033BA394u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "SceneManager::resetAndReplaceScene", false },
		{ 0x030CB384u, { 0x39800000u, 0x91830008u, 0x99830010u, 0x9183000Cu }, "StateQueue::clear", false },
		{ 0x030CB3D0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "StateQueue::push", false },
		{ 0x029ACE04u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x90010014u }, "MenuButtonSequenceScene::openView", false },
		{ 0x029ACEA4u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }, "MenuButtonSequenceScene::switchView", false },
		{ 0x02028920u, { 0x7C0802A6u, 0x9421FF58u, 0x93E100A4u, 0x93A1009Cu }, "BootSequenceScene::enterState", false },
		{ 0x02C881D4u, { 0x9421FF40u, 0xBF2100A4u, 0x7C0802A6u, 0x7C7F1B78u }, "MenuSequenceScene::executeTransition", false },
		{ 0x0301C8F4u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }, "OnlineFeature::isShareEnabled", false },
		{ 0x0301C96Cu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "OnlineFeature::isTourneyEnabled", false },
		{ 0x0301CA00u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x3D601049u }, "OnlineFeature::isEventsEnabled", false },
		// Layer C: Native Online CSS integration (rewrite CharacterSelectNormalScene::onSetupLayout + native buttons/exits)
		{ 0x020469A0u, { 0x9421FFC8u, 0xBF410020u, 0x7C0802A6u, 0x7C7F1B78u }, "CharacterSelectNormalScene::onSetupLayout", false },
		{ 0x0204772Cu, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93E1001Cu }, "CSS::createBtn02_DisplayOnly", false },
		{ 0x02047C54u, { 0x7C0802A6u, 0x9421FFE0u, 0x93E1001Cu, 0x7C7F1B78u }, "CSS::createBtn03_DisplayOnly", false },
		{ 0x02048330u, { 0x7C0802A6u, 0x9421FFC8u, 0x93C10030u, 0x7C7E1B78u }, "CSS::createBtn08_DisplayOnly", false },
		{ 0x02049DF0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "CSS::btn03_onClickRules", false },
		{ 0x028AD898u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }, "CSS::btn02_onClick", false },
		{ 0x028AB1B8u, { 0x7C0802A6u, 0x90010004u, 0x9421FFB0u, 0x3D801049u }, "CSS::btn08_onClick", false },
		{ 0x02051650u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "CSS::exitToStageSelectA", false },
		{ 0x020523B8u, { 0x9421F518u, 0x7C0802A6u, 0xBF610AD4u, 0x7C7B1B78u }, "CSS::exitToStageSelectB", false },
		{ 0x02050D74u, { 0x9421FDB8u, 0xBF610234u, 0x7C0802A6u, 0x9001024Cu }, "CharacterSelectBaseScene::finalize", false },
		{ 0x020532A4u, { 0x9421FFD8u, 0xBF410010u, 0x7C0802A6u, 0x7C7F1B78u }, "CharacterSelectBaseScene::update", false },
		{ 0x02051A58u, { 0x7C0802A6u, 0x9421FFB8u, 0x93C10040u, 0x93A1003Cu }, "CSS::onReadyBannerPressed", false },
		{ 0x0290CD88u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }, "CSS::isReadyToFight", false },
		{ 0x02049BC0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "CSS::setReadyBanner", false },
		{ 0x028954F4u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7B1B78u }, "Lumen::SetTextUtf16", false },
		// Layer C Phase 2: Native 4-Panel Room CSS panel clicks, per-slot nametags & team colors
		{ 0x028BB95Cu, { 0x9421FF48u, 0xBEE10094u, 0x7C0802A6u, 0x7C7F1B78u }, "CSS::panelName_onClick", false },
		{ 0x028BCD28u, { 0x7C0802A6u, 0x9421FF68u, 0x93E10094u, 0x7C7F1B78u }, "CSS::teamFlag_onClick", false },
		{ 0x028B191Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFC8u, 0x88630018u }, "CSS::face2Collide_onClick", false },
		{ 0x028B8A08u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "CSS::panelWidget_dispatchClick", false },
		{ 0x0290BB6Cu, { 0x9421FF78u, 0xBF21006Cu, 0x7C0802A6u, 0x7C7B1B78u }, "CSS::registerSlotNametag", false },
		{ 0x028BB4E4u, { 0x9421FF50u, 0xBF61009Cu, 0x7C0802A6u, 0x7CBE2B78u }, "CSS::panelName_refresh", false },
		{ 0x0309A41Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }, "Lumen::SetTextByLabel", false },
		{ 0x028BCE7Cu, { 0x9421FF88u, 0xBF610064u, 0x7C0802A6u, 0x7C7E1B78u }, "CSS::teamFlag_update", false },
		{ 0x028B8E98u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }, "CSS::panelFrame_updateTeam", false },
		{ 0x028B8C64u, { 0x9421FF28u, 0xBF2100BCu, 0x7C0802A6u, 0x7C9F2378u }, "CSS::panelFrame_buildLabel", false },
		// Layer C Phase 3: Native StageSelectScene stage striking & counterpicking hooks
		{ 0x02176FF0u, { 0x9421FF88u, 0x7C0802A6u, 0xBF410060u, 0x9001007Cu }, "MeleeLocalSequenceScene::EnterState2_StageSelect", false },
		// Layer A/C Phase 4: MatchResult winner finalization, BattleController end & LRAS/abort hooks
		{ 0x02FD5158u, { 0x7C0802A6u, 0x9421FFE8u, 0x93A1000Cu, 0x93C10010u }, "MatchResult::FinalizeWinner", false },
		{ 0x02FD6420u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }, "BattleController::OnMatchEnd", false },
		{ 0x02FD53ACu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "BattleController::CheckMatchEnd", false },
		{ 0x02FD77ECu, { 0x9421FFE0u, 0x7C0802A6u, 0xBF61000Cu, 0x90010024u }, "BattleController::State_MatchEndBanner", false },
		{ 0x02FD7A34u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "BattleController::State_MatchEndWait", false },
		{ 0x02FC6300u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "MeleePause::State_LrasDone", false },
		{ 0x02FC6374u, { 0x7C0802A6u, 0x9421FFC0u, 0x93C10038u, 0x7C7E1B78u }, "BattleController::State_CheckLRAS", false },
		{ 0x02FC577Cu, { 0x8803018Cu, 0x2C000000u, 0x4182000Cu, 0x38600000u }, "BattleController::GetQuitState", false },
		{ 0x0301B858u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x9001001Cu }, "ShouldEnterStageSelectScene", false },
		{ 0x022421F4u, { 0x9421FDD0u, 0xBE4101F8u, 0x7C0802A6u, 0x90010234u }, "StageSelectSceneBase::v11_Init", false },
		{ 0x0224456Cu, { 0x7C0802A6u, 0x9421FFE0u, 0xBF810010u, 0x90010024u }, "StageSelectSceneBase::v15_Finalize", false },
		{ 0x02246218u, { 0x9421FFE0u, 0xBF810010u, 0x7C0802A6u, 0x7C7F1B78u }, "StageSelectScene::update", false },
		{ 0x02245B18u, { 0x9421FF30u, 0xBE210084u, 0xDBE100C0u, 0x13FFFCA0u }, "StageSelectScene::decideStage", false },
		{ 0x02245840u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7CBF2B78u }, "StageSelectScene::canSelectStage", false },
		{ 0x02244A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "StageSelectScene::onCancel", false },
		{ 0x02244CE0u, { 0x9421FD78u, 0xBFA1027Cu, 0x7C0802A6u, 0x7C7F1B78u }, "StageSelectScene::checkBackOrRules", false },
		{ 0x022455B0u, { 0x9421FFB8u, 0x7C0802A6u, 0xBFA1003Cu, 0x7C7F1B78u }, "StageSelectScene::ChangePage", false },
		{ 0x030197FCu, { 0x9421FEF8u, 0xBDC100C0u, 0x7C0802A6u, 0x7C7C1B78u }, "StageRandom::PickRandomStage", false },
		{ 0x030A9354u, { 0x280400C7u, 0x81430000u, 0x3920FFFFu, 0x40810040u }, "StageParamMgr::getMaxPlayers", false },
		{ 0x02895AB4u, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFF98u }, "LumenSetTextUtf16_BySlot", false },
		{ 0x02896360u, { 0x8063003Cu, 0x2C030000u, 0x4D820020u, 0x4BFFFFACu }, "LumenSetTextByLabel_BySlot", false },
		{ 0x031272B4u, { 0x80630000u, 0x4BFFFD84u, 0x9421FF70u, 0x7C0802A6u }, "UiSfxPlay", false },
		{ 0x033EFD88u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }, "UiSfxHandleRelease", false },
		{ 0x0298D068u, { 0x9421FCE8u, 0xBDC102D0u, 0x7D1C4378u, 0x7CFB3B78u }, "StageIconGrid::setupIcons", false },
		{ 0x032691DCu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C9F2378u }, "LumenMC::getChild", false },
		{ 0x03269AD0u, { 0x7C0802A6u, 0x9421FFE8u, 0x93810008u, 0x7C9C2378u }, "LumenMC::setLabel", false },
		{ 0x03269C80u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "LumenMC::gotoAndStop", false },
		{ 0x03268A44u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }, "LumenMC::releaseHandle", false },
		{ 0x03400188u, { 0x80030040u, 0x540C103Au, 0x7C8C192Eu, 0x4BFFFFE8u }, "StateStack::replaceTop", false },
		// Wave 1 Milestone 2: Native Room CSS portraits, nameplates, cursor remapping & CPU dial hiding
		{ 0x0290ADA4u, { 0x9421F5F0u, 0x7C0802A6u, 0xBF0109F0u, 0x7C7E1B79u }, "CSS::commitSlotEntry", false },
		{ 0x0290953Cu, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }, "CSS::cursorIdxToSlot", false },
		{ 0x029098C4u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }, "CSS::cursorIdxToSlot2", false },
		{ 0x02909BB4u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7F1B78u }, "CSS::slotToCursorIdx", false },
		{ 0x02909C30u, { 0x9421F928u, 0x7C0802A6u, 0xBF4106C0u, 0x7C9E2378u }, "CSS::isCostumeOccupied", false },
		{ 0x0290A05Cu, { 0x9421FFC0u, 0xBF010020u, 0x7C0802A6u, 0x7C7A1B78u }, "CSS::dedupSlotCostume", false },
		// Native Smash 4 Rules, Stage Switch & Item Switch (RuleSequenceScene)
		{ 0x021F70C8u, { 0x7C0802A6u, 0x9421FF58u, 0x93810098u, 0x93A1009Cu }, "RuleViewRuleScene::onSetupLayout", false },
		{ 0x021F4A14u, { 0x28050001u, 0x41800010u, 0x41820098u, 0x38600000u }, "RuleViewRuleScene::isRowEditable", false },
		{ 0x021F7728u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7F1B78u }, "RuleViewRuleScene::save_rules", false },
		{ 0x021FA928u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "RuleViewRuleScene::exit_scene", false },
		{ 0x021F48FCu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x38A00002u }, "RuleViewRuleScene::reset_defaults", false },
		{ 0x021F8348u, { 0x9421FF98u, 0xBF610034u, 0x7C0802A6u, 0xDBC10048u }, "RuleViewRuleScene::edit_mode", false },
		{ 0x021F879Cu, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7E1B78u }, "RuleViewRuleScene::edit_time_or_stock", false },
		{ 0x021F88A8u, { 0x9421FFA0u, 0xBF410028u, 0x7C0802A6u, 0xDBE10050u }, "RuleViewRuleScene::edit_bool_toggle", false },
		{ 0x021F8B8Cu, { 0x7C0802A6u, 0x9421FFA0u, 0xDBC10040u, 0x13DEF4A0u }, "RuleViewRuleScene::edit_custom_fighters", false },
		{ 0x021F8F10u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }, "RuleViewRuleScene::edit_damage_ratio", false },
		{ 0x021F8FD8u, { 0x7C0802A6u, 0x9421FF60u, 0xDBE10090u, 0x13FFFCA0u }, "RuleViewRuleScene::edit_stage_choice", false },
		{ 0x021F9990u, { 0x7C0802A6u, 0x9421FFB0u, 0xDBE10040u, 0x13FFFCA0u }, "RuleViewRuleScene::edit_sd_penalty", false },
		{ 0x021FF994u, { 0x9421FF48u, 0x7C0802A6u, 0xBFA100ACu, 0x900100BCu }, "RuleViewStageSwitchScene::onSetupLayout", false },
		{ 0x022005D4u, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }, "RuleViewStageSwitchScene::toggle_stage", false },
		{ 0x021FFE8Cu, { 0x9421FFB0u, 0xBE010010u, 0x7C0802A6u, 0x7C771B78u }, "RuleViewStageSwitchScene::save_mask", false },
		{ 0x021FFDB4u, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7F1B78u }, "RuleViewStageSwitchScene::onExit", false },
		{ 0x021F2944u, { 0x9421FEB0u, 0xBEC10128u, 0x7C0802A6u, 0x90010154u }, "RuleViewItemSwitchScene::onSetupLayout", false },
		{ 0x021F35CCu, { 0x9421FFA8u, 0x7C0802A6u, 0xBFC10050u, 0x7C7E1B78u }, "RuleViewItemSwitchScene::toggle_item", false },
		{ 0x021F2828u, { 0x9421FEB0u, 0x7C0802A6u, 0xBFA10144u, 0x7C9E2378u }, "RuleViewItemSwitchScene::change_freq", false },
		{ 0x021F2F74u, { 0x9421FFD0u, 0xBF210014u, 0x7C0802A6u, 0x7C7B1B78u }, "RuleViewItemSwitchScene::save_mask_or_freq", false },
		{ 0x021F2E8Cu, { 0x9421FFE8u, 0xBF810008u, 0x7C0802A6u, 0x7C7C1B78u }, "RuleViewItemSwitchScene::onExit", false },
		// Native PopupManager (ui/lumen/popup2)
		{ 0x0287EEB4u, { 0x7C0802A6u, 0x9421FFE8u, 0xBFA1000Cu, 0x7C7F1B79u }, "PopupParam::ctor", false },
		{ 0x028808DCu, { 0x9421FE78u, 0xBDE10134u, 0xDBE10178u, 0x13FFFCA0u }, "PopupManager::open", false },
		{ 0x02882200u, { 0x39800001u, 0x91830AE0u, 0x4E800020u, 0x80630AD8u }, "PopupManager::show", false },
		{ 0x0288220Cu, { 0x80630AD8u, 0x4E800020u, 0x80630AD4u, 0x4E800020u }, "PopupManager::getResult", false },
		{ 0x0288221Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x7C6A1B78u }, "PopupManager::close", false },
		{ 0x02882340u, { 0x81630AE0u, 0x396BFFFEu, 0x280B0001u, 0x39800001u }, "PopupManager::isBusy", false },
		{ 0x033FE694u, { 0x2C030000u, 0x4D820020u, 0x548007FFu, 0x4D820020u }, "FixedStr::dtor", false },
		// Native CSS Lumen polish (btn_08 wrench, panel nothing/ctr, panel win counter)
		{ 0x028AB270u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "Btn08CustomWidget::refresh", false },
		{ 0x028BAF80u, { 0x9421FFD8u, 0x7C0802A6u, 0xBF610014u, 0x7C7E1B79u }, "PanelWidget2_nothing_ctr::ctor", false },
		{ 0x028BC764u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x7C7F1B78u }, "PanelWidget2_nothing::setVisible", false },
		{ 0x028BC824u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x7C7E1B78u }, "PanelWidget2_ctr::refresh", false },
		{ 0x028B83F8u, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93E1001Cu }, "PanelWidget6_win::ctor", false },
		{ 0x028B8508u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93A1000Cu }, "PanelWidget6_win::refresh", false },
		{ 0x028B7430u, { 0x9421FE60u, 0xBEE1017Cu, 0x7C0802A6u, 0x7C7E1B78u }, "CSS::panelNametag_refresh", false },
		{ 0x028961FCu, { 0x9421F7E0u, 0xBF61080Cu, 0x7C0802A6u, 0x7C7E1B78u }, "LumenSetTextByLabelFmt_BySlot", false },
		{ 0x028B204Cu, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }, "CSS::cpuDial_refresh", false },
		{ 0x028B20E4u, { 0x9421FFF0u, 0x7C0802A6u, 0xBFC10008u, 0x7C9F2378u }, "CSS::cpuDial_hitTest", false },
		{ 0x028B0380u, { 0x7C0802A6u, 0x9421FFE0u, 0x93E1001Cu, 0x7C9F2378u }, "CharaFace::OnEvent", false },
		{ 0x028B0560u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }, "CharaFace::OnHover", false },
		{ 0x032671CCu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x93C10008u }, "LumenMC::copyHandle", false },
		{ 0x03268704u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "LumenMC::setVisible", false },
		{ 0x0326C554u, { 0x7C0802A6u, 0x9421FFF0u, 0x7C6C1B78u, 0x93E1000Cu }, "Lumen::getRootRawHandle", false },
		{ 0x03268834u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x93C10010u }, "LumenMC::wrapRootHandle", false },
		{ 0x03268B30u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "Lumen::releaseRawRootHandle", false },
		{ 0x0309F114u, { 0x7C0802A6u, 0x9421FF78u, 0xBFA1007Cu, 0x7C7F1B78u }, "LumenMC::getChildByPath", false },
		{ 0x0309A0B4u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93E10014u }, "LayoutWrapper::getMovieClip", false },
		{ 0x0309A854u, { 0x7C0802A6u, 0x9421FBF0u, 0x93C10408u, 0x93E1040Cu }, "LayoutNode::setTextUtf8", false },
		{ 0x0204C188u, { 0x9421FEE0u, 0xBE2100E4u, 0x7C0802A6u, 0x7CD93378u }, "CSS::selectFighterAndDropCoin", false },
		{ 0x0204CB30u, { 0x7C0802A6u, 0x9421FFD8u, 0x93810018u, 0x7C7C1B78u }, "CharacterSelectSceneBase::onMiiSelected", false },
		{ 0x0204CC08u, { 0x9421FF50u, 0x7C0802A6u, 0xBF410098u, 0x7C9E2378u }, "CSS::onClickFighterIcon", false },
		{ 0x0204CD6Cu, { 0x7C0802A6u, 0x9421FF90u, 0x93C10068u, 0x93E1006Cu }, "CSS::unselectFighter", false },
		{ 0x0204F688u, { 0x7C0802A6u, 0x9421FFE0u, 0x93C10018u, 0x93A10014u }, "CSS::teleportCursorToFighter", false },
		{ 0x0289EF8Cu, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C9E2378u }, "CursorManager::tryJoinPad", false },
		{ 0x0289EC94u, { 0x9421FD50u, 0xBEC10288u, 0x7C0802A6u, 0x7C9E2378u }, "CursorManager::activateCursor", false },
		{ 0x0289F178u, { 0x9421FD58u, 0xBF010288u, 0x7C0802A6u, 0x7C7B1B78u }, "CursorManager::deactivateCursor", false },
		{ 0x028A2CD0u, { 0x81840000u, 0x80040004u, 0x91830010u, 0x90030014u }, "CssCoin::setPos", false },
		{ 0x028A33A8u, { 0xD0230034u, 0x39800001u, 0x99830024u, 0x81650004u }, "CssCoin::moveToward", false },
		{ 0x028A3524u, { 0x9421FFE0u, 0xBF61000Cu, 0x7C0802A6u, 0x7C7C1B78u }, "CssCoin::setFighterId", false },
		{ 0x028C0B44u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }, "PanelMgr::getFighterIconPos", false },
		{ 0x028C0BB0u, { 0x7C0802A6u, 0x9421FFE8u, 0x93E10014u, 0x9001001Cu }, "PanelMgr::getFighterIconSize", false },
		{ 0x028C0C1Cu, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x4BFFEC51u }, "PanelMgr::hasFighterIcon", false },
		{ 0x0299EAECu, { 0x7C0802A6u, 0x9421FF90u, 0x93E1006Cu, 0x7C7F1B78u }, "MenuCtrl::decideSelectedButton", false },
		{ 0x03372158u, { 0x89830000u, 0x2C0C0000u, 0x41820020u, 0x2804001Au }, "PadManager::getPad", false },
		// MeleeScene intro/battle abort deferral & MenuCommonMgr full-mode invariant restoration
		{ 0x02FB11F4u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "MeleeScene::State_IntroWait", false },
		{ 0x02FB1304u, { 0x9421F510u, 0xBF010AD0u, 0x7C0802A6u, 0x90010AF4u }, "MeleeScene::State_Battle", false },
		{ 0x0309BC84u, { 0x9421FFE8u, 0x7C0802A6u, 0xBF810008u, 0x7C7E1B78u }, "MenuCommonMgr::SwitchMode", false },
		{ 0x0309BFACu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x90010014u }, "MenuCommonMgr::LoadSync", false },
		// SoundMgr menu BGM restoration after MeleeScene SceneReplace bypassing State5_ReturnToCSS (#321)
		{ 0x0311BC18u, { 0x80630000u, 0x4BFFFFF4u, 0x81830000u, 0x886C02F4u }, "SoundMgr::SetMenuBgmFlag", false },
		{ 0x0311A6E8u, { 0x80630000u, 0x4BFFF080u, 0x38000009u, 0x3D601016u }, "SoundMgr::PlayBgmGroup", false },
		// Retail Online/Replay DLC stage BGM allow flag (0x0311BD44 -> *(0x102F7050)+0x34C)
		// & read-only AOC fighter/stage ownership queries (0x0301BA44 / 0x0301BA8C)
		{ 0x0311BD44u, { 0x81830000u, 0x988C034Cu, 0x4E800020u, 0x39800000u }, "SoundMgr::SetOnlineAllowDlcBgm", false },
		{ 0x0301BA44u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7E1B78u }, "Unlock::IsFighterAvailable", false },
		{ 0x0301BA8Cu, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x7C7E1B78u }, "Unlock::IsStageAvailable", false },
		// Deterministic stage-load Master PRNG synchronization (Town & City / Smashville + all stages)
		{ 0x03164A38u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "StageManager::onLoadComplete", false },
		{ 0x03165510u, { 0x7C0802A6u, 0x9421FFE0u, 0xDBE10010u, 0x13FFFCA0u }, "StageManager::initPostLoad", false },
		{ 0x025CCF84u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "XVillage::onLoadComplete", false },
		{ 0x02CDC594u, { 0x7C0802A6u, 0x9421FFE0u, 0xDBE10010u, 0x13FFFCA0u }, "Village2::onLoadComplete", false },
		{ 0x023E51D0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "XVillageEnd::onLoadComplete", false },
		{ 0x023DDBC0u, { 0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu }, "Village2End::onLoadComplete", false },
		// Deterministic BattleLoader State5 / State7 / Stage::vt+0x74 PRNG sealing across async worker load skew
		// (seals ItemManager::init 0x030549C8 and Stage::vt+0x74 across all stages including Pupupuland64 Normal & Omega)
		{ 0x02863804u, { 0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x8183037Cu }, "BattleLoader::State5", false },
		{ 0x02863834u, { 0x9421FEA0u, 0xBE410108u, 0xDBC10140u, 0xDBE10150u }, "BattleLoader::State7", false },
		{ 0x028648D8u, { 0x80FE0000u, 0x80670000u, 0x8103111Cu, 0x81280074u }, "BattleLoader::State7_PreStageInit", false },
		// Deterministic StgMarioMaker theme & terrain seed setup before StageLoader (0x03161AD4) reads BattleInfo+0x1904..0x190F
		{ 0x03010DC4u, { 0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u }, "MarioMaker::RollThemeAndSeed", false },
		// Online SaveData firewall: suppress CD/Custom/Trophy reward drops in Offline VS online/replay matches (retail Online mode parity)
		{ 0x03055D10u, { 0x80030094u, 0x28000002u, 0x4182000Cu, 0x28000004u }, "ItemManager::CanDropReward", true },
		// Deterministic post-MiiHudBust BattleScene synchronization (state 0x6A after state 0x69 Core-1 bust poll)
		{ 0x02FF27A4u, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "BattleScene::State6A_PostMiiHudBust", false },
		// Online-only native Team-Ditto brightened overlay (sub_color) activation & live table bounds clamp
		{ 0x02FF5F80u, { 0x9421FFD0u, 0xBEE1000Cu, 0x7C0802A6u, 0x90010034u }, "BattleApp::ComputeDuplicateCostumeSubColors", false },
		{ 0x02FF141Cu, { 0x9421FF38u, 0xBDC10060u, 0xDBC100A8u, 0xDBE100B8u }, "BattleScene::spawnFightersFromMatchPlayerSetup", false },
		// BattleResourceManager async MultitaskEngine drain before teardown (#586)
		{ 0x030C2958u, { 0x7C0802A6u, 0x9421FFE8u, 0x93C10010u, 0x93A1000Cu }, "BattleResourceManager::DestroyAllSlots", false },
		{ 0x033FCBBCu, { 0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u }, "OSSleepMsWrapper", false },
	};

	// Verified USA v304 guest RAM addresses & function VAs
	constexpr uint32_t kVaSceneManagerReplaceScene = 0x033B9F18u;
	constexpr uint32_t kVaSceneManagerReplaceIfNamed = 0x033B9DD4u;
	constexpr uint32_t kVaSceneManagerPushScene = 0x033BA034u;
	constexpr uint32_t kVaSceneManagerPopScene = 0x033BA150u;
	constexpr uint32_t kVaSceneManagerResetAndReplaceScene = 0x033BA394u;
	// Verified USA v304 SceneManager transition-in-flight fields (0x033B91D8 / 0x033B9BF8..0x033B9C48)
	constexpr uint32_t kSceneManagerPendingReqCountOff = 0x28u;
	constexpr uint32_t kSceneManagerEnterDelayOff = 0x124u;
	constexpr uint32_t kSceneManagerExitDelayOff = 0x128u;
	constexpr uint32_t kSceneManagerTransitionOpOff = 0x12Cu;
	constexpr uint32_t kSceneManagerReplacePendingOff = 0x159u;
	constexpr uint32_t kSceneManagerPopPendingOff = 0x15Au;
	constexpr uint32_t kSceneManagerResetReplacePendingOff = 0x15Bu;
	// Verified USA v304 BattleResourceManager (*[0x102F9028]) & embedded MultitaskEngine (+0x80)
	// (0x030C283C..0x030C29D4, 0x033FC540..0x033FC9A8, 0x033FCBBC)
	constexpr uint32_t kVaBattleResourceMgrPtr = 0x102F9028u;
	constexpr uint32_t kBattleResourceMgrMultitaskOff = 0x80u;
	constexpr uint32_t kMultitaskQueuedCountOff = 0x00u;
	constexpr uint32_t kMultitaskRunningCountOff = 0x4Cu;
	constexpr uint32_t kMultitaskCurrentTaskOff = 0x50u;
	constexpr uint32_t kVaBattleResourceMgrDestroyAllSlots = 0x030C2958u;
	constexpr uint32_t kVaOsSleepMsWrapper = 0x033FCBBCu;
	constexpr uint32_t kBattleResMultitaskDrainMaxTicks = 200u;
	constexpr uint32_t kVaSceneRequestSetName = 0x033FD92Cu;
	constexpr uint32_t kVaStateQueueClear = 0x030CB384u;
	constexpr uint32_t kVaStateQueuePush = 0x030CB3D0u;
	constexpr uint32_t kVaPracticeSceneUpdateMatchState = 0x02FDC244u;
	constexpr uint32_t kVaPracticeSceneName = 0x10020F70u;
	constexpr uint32_t kVaSystemIngameCallSceneName = 0x10020F80u;
	constexpr uint32_t kVaStageInit1 = 0x03014638u;
	constexpr uint32_t kVaStageInitCore = 0x03014700u;
	constexpr uint32_t kVaStageInit2 = 0x03014E28u;
	constexpr uint32_t kVaStageSetPractice = 0x03014D3Cu;
	constexpr uint32_t kVaStageInit3 = 0x03020B80u;
	constexpr uint32_t kAddrStageSetup = 0x1047277Cu; // BattleInfo (0x10470F6C) + 0x1810: internal stage ID (0x00=BattleField_f, 0x01=End_f, 0x62=OnlineTraining_f)
	constexpr uint32_t kInternalStageIdFinalDestination = 0x01u;
	constexpr uint32_t kInternalStageIdOnlineTraining = 0x62u;
	constexpr uint32_t kVaFadeManagerFadeInFast = 0x03023ACCu;      // FadeIn(color=0 black, speedIdx=2 = 0.1s/6f, 84 retail callers)
	constexpr uint32_t kVaFadeManagerFadeOutFast = 0x03023B18u;     // FadeOut(color=0 black, speedIdx=2 = 0.1s/6f, 123 retail callers)
	constexpr uint32_t kVaFadeManagerFinishImmediate = 0x03023BD0u; // isFinished=1, alpha=(state==0?0:1), ResetCapture
	constexpr uint32_t kVaFadeManagerFadeImmediate = 0x03023C08u;   // FadeImmediate(mgr, state): Start(state, black) + FinishImmediate (29 retail callers)
	constexpr uint32_t kVaHomeButtonMgrPtr = 0x102F706Cu;
	constexpr uint32_t kVaHomeButtonSetLock = 0x0287EBF8u;
	constexpr uint32_t kVaCssGlobalHandicapIdx = 0x103393F0u;
	constexpr uint32_t kVaMatchFrameCounter = 0x10470D14u;
	constexpr uint32_t kVaFighterForceWaitFromEntry = 0x02E47F70u;
	constexpr uint32_t kVaFighterEnableControls = 0x02E48080u;
	constexpr uint32_t kVaFighterSetActive = 0x02E49F94u;
	constexpr uint32_t kVaMenuTearDown = 0x02C88190u;
	constexpr uint32_t kVaMenuButtonSwitchView = 0x029ACEA4u;
	constexpr uint32_t kVaMenuHeaderFooterDestroy = 0x029969FCu;
	constexpr uint32_t kVaMenuWallpaperDestroy = 0x029A5400u;
	constexpr uint32_t kVaMenuSequenceSceneName = 0x10004590u;
	constexpr uint32_t kVaMenuButtonSeqSceneName = 0x100CCAE0u; // Child sub-scene of MenuSequenceScene - NEVER pass to SceneReplace!
	constexpr uint32_t kVaMeleeLocalSeqSceneName = 0x100CCB20u;
	constexpr uint32_t kVaStageSelectSceneName = 0x10020CB0u;
	constexpr uint32_t kVaStageSelectChangePage = 0x022455B0u;
	constexpr uint32_t kVaStageRandomPickStage = 0x030197FCu;
	constexpr uint32_t kVaMenuCommonMgrPtr = 0x102F900Cu;
	constexpr uint32_t kVaMenuCommonSwitchMode = 0x0309BC84u;
	constexpr uint32_t kVaMenuCommonLoadSync = 0x0309BFACu;
	constexpr uint32_t kVaSoundMgrPtr = 0x102F7050u;
	constexpr uint32_t kVaSoundMgrSetMenuBgmFlag = 0x0311BC18u;
	constexpr uint32_t kVaSoundMgrPlayBgmGroup = 0x0311A6E8u;
	constexpr uint32_t kVaSoundMgrSetOnlineAllowDlcBgm = 0x0311BD44u;
	constexpr uint32_t kSoundMgrOnlineAllowDlcBgmOff = 0x34Cu;
	constexpr uint32_t kVaSoundSeMgrPtr = 0x102F7288u;
	constexpr uint32_t kVaSoundSeMgrStopAllBanks = 0x031277D8u; // (SoundSeMgr*) -> stops all 41 loaded SE banks (nusc::BankHandle::Stop 0x03672D0C, fadeMs=0)
	constexpr uint32_t kVaSoundSeMgrUnpauseAll = 0x03127034u;   // (SoundSeMgr*) -> unpauses SE (0x03126FE0 -> *(inner+0x2BC)=0), mirrors State 0x70 (0x02FF5EF0)
	constexpr uint32_t kSoundSeMgrPausedFlagOff = 0x2BCu;
	constexpr uint32_t kVaCssBaseIsFirstEntry = 0x0204EAECu;    // (cssThis) -> SceneCtrl::getArg(0) in {0, 1, 6}; 0 on match return (3) or SSS return (4)
	constexpr uint32_t kVaDlcParamMgrGlobalPtr = 0x102F7168u;
	constexpr uint32_t kVaUnlockMgrGlobalPtr = 0x1034069Cu;
	constexpr uint32_t kVaUnlockIsFighterAvailable = 0x0301BA44u;
	constexpr uint32_t kVaUnlockIsStageAvailable = 0x0301BA8Cu;
	constexpr uint32_t kVaMenuBgmName = 0x10020CE8u; // "Menu" in .rodata (State5_ReturnToCSS 0x02177438)
	constexpr uint32_t kVaMeleeSceneIntroWait = 0x02FB11F4u;
	constexpr uint32_t kVaMeleeSceneStateBattle = 0x02FB1304u;
	constexpr uint32_t kVaBattleCtrlMatchEndBanner = 0x02FD77ECu;
	constexpr uint32_t kVaStageManagerOnLoadComplete = 0x03164A38u;
	constexpr uint32_t kVaStageManagerInitPostLoad = 0x03165510u;
	constexpr uint32_t kVaStageManagerUpdateMainStage = 0x03164B80u;
	constexpr uint32_t kVaXVillageOnLoadComplete = 0x025CCF84u;
	constexpr uint32_t kVaVillage2OnLoadComplete = 0x02CDC594u;
	constexpr uint32_t kVaXVillageEndOnLoadComplete = 0x023E51D0u;
	constexpr uint32_t kVaVillage2EndOnLoadComplete = 0x023DDBC0u;
	constexpr std::array<uint32_t, 4> kSig4XVillageOnLoadComplete = {
		0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu
	};
	constexpr std::array<uint32_t, 4> kSig4Village2OnLoadComplete = {
		0x7C0802A6u, 0x9421FFE0u, 0xDBE10010u, 0x13FFFCA0u
	};
	constexpr std::array<uint32_t, 4> kSig4XVillageEndOnLoadComplete = {
		0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu
	};
	constexpr std::array<uint32_t, 4> kSig4Village2EndOnLoadComplete = {
		0x7C0802A6u, 0x9421FFF0u, 0x93C10008u, 0x93E1000Cu
	};
	constexpr uint32_t kVaBattleLoaderState5 = 0x02863804u;
	constexpr uint32_t kVaBattleLoaderState7 = 0x02863834u;
	constexpr uint32_t kVaBattleLoaderState7PreStageInit = 0x028648D8u;
	constexpr uint32_t kVaPupupuland64InitVt74 = 0x023F4068u;
	constexpr uint32_t kVaPupupuland64EndInitVt74 = 0x023CA6E4u;
	constexpr std::array<uint32_t, 4> kSig4BattleLoaderState5 = {
		0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x8183037Cu
	};
	constexpr std::array<uint32_t, 4> kSig4BattleLoaderState7 = {
		0x9421FEA0u, 0xBE410108u, 0xDBC10140u, 0xDBE10150u
	};
	constexpr std::array<uint32_t, 4> kSig4BattleLoaderState7PreStageInit = {
		0x80FE0000u, 0x80670000u, 0x8103111Cu, 0x81280074u
	};
	constexpr uint32_t kVaMarioMakerRollThemeAndSeed = 0x03010DC4u;
	constexpr std::array<uint32_t, 4> kSig4MarioMakerRollThemeAndSeed = {
		0x7C0802A6u, 0x9421FFF0u, 0xBFC10008u, 0x90010014u
	};
	constexpr uint32_t kVaItemManagerCanDropReward = 0x03055D10u;
	constexpr std::array<uint32_t, 4> kSig4ItemManagerCanDropReward = {
		0x80030094u, 0x28000002u, 0x4182000Cu, 0x28000004u
	};
	constexpr uint32_t kVaOlvMgrStartDownloadMiiverseStagePosts = 0x02A107D0u;
	constexpr std::array<uint32_t, 4> kSig4OlvMgrStartDownloadMiiverseStagePosts = {
		0x7C0802A6u, 0x9421FFC0u, 0x93C10038u, 0x93E1003Cu
	};
	constexpr uint32_t kVaCssIsCostumeOccupied = 0x02909C30u;
	constexpr std::array<uint32_t, 4> kSig4CssIsCostumeOccupied = {
		0x9421F928u, 0x7C0802A6u, 0xBF4106C0u, 0x7C9E2378u
	};
	constexpr uint32_t kVaCssDedupSlotCostume = 0x0290A05Cu;
	constexpr std::array<uint32_t, 4> kSig4CssDedupSlotCostume = {
		0x9421FFC0u, 0xBF010020u, 0x7C0802A6u, 0x7C7A1B78u
	};
	constexpr uint32_t kVaBattleComputeDuplicateSubColors = 0x02FF5F80u;
	constexpr std::array<uint32_t, 4> kSig4BattleComputeDuplicateSubColors = {
		0x9421FFD0u, 0xBEE1000Cu, 0x7C0802A6u, 0x90010034u
	};
	constexpr uint32_t kVaBattleSpawnFighters = 0x02FF141Cu;
	constexpr std::array<uint32_t, 4> kSig4BattleSpawnFighters = {
		0x9421FF38u, 0xBDC10060u, 0xDBC100A8u, 0xDBE100B8u
	};
	constexpr uint32_t kVaGlobalFighterParamPtr = 0x102FF448u;
	constexpr uint32_t kGlobalFighterParamSubColorCountOff = 0xE44u; // +0xDA0 (fighter_param_etc) + 0xA4 (count)
	constexpr uint32_t kMpSubColorOff = 0x07u;                       // MatchPlayerSetup + 0x07 (sub_color)
	constexpr uint32_t kDefaultFallbackSubColorTableCount = 4u;
	constexpr uint32_t kVaBattleInfoXStadiumLeader = 0x10472844u; // BattleInfo (0x10470F6C) + 0x18D8 (3 bytes: XStadium leader)
	constexpr uint32_t kBattleInfoXStadiumLeaderBytes = 3u;
	constexpr uint32_t kVaBattleInfoToDState = 0x10472848u; // BattleInfo (0x10470F6C) + 0x18DC (8 bytes: ToD/group/hour/min)
	constexpr uint32_t kBattleInfoToDStateBytes = 8u;
	constexpr uint32_t kVaBattleInfoStageSyncMid = 0x10472850u; // BattleInfo + 0x18E4..0x1903 (32 bytes: WiiFit bag 8B + StageEdit 2B + pad 22B)
	constexpr uint32_t kBattleInfoStageSyncMidBytes = 32u;
	constexpr uint32_t kVaBattleInfoMarioMakerState = 0x10472870u; // BattleInfo + 0x1904..0x190F (12 bytes: theme, history, 32-bit terrain seed)
	constexpr uint32_t kBattleInfoMarioMakerStateBytes = 12u;
	constexpr uint32_t kVaStageManagerGlobalPtr = 0x102F7020u;
	constexpr uint32_t kStageManagerReplayFlagOff = 0x100u;
	constexpr uint32_t kVaBattleAppUpdateStageCallerLr = 0x02FF4EE0u;
	constexpr uint32_t kVaBattleSceneState6APostMiiHudBust = 0x02FF27A4u;
	constexpr std::array<uint32_t, 4> kSig4BattleSceneState6APostMiiHudBust = {
		0x7C0802A6u, 0x9421FFF0u, 0x93E1000Cu, 0x7C7F1B78u
	};
	// Verified USA v304 ModelDeferredDestroyQueue::Update (0x03306830) and deferred-destroy list globals
	// (size at 0x10573F10, created-this-frame skip flag at 0x10573F28). Hooked strictly in offline
	// --training-modpack launches to prevent 2.0 MiB ExpHeap (0x10575A3C) GC starvation (#500/#502).
	constexpr uint32_t kVaModelDeferredDestroyQueueUpdate = 0x03306830u;
	constexpr std::array<uint32_t, 4> kSig4ModelDeferredDestroyQueueUpdate = {
		0x9421FFE0u, 0xBF410008u, 0x7C0802A6u, 0x90010024u
	};
	constexpr uint32_t kVaModelDeferredDestroyCount = 0x10573F10u;
	constexpr uint32_t kVaModelDeferredDestroyCreatedFlag = 0x10573F28u;
	constexpr uint32_t kStageManagerPausedFlagOff = 0xD0u;
	constexpr uint32_t kBattleSceneFrameCounterOff = 0x0Cu;
	constexpr uint32_t kMiiHudBustMotionKindBrawler = 0x25Au;
	constexpr uint32_t kMiiHudBustMotionKindSwordfighter = 0x256u;
	constexpr uint32_t kMiiHudBustMotionKindGunner = 0x260u;
	constexpr uint32_t kVaMainLoopTimingBase = 0x1042B99Cu;
	constexpr uint32_t kMainLoopTimingSpan = 0x30u; // 0x1042B99C..0x1042B9CB
	constexpr uint32_t kVaMainLoopFrameAccum = 0x1042B99Cu;
	constexpr uint32_t kVaMainLoopCatchupCount = 0x1042B9A0u;
	constexpr uint32_t kVaMainLoopUpdateSteps = 0x1042B9A4u;
	constexpr uint32_t kVaMainLoopCatchupSteps = 0x1042B9A8u;
	constexpr uint32_t kVaMainLoopLastTotalSteps = 0x1042B9ACu;
	constexpr uint32_t kVaMainLoopVsyncCount = 0x1042B9C4u;
	constexpr uint32_t kVaMainLoopCatchupEnabled = 0x1042B9C9u;
	constexpr uint32_t kVaMainLoopDidCatchup = 0x1042B9CAu;
	constexpr uint32_t kVaCssSetNameTagIdx = 0x028B70A0u;
	constexpr uint32_t kVaPanelNametagRefreshStart = 0x028B7430u;
	constexpr uint32_t kVaPanelNametagRefreshEnd = 0x028B7600u;
	constexpr uint32_t kVaBattleCtrlMatchEndWait = 0x02FD7A34u;
	constexpr uint32_t kVaDisplaySwapMgrPtr = 0x10423DCCu;
	constexpr uint32_t kDisplaySwapDisableFlagOff = 0x2048u;
	constexpr uint32_t kVaFadeManagerGlobalPtr = 0x102F704Cu;
	constexpr uint32_t kVaFadeManagerSetMode = 0x03023C70u;
	constexpr uint32_t kVaFadeManagerStartDefault = 0x03023AA8u;
	constexpr uint32_t kVaResultInitControllers = 0x02181DCCu;
	constexpr std::array<uint32_t, 4> kSig4ResultInitControllers = {
		0x9421FFE0u, 0xBF810010u, 0x7C0802A6u, 0x90010024u
	};
	constexpr uint32_t kResultSceneIsSingleViewerOff = 0x150u;
	constexpr uint32_t kResultSceneSlotsPtrOff = 0x158u;
	constexpr uint32_t kResultSceneSlotCountOff = 0x178u;
	constexpr uint32_t kResultSceneMinAccessibleBytes = 0x310u;
	constexpr uint32_t kResultSceneSlotStride = 0x384u;
	constexpr uint32_t kResultSceneSlotCtrlPtrOff = 0x340u;
	constexpr uint32_t kResultSceneSlotPadIdOff = 0x344u;
	constexpr uint32_t kResultSceneMaxSlots = 8u;
	constexpr uint32_t kResultSceneNoPadId = 0xFFFFFFFFu;
	constexpr uint32_t kVaResultIsPerPlayerReadyMode = 0x02181D68u;
	constexpr std::array<uint32_t, 4> kSig4ResultIsPerPlayerReadyMode = {
		0x7C0802A6u, 0x90010004u, 0x7C691B78u, 0x9421FFF8u
	};
	constexpr uint32_t kVaResultCanSaveReplay = 0x02186DD8u;
	constexpr std::array<uint32_t, 4> kSig4ResultCanSaveReplay = {
		0x7C0802A6u, 0x90010004u, 0x9421FFF8u, 0x89830148u
	};
	constexpr uint32_t kVaApplyCustomSlotEquipment = 0x03012270u;
	constexpr std::array<uint32_t, 4> kSig4ApplyCustomSlotEquipment = {
		0x9421FA40u, 0xBF410578u, 0x7C0802A6u, 0xDBE105B0u
	};
	constexpr uint32_t kVaAppStateStaminaHpBase = 0x1048901Cu; // appState (0x10488240) + 0x0DDC (u32[8] BE)
	constexpr uint32_t kMatchRuleSetupStaminaBit = 0x00000020u;
	constexpr uint32_t kMatchRuleSetupNoSuddenDeathBit = 0x00100000u;
	constexpr uint32_t kMatchRuleSetupNoResultsBit16 = 0x00008000u;
	constexpr uint32_t kBattleCtrlRuleSetupPtrOff = 0x08u;
	constexpr uint32_t kBattleCtrlMatchResultPtrOff = 0x14u;
	constexpr uint32_t kBattleCtrlEndWaitCounterOff = 0xE0u;
	constexpr uint32_t kMatchRuleSetupRulesAOff = 0x14u;
	constexpr uint32_t kMatchRuleSetupFlagsOff = 0x18u;
	constexpr uint32_t kMatchRuleSetupInSdOff = 0x58u;
	constexpr uint32_t kMatchResultIsTeamOff = 0x02u;
	constexpr uint32_t kMatchResultNumWinnersOff = 0x12u;
	constexpr uint32_t kMatchResultNumWinTeamsOff = 0x13u;
	// Dynamic CODE_CAVE scratch arena layout (allocated via RPLLoader_AllocateCodeCaveMem(16384, kScratchArenaTotalBytes)).
	// 16 KiB alignment & padded size guarantee host scratch never shares a 4 KiB x86 / 16 KiB ARM64 CoW page
	// with mod GraphicPack PatchGroup code caves.
	constexpr uint32_t kScratchArenaAlignment = 16384u;
	constexpr uint32_t kMsbtPoolSlotBytes = 512u;
	constexpr uint32_t kMsbtPoolMaxSlots = 128u;
	constexpr uint32_t kOffMsbtPoolBase = 0x00000u;         // 64 KiB runtime MSBT UTF-16BE scratch pool (128 * 512B)
	constexpr uint32_t kOffSceneReqScratch = 0x10000u;      // 72-byte SceneRequest
	constexpr uint32_t kOffTeamRulesScratch = 0x10060u;     // 24-byte team rules struct
	constexpr uint32_t kOffLockHandleScratch = 0x10090u;    // 8-byte LumenMC handle
	constexpr uint32_t kOffSlotEntry92Scratch = 0x10100u;   // 92-byte CSS::commitSlotEntry payload
	constexpr uint32_t kOffCpuDialHandleScratch = 0x10180u; // 8-byte CPU dial LumenMC handle
	constexpr uint32_t kOffWinLabelScratch = 0x10200u;      // 16-byte ASCII "win_1".."win_999"
	constexpr uint32_t kOffSssChildNameScratch = 0x10220u;  // 32-byte ASCII child name
	constexpr uint32_t kOffSssHandleScratch = 0x10250u;     // 8-byte SSS child LumenMC handle
	constexpr uint32_t kOffSssTmpHandleScratch = 0x10260u;  // 8-byte SSS raw root handle
	constexpr uint32_t kOffSssRootHandleScratch = 0x10270u; // 8-byte SSS wrapped root LumenMC handle
	constexpr uint32_t kOffNothingTmpScratch = 0x10280u;    // 8-byte nothing_ctr parent handle copy
	constexpr uint32_t kOffNothingChildScratch = 0x10290u;  // 8-byte nothing_mc child handle
	constexpr uint32_t kOffNothingNameScratch = 0x102A0u;   // 16-byte ASCII "nothing_mc"
	constexpr uint32_t kOffBtn08ChildHandleScratch = 0x102B0u; // 8-byte btn_08/custom strong timeline child handle
	constexpr uint32_t kOffCssRuleBoolScratch = 0x102B8u;   // 4-byte bool scratch for CssHeaderButton::setEnabled
	constexpr uint32_t kOffNusPlayTempHandleScratch = 0x102C0u; // 16-byte temp NUSound2 handle for fire-and-forget Play
	constexpr uint32_t kOffNusStopTempHandleScratch = 0x102D0u; // 16-byte temp NUSound2 handle for mispredicted Stop
	constexpr uint32_t kOffCoinPosScratch = 0x102E0u;        // 8-byte {float x, float y} for CssCoin::setPos
	constexpr uint32_t kOffSfxHandleScratch = 0x10300u;      // 48-byte (0x30) retail SoundHandle for UiSfxPlay / SetPitch / Release
	constexpr uint32_t kOffEquipSlotScratch = 0x10340u;      // 64-byte (0x40) customSlotStruct scratch for 0x03012270
	constexpr uint32_t kEquipSlotScratchBytes = 0x40u;
	constexpr uint32_t kOffPopupParamScratch = 0x12000u;     // 0xAC4-byte PopupParam
	constexpr uint32_t kScratchArenaTotalBytes = 0x14000u;  // 80 KiB total arena (16 KiB multiple for CoW page isolation)

	struct ScratchArenaLayout
	{
		uint32_t baseVa = 0u;

		constexpr bool IsAllocated() const noexcept { return baseVa != 0u; }
		constexpr uint32_t EndVa() const noexcept { return baseVa != 0u ? (baseVa + kScratchArenaTotalBytes) : 0u; }
		constexpr uint32_t Resolve(uint32_t offset) const noexcept
		{
			return (baseVa != 0u && offset < kScratchArenaTotalBytes) ? (baseVa + offset) : 0u;
		}
		constexpr uint32_t VaMsbtPoolBase() const noexcept { return Resolve(kOffMsbtPoolBase); }
		constexpr uint32_t VaSceneReqScratch() const noexcept { return Resolve(kOffSceneReqScratch); }
		constexpr uint32_t VaTeamRulesScratch() const noexcept { return Resolve(kOffTeamRulesScratch); }
		constexpr uint32_t VaSfxHandleScratch() const noexcept { return Resolve(kOffSfxHandleScratch); }
		constexpr uint32_t VaLockHandleScratch() const noexcept { return Resolve(kOffLockHandleScratch); }
		constexpr uint32_t VaSlotEntry92Scratch() const noexcept { return Resolve(kOffSlotEntry92Scratch); }
		constexpr uint32_t VaCpuDialHandleScratch() const noexcept { return Resolve(kOffCpuDialHandleScratch); }
		constexpr uint32_t VaWinLabelScratch() const noexcept { return Resolve(kOffWinLabelScratch); }
		constexpr uint32_t VaSssChildNameScratch() const noexcept { return Resolve(kOffSssChildNameScratch); }
		constexpr uint32_t VaSssHandleScratch() const noexcept { return Resolve(kOffSssHandleScratch); }
		constexpr uint32_t VaSssTmpHandleScratch() const noexcept { return Resolve(kOffSssTmpHandleScratch); }
		constexpr uint32_t VaSssRootHandleScratch() const noexcept { return Resolve(kOffSssRootHandleScratch); }
		constexpr uint32_t VaNothingTmpScratch() const noexcept { return Resolve(kOffNothingTmpScratch); }
		constexpr uint32_t VaNothingChildScratch() const noexcept { return Resolve(kOffNothingChildScratch); }
		constexpr uint32_t VaNothingNameScratch() const noexcept { return Resolve(kOffNothingNameScratch); }
		constexpr uint32_t VaBtn08ChildHandleScratch() const noexcept { return Resolve(kOffBtn08ChildHandleScratch); }
		constexpr uint32_t VaCssRuleBoolScratch() const noexcept { return Resolve(kOffCssRuleBoolScratch); }
		constexpr uint32_t VaNusPlayTempHandleScratch() const noexcept { return Resolve(kOffNusPlayTempHandleScratch); }
		constexpr uint32_t VaNusStopTempHandleScratch() const noexcept { return Resolve(kOffNusStopTempHandleScratch); }
		constexpr uint32_t VaCoinPosScratch() const noexcept { return Resolve(kOffCoinPosScratch); }
		constexpr uint32_t VaEquipSlotScratch() const noexcept { return Resolve(kOffEquipSlotScratch); }
		constexpr uint32_t VaPopupParamScratch() const noexcept { return Resolve(kOffPopupParamScratch); }
		constexpr bool OverlapsRange(uint32_t rangeStart, uint32_t rangeSize) const noexcept
		{
			if (baseVa == 0u || rangeSize == 0u)
				return false;
			const uint64_t a0 = baseVa;
			const uint64_t a1 = a0 + kScratchArenaTotalBytes;
			const uint64_t b0 = rangeStart;
			const uint64_t b1 = b0 + rangeSize;
			return a0 < b1 && b0 < a1;
		}
	};

	constexpr uint32_t kVaPopupManagerPtr = 0x102F7070u;
	constexpr uint32_t kVaPopupParamCtor = 0x0287EEB4u;
	constexpr uint32_t kVaPopupManagerOpen = 0x028808DCu;
	constexpr uint32_t kVaPopupManagerShow = 0x02882200u;
	constexpr uint32_t kVaPopupManagerGetResult = 0x0288220Cu;
	constexpr uint32_t kVaPopupManagerClose = 0x0288221Cu;
	constexpr uint32_t kVaPopupManagerForceClose = 0x02882250u;
	constexpr uint32_t kVaPopupManagerIsBusy = 0x02882340u;
	constexpr uint32_t kPopupManagerTypeOff = 0x10u;
	constexpr uint32_t kPopupManagerStateOff = 0xAE0u;
	constexpr uint32_t kPopupManagerForceCloseFlagOff = 0xAF1u;
	constexpr uint32_t kVaBattleHudPtr = 0x1033BCB4u;
	constexpr uint32_t kBattleHudVtableOff = 0x98u;
	constexpr uint32_t kBattleHudClosePauseVfnOff = 0x84u;
	constexpr uint32_t kBattleHudPauseMenuOff = 0x77Cu;
	constexpr uint32_t kVaBattleHudClosePause = 0x028FB6B0u;
	constexpr uint32_t kPauseMenuStateCurOff = 0xD0u;
	constexpr uint32_t kPauseMenuStateNextOff = 0xD8u;
	constexpr uint32_t kPauseMenuInactiveState = 17u;
	// Verified USA v304 PhotoSaveTask (0x02652764 / 0x02652EB8 / 0x02652904) pause screenshot guard (#373).
	constexpr uint32_t kVaPhotoSaveTaskStart = 0x02652EB8u;
	constexpr uint32_t kVaPhotoSaveTaskRun = 0x02652904u;
	constexpr uint32_t kPhotoSaveTaskRunningOff = 0x01u;
	constexpr uint32_t kPhotoSaveTaskFinishedOff = 0x03u;
	constexpr uint32_t kPhotoSaveTaskResultOff = 0x10u;
	constexpr uint32_t kPhotoSaveTaskResultCancelled = 0xFFFFFFFFu;
	constexpr uint32_t kVaCssOnMiiSelected = 0x0204CB30u;
	constexpr uint32_t kVaFixedStrDtor = 0x033FE694u;
	constexpr uint32_t kVaCssBaseFinalize = 0x02050D74u;
	constexpr uint32_t kVaCharaFaceOnEvent = 0x028B0380u;
	constexpr uint32_t kVaCharaFaceOnHover = 0x028B0560u;
	constexpr uint32_t kVaStageSelectV11Init = 0x022421F4u;
	constexpr uint32_t kVaStageSelectV15Finalize = 0x0224456Cu;
	constexpr uint32_t kVaCssBtn03ClickRules = 0x02049DF0u;
	constexpr uint32_t kVaCommitSlotEntry = 0x0290ADA4u;
	constexpr uint32_t kVaCursorMgrTryJoinPad = 0x0289EF8Cu;
	constexpr uint32_t kVaCursorMgrActivateCursor = 0x0289EC94u;
	constexpr uint32_t kVaCursorMgrDeactivateCursor = 0x0289F178u;
	constexpr uint32_t kVaCssCoinSetPos = 0x028A2CD0u;
	constexpr uint32_t kVaCssCoinMoveToward = 0x028A33A8u;
	constexpr uint32_t kVaCssCoinSetFighterId = 0x028A3524u;
	constexpr uint32_t kVaUiManagerGlobalPtr = 0x102F7348u;
	constexpr uint32_t kVaPadManagerGlobalPtr = 0x102F734Cu;
	constexpr uint32_t kVaPadManagerGetPad = 0x03372158u;
	constexpr uint32_t kCssPadSlotsOff = 0x4ACu;
	constexpr uint32_t kVaLumenMcCopyHandle = 0x032671CCu;
	constexpr uint32_t kVaLumenMcSetVisible = 0x03268704u;
	constexpr uint32_t kVaLumenGetRoot = 0x0326C554u;
	constexpr uint32_t kVaLumenWrapRoot = 0x03268834u;
	constexpr uint32_t kVaLumenReleaseRawRoot = 0x03268B30u;
	constexpr uint32_t kVaLumenMcGetChildByPath = 0x0309F114u;
	constexpr uint32_t kVaLayoutCtrlGetRootHandle = 0x0309A060u;
	constexpr uint32_t kVaLumenMcDtor = 0x03268A44u;
	constexpr uint32_t kVaLayoutGetMovieClip = 0x0309A0B4u;
	// Verified USA v304 DisplayList timeline lookup + flush + strong release + DisplayObject transform APIs.
	constexpr uint32_t kVaDisplayListGetChildAtTimelineDepth = 0x03252E48u;
	constexpr uint32_t kVaDisplayListClear = 0x032530B4u;
	constexpr uint32_t kVaMovieClipRebuildFrame = 0x0325F370u;
	constexpr uint32_t kVaLumenStrongRelease = 0x03266FC4u;
	constexpr uint32_t kVaLumenSetX = 0x03267E94u;
	constexpr uint32_t kVaLumenSetY = 0x03267F84u;
	constexpr uint32_t kVaLumenSetScaleX = 0x03268164u;
	constexpr uint32_t kVaLumenSetScaleY = 0x03268254u;
	constexpr uint32_t kVaLumenSetAlpha = 0x03268434u;
	constexpr uint32_t kVaBtn02Refresh = 0x028AD950u;
	constexpr uint32_t kMovieClipDisplayListOff = 0xE4u;
	constexpr uint32_t kMovieClipNeedsTimelineSyncOff = 0x15Au;
	constexpr uint32_t kDisplayListTimelineVecOff = 0x28u;
	// Verified USA v304 CSS native header rule/stepper widgets & CssHeaderButton::setEnabled ("on"/"lock").
	constexpr uint32_t kVaCssSetupStockStepper = 0x02048054u;
	constexpr uint32_t kVaCssStockNumberClick = 0x028AC000u;
	constexpr uint32_t kVaCssStockDecClick = 0x028AC904u;
	constexpr uint32_t kVaCssStockIncClick = 0x028ACC0Cu;
	constexpr uint32_t kVaCssBtnSetEnabled = 0x028A3BFCu;
	constexpr uint32_t kVaVtableBtn02Widget = 0x100ACD48u;
	constexpr uint32_t kVaVtableBtn03Widget = 0x100ACB40u;
	constexpr uint32_t kVaVtableBtn04LeftArrow = 0x100AC924u;
	constexpr uint32_t kVaVtableBtn05RightArrow = 0x100AC9C4u;
	constexpr uint32_t kVaVtableBtn06StockCount = 0x100AC744u;
	constexpr uint32_t kVaVtableBtn08CustomWidget = 0x100AC470u;
	constexpr uint32_t kVaLumenVtableShape = 0x1018CD30u;
	constexpr uint32_t kVaLumenVtableStaticShape = 0x1018CE00u;
	constexpr uint32_t kVaLumenVtableDynText = 0x1018CED0u;
	constexpr uint32_t kVaLumenVtableButton = 0x1018CFA0u;
	constexpr uint32_t kVaLumenVtableMovieClip = 0x1018D070u;
	constexpr uint32_t kPanelNamePoolSlotBase = 96u;
	constexpr uint32_t kPanelStatusPoolSlotBase = 100u;
	constexpr uint32_t kVaUiSfxGlobalPtr = 0x102F7288u;
	constexpr uint32_t kVaStageParamMgrGlobalPtr = 0x102F7188u;
	constexpr uint32_t kVaStrLock = 0x100BDB18u;
	constexpr uint32_t kVaStrOn = 0x100BDB14u;
	constexpr uint32_t kVaStrOff = 0x100BDAF0u;
	constexpr uint32_t kSssHeaderPoolSlot = 90u;
	constexpr uint32_t kVaLumenSetTextUtf16BySlot = 0x02895AB4u;
	constexpr uint32_t kVaUiSfxPlay = 0x031272B4u;
	constexpr uint32_t kVaUiSfxRelease = 0x033EFD88u;
	constexpr uint32_t kVaUiSfxSetPitch = 0x033F0810u; // SoundHandle::SetPitch(handle, float pitchCents [-9000..+9000])
	constexpr uint32_t kVaLumenMcGetChild = 0x032691DCu;
	constexpr uint32_t kVaLumenMcSetLabel = 0x03269AD0u;
	constexpr uint32_t kVaLumenMcGotoAndStop = 0x03269C80u;
	constexpr uint32_t kVaLumenMcReleaseHandle = 0x03268A44u;
	constexpr uint32_t kVaStateMachineRequestState = 0x03400188u;
	constexpr uint32_t kVaGetGameState = 0x0300266Cu;
	constexpr uint32_t kVaResolveAppState = 0x02868080u;
	constexpr uint32_t kVaSetTeamRules = 0x0290D068u;
	constexpr uint32_t kVaGlobalGameStateArg = 0x104D162Cu;
	constexpr uint32_t kVaBuildMatchFromCss = 0x02176C04u;
	constexpr uint32_t kVaLaunchMelee = 0x0217721Cu;
	constexpr uint32_t kVaAppState = 0x10488240u;
	constexpr uint32_t kVaAppSecondarySlotTagTable = kVaAppState + 0xDBCu;
	constexpr uint32_t kVaGlobalModeId = 0x104882A8u; // appState + 0x68; 0x01 = 4P Smash, 0x31 = Special, 0x32 (50) = 8P Smash
	constexpr uint32_t kSmash4GlobalMode4P = 1u;
	constexpr uint32_t kSmash4GlobalMode8P = 50u;
	constexpr uint8_t kSmash4RuleSlot4P = 0u;
	constexpr uint8_t kSmash4RuleSlot8P = 3u;
	constexpr void ResolveSmash4GlobalModeAndSlot(uint8_t numPlayers, uint32_t& globalModeOut, uint8_t& smashSlotOut) noexcept
	{
		if (numPlayers > 4u)
		{
			globalModeOut = kSmash4GlobalMode8P;
			smashSlotOut = kSmash4RuleSlot8P;
		}
		else
		{
			globalModeOut = kSmash4GlobalMode4P;
			smashSlotOut = kSmash4RuleSlot4P;
		}
	}
	constexpr uint32_t kAppRuleLiveOff = 0x00u;
	constexpr uint32_t kAppRuleBackupOff = 0x4Cu;
	constexpr uint32_t kVaCssSelectionBlock = 0x1048BDCCu;
	constexpr uint32_t kCssSlotStride = 0x80u;
	constexpr uint32_t kCssStageBlockOff = 0x470u;
	constexpr uint32_t kCssStageSelectPadSlotOff = 0x4C4u; // StageSelectSceneBase (0x022410FC) active UiPadManager lock padSlot (-1 = all pads)
	constexpr uint32_t kVaCssCursorManagerPtr = 0x102F72C4u;
	constexpr uint32_t kVaPanelMgrPtr = 0x102F718Cu;
	constexpr uint32_t kVaPanelMgrGetFighterIconPos = 0x028C0B44u;
	constexpr uint32_t kVaPanelMgrGetFighterIconSize = 0x028C0BB0u;
	constexpr uint32_t kVaPanelMgrHasFighterIcon = 0x028C0C1Cu;
	constexpr uint32_t kVaMenuCtrlDecide = 0x0299EAECu;
	// Verified retail snd_se_narration_menu.nus3bank announcer SE IDs (USA v304 cross_f.rpx)
	constexpr uint32_t kSeAnnouncerTime = 0x00370014u;
	constexpr uint32_t kSeAnnouncerCoin = 0x00370015u;
	constexpr uint32_t kSeAnnouncerStock = 0x00370016u;
	constexpr uint32_t kSeAnnouncerSpecial = 0x00370017u;
	constexpr uint32_t kSeAnnouncerTeamBattle = 0x00370021u;
	constexpr uint32_t kSeAnnouncerChooseChara = 0x0037002Fu;
	constexpr uint32_t kSeAnnouncer1on1 = 0x0037003Fu;
	constexpr uint32_t kSeAnnouncerForGlory = 0x0037004Bu;
	constexpr uint32_t kSeAnnouncerForFun = 0x0037004Cu;
	constexpr uint32_t kVaMatchRuleSetup = 0x10470D30u;
	constexpr uint32_t kVaMatchPlayerSetupBase = 0x10472888u;
	constexpr uint32_t kMatchPlayerSetupStride = 0x3A0u;
	constexpr uint32_t kVaMasterPrng = 0x105759C0u;
	constexpr uint32_t kVaLiveMatchFrame = 0x10575A04u;
	constexpr uint32_t kVaFighterManagerPtr = 0x102F7024u;
	constexpr uint8_t kDefaultRosterFighterIds[4] = { 4u, 12u, 18u, 24u }; // Mario, Luigi, Sheik, Meta Knight (never Mii 0..3)
	constexpr uint32_t kVaMatchResult = 0x10475A18u;
	constexpr uint32_t kVaMatchResultPlayers = 0x10475A40u;
	constexpr uint32_t kMatchResultPlayerStride = 0x24CCu;
	constexpr uint32_t kVaBattleControllerComputeMatchRanks = 0x02FD4A48u;
	constexpr uint32_t kVaNameTagTablePtr = 0x1048EC94u; // sub_03008BD8(0x104D162C) -> 120 x 0x4100 NameTag SaveData entries
	constexpr uint32_t kNameTagProfilesOff = 0x027388u;  // offset of 120-entry profile table inside system_data.bin
	constexpr uint32_t kSystemDataHeaderSize = 0x00284030u;
	constexpr uint32_t kSystemDataFormatVersion = 0x00010015u;
	constexpr uint32_t kNameTagEntryStride = 0x4100u;
	constexpr uint32_t kNameTagKeyConfigOff = 0x40B8u;   // sub_030C8CFC -> 60-byte KeyConfig
	constexpr uint32_t kNameTagRumbleMaskOff = 0x40F4u;  // sub_03021790 -> be32 per-controller rumble bits (0x0000F800)
	constexpr uint32_t kNameTagTimestampOff = 0x40F8u;   // sub_030C8E38 -> be64 last-used sort timestamp
	constexpr uint32_t kNameTagValidRumbleMask = 0x0000F800u;
	constexpr uint32_t kNameTagDefaultRumbleMask = 0x0000F800u;
	constexpr uint32_t kBtnLrasMask = 0x8038u; // A (0x8000) | L (0x0020) | R (0x0010) | PLUS/START (0x0008)

	// Canonical Smash 4 USA v304 ui_character_db.bin IDs
	constexpr uint8_t kRandomFighterId = 0u;
	constexpr uint8_t kRandomFighterInternalId = 200u; // 0xC8
	constexpr uint8_t kLittleMacFighterId = 39u; // 16 costumes; standard fighters have 8.
	constexpr uint8_t kBayonettaFighterId = 57u; // USA v304 ui_character_db.bin ID for Bayonetta (0x39).
	constexpr uint8_t kUnlockedStarterFighterIds[] = {
		4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 15u, 16u, 17u, 18u, 19u,
		24u, 25u, 26u, 27u, 28u, 29u, 30u, 31u, 33u, 34u, 35u, 37u, 38u, 39u,
		40u, 41u, 42u, 45u, 49u, 50u, 51u
	};

	inline bool IsRandomFighterId(uint8_t fid) noexcept
	{
		return fid == kRandomFighterId || fid == kRandomFighterInternalId;
	}
} // namespace Smash4Online::Addresses
