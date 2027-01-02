#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4ClipboardSanitizer.h"
#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/Online/Smash4/Smash4Spectate.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/OS/libs/padscore/padscore.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "config/CemuConfig.h"
#include "gui/interface/WindowSystem.h"
#include "input/InputManager.h"
#include "input/api/Controller.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WPADController.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGloryInputDisplayUi.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

namespace Smash4Online::Detail
{
	namespace
	{
		// Monotonic epoch bumped on local modal/session transitions in this TU so per-frame
		// MenuFilterSnapshot caching invalidates immediately without taking g_mtx per sub-frame sample.
		std::atomic<uint32_t> g_filterSnapEpoch{ 0u };
		// Per-source unlocked-CSS short-Z tap vs Hold-Z filter state (Vpad=0, Kpad=1, GameCube=2).
		std::array<CssUnlockedZFilterState, 3> g_unlockedZState{};
		std::atomic<bool> g_loggedDualBoundGcSuppress{ false };

		uint8_t GetLiveConnectedPhysicalGcPortMask() noexcept
		{
			uint8_t mask = g_connectedPhysicalGcPortMask.load(std::memory_order_acquire);
			if (mask == 0u)
			{
				uint32 physPort = 0u;
				if (nsyshid::GameCubeAdapterDevice::TryDetectFirstConnectedPhysicalPort(physPort) && physPort < 8u)
					mask = static_cast<uint8_t>(1u << physPort);
			}
			return mask;
		}

		DualBoundGcPadDecision EvaluateEmulatedChannelDualBoundGcPolicy(
			const EmulatedController* ec, const char* kindTag, int channel) noexcept
		{
			const bool mapControllers = GetConfig().emulated_usb_devices.gamecube_adapter_map_controllers.GetValue();
			const uint8_t connPhysMask = GetLiveConnectedPhysicalGcPortMask();
			EmulatedController::SetSuppressedGameCubePortMask(mapControllers ? 0u : connPhysMask);
			if (!ec)
				return {};
			uint8_t gcPortMask = 0u;
			for (const auto& ctrl : ec->get_controllers())
			{
				if (!ctrl)
					continue;
				if (ctrl->api() == InputAPI::GameCube)
				{
					uint32_t gport = 0u;
					if (TryParseGameCubeControllerUuid(ctrl->uuid(), gport) && gport < 8u)
						gcPortMask |= static_cast<uint8_t>(1u << gport);
				}
			}
			if (gcPortMask == 0u)
				return {};
			// Only treat a slot as hybrid if a non-GC controller actually has configured mappings
			// (ignores maps=0 ghost Keyboard/XInput blocks that otherwise masked pure-GC slots).
			const bool hasNonGc = ec->has_mapped_non_gc_controller();
			const uint8_t activePhysMask = g_activePhysicalGcInputMask.load(std::memory_order_acquire);
			const DualBoundGcPadDecision d = EvaluateDualBoundGameCubeEmulatedPadPolicy(
				mapControllers, connPhysMask, activePhysMask, gcPortMask, hasNonGc);
			if ((d.suppressInput || d.suppressGcDeviceReads) &&
			    !g_loggedDualBoundGcSuppress.exchange(true, std::memory_order_acq_rel))
			{
				cemuLog_log(LogType::Force,
					"[Smash4Input] Suppressing duplicate <api>GameCube</api> {} ch={} (gcMask=0x{:02x}, hybrid={}) while physical WUP-028 (mask=0x{:02x}) is active with GameCubeAdapterMapControllers=false",
					kindTag, channel, static_cast<unsigned>(gcPortMask), hasNonGc ? 1 : 0, static_cast<unsigned>(connPhysMask));
			}
			return d;
		}

		struct MenuFilterSnapshot
		{
			bool onlineCssSession = false;
			bool onCssLive = false;
			bool cssSceneVisible = false;
			bool bootCurtainActive = false;
			bool inRoom = false;
			bool pendingBetweenGameTransition = false;
			bool locked = false;
			bool barFocused = false;
			CodePromptKind prompt = CodePromptKind::None;
			BrawlOnlineCore::SearchMode searchMode = BrawlOnlineCore::SearchMode::Unranked;
			bool pairedPeerConnected = false;
			bool directCodeLatched = false;
			bool isSearchingUnpaired = false;
			bool quickChatOpen = false;
		};

		MenuFilterSnapshot SnapshotMenuFilterState(State curState)
		{
			const uint64_t frameNow = Rollback::GetBootSwapCount();
			const uint32_t epochNow = g_filterSnapEpoch.load(std::memory_order_acquire);
			thread_local bool s_hasCache = false;
			thread_local uint64_t s_cachedFrame = UINT64_MAX;
			thread_local uint32_t s_cachedEpoch = 0u;
			thread_local State s_cachedState = State::Disabled;
			thread_local MenuFilterSnapshot s_cached{};
			if (s_hasCache && frameNow != 0u && s_cachedFrame == frameNow &&
			    s_cachedEpoch == epochNow && s_cachedState == curState)
			{
				return s_cached;
			}
			const bool pendingEnterSss = g_pendingEnterStageSelect.load(std::memory_order_acquire);
			MenuFilterSnapshot snap{};
			{
				std::lock_guard lk(g_mtx);
				const bool pairedPendingEntry =
					(g_pairedRematchState == PairedRematchState::PendingCssEntry ||
					 g_pairedRematchState == PairedRematchState::StayAfterGameEnd);
				snap.pendingBetweenGameTransition = IsPendingBetweenGameCssTransition(
					pendingEnterSss,
					g_pendingReenterStageSelectAfterCss,
					g_pendingBo3NextGame,
					g_postStrikeCharPick.active,
					pairedPendingEntry);
				snap.onlineCssSession = g_onlineCssSession;
				snap.onCssLive = g_onCssLive;
				snap.cssSceneVisible = g_onlineCssSession && g_onCssLive &&
					!g_inNativeRuleFlow.load(std::memory_order_acquire) &&
					!g_inMeleeScene.load(std::memory_order_acquire);
				snap.inRoom = g_inRoomSessionMode;
				snap.locked = ShouldLockOnlineCssMenuInput(
					g_onlineCssLock,
					curState == State::Searching,
					g_roomLocalReady,
					g_pairedCssLocalReady,
					g_charPickMyLocked,
					snap.pendingBetweenGameTransition);
				snap.barFocused = g_roomBarFocused;
				snap.prompt = g_codePrompt;
				snap.searchMode = g_activeSearchMode;
				snap.pairedPeerConnected = g_pairedCssPeerActive || g_directPeerConnected;
				snap.directCodeLatched = !g_activeConnectCode.empty();
				snap.isSearchingUnpaired = (curState == State::Searching) && !snap.pairedPeerConnected;
			}
			snap.bootCurtainActive = g_bootJoinCurtainActive.load(std::memory_order_acquire);
			snap.quickChatOpen = g_quickChatOpen.load(std::memory_order_acquire);
			if (frameNow != 0u)
			{
				s_hasCache = true;
				s_cachedFrame = frameNow;
				s_cachedEpoch = epochNow;
				s_cachedState = curState;
				s_cached = snap;
			}
			return snap;
		}
		// Treat an EmulatedController with zero mapped buttons/axes (e.g. placeholder controller0.xml
		// with <mappings /> empty while controller1.xml has a mapped Pro Controller, #277) as unconfigured
		// so SeedInitialLocalPadSourceIfUnchosen falls through to the mapped KPAD profile.
		bool HasAnyMappedControl(const EmulatedController* ec) noexcept
		{
			if (!ec)
				return false;
			if (ec->get_controllers().empty())
				return false;
			const size_t maxMappingId = ec->get_highest_mapping_id();
			for (size_t m = 0u; m <= maxMappingId; ++m)
			{
				if (ec->get_mapping_controller(static_cast<uint64>(m)) != nullptr)
					return true;
			}
			return false;
		}
	} // namespace

	void SeedInitialLocalPadSourceIfUnchosen() noexcept
	{
		const SelfTestPadConfig stPad = GetCachedSelfTestPadConfig();
		if (stPad.mode == SelfTestPadMode::GcPort)
		{
			LocalOnlinePadBinding b{};
			b.source = LocalPadSource::GameCube;
			b.gcPort = static_cast<uint8_t>(stPad.gcPort & 7u);
			b.explicitlyChosen = true;
			StoreLocalOnlinePadBinding(b, /*allowCssCursorRebind=*/false);
			return;
		}
		if (stPad.mode == SelfTestPadMode::MappedKpad)
		{
			LocalOnlinePadBinding b{};
			b.source = LocalPadSource::Kpad;
			b.kpadChannel = 0u;
			b.explicitlyChosen = true;
			StoreLocalOnlinePadBinding(b, /*allowCssCursorRebind=*/false);
			return;
		}
		const LocalOnlinePadBinding cur = LoadLocalOnlinePadBinding();
		if (cur.explicitlyChosen)
			return;
		uint32 physGcPort = 0u;
		const bool hasPhysGc = nsyshid::GameCubeAdapterDevice::TryDetectFirstConnectedPhysicalPort(physGcPort);
		const auto& im = InputManager::instance();
		const bool hasVpad0 = HasAnyMappedControl(im.get_vpad_controller(0).get());
		bool hasKpad = false;
		uint32_t firstKpadCh = 0u;
		for (size_t ch = 0u; ch < InputManager::kMaxWPADControllers; ++ch)
		{
			if (HasAnyMappedControl(im.get_wpad_controller(ch).get()))
			{
				hasKpad = true;
				firstKpadCh = static_cast<uint32_t>(ch);
				break;
			}
		}
		const auto resolved = ResolveInitialLocalPadSource(
			false, cur.source, cur.gcPort, hasPhysGc, physGcPort, hasVpad0, hasKpad,
			cur.kpadChannel, firstKpadCh);
		LocalOnlinePadBinding next = cur;
		next.source = resolved.source;
		if (resolved.source == LocalPadSource::GameCube)
			next.gcPort = static_cast<uint8_t>(hasPhysGc ? (physGcPort & 7u) : (resolved.gcPort & 7u));
		else if (resolved.source == LocalPadSource::Kpad)
			next.kpadChannel = static_cast<uint8_t>(std::min<uint32_t>(resolved.kpadChannel, 6u));
		StoreLocalOnlinePadBinding(next, /*allowCssCursorRebind=*/false);
	}

	void BumpFilterSnapEpoch() noexcept
	{
		g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
	}

	// 4x10 controller keypad table (shared with LatteOverlay rendering)
	constexpr int kKeypadRows = 4;
	constexpr int kKeypadCols = 10;
	constexpr char kKeypadGrid[kKeypadRows][kKeypadCols] = {
		{ 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P' },
		{ 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', '#' },
		{ 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '1', '2', '3' },
		{ '4', '5', '6', '7', '8', '9', '0', '<', '!', '+' }, // '<'=DEL, '!'=CLR, '+'=OK
	};

	bool IsRoomCodeCharAllowed(char c) noexcept
	{
		return Smash4Online::IsConsonantRulesetCharAllowed(c);
	}

	bool IsKeypadCellEnabled(CodePromptKind kind, int r, int c) noexcept
	{
		if (r < 0 || r >= kKeypadRows || c < 0 || c >= kKeypadCols)
			return false;
		const char ch = kKeypadGrid[r][c];
		return Smash4Online::IsKeypadCharEnabledForPrompt(kind, ch);
	}


	void UpdateKeypadSuggestion(uint8_t scrollMode)
	{
		CodePromptKind kind = CodePromptKind::None;
		std::string text;
		uint32_t curIdx = 0u;
		std::string onlineDir;
		{
			std::lock_guard lk(g_mtx);
			kind = g_codePrompt;
			text = g_keypadText;
			curIdx = g_keypadSuggestIndex;
			onlineDir = g_onlineDir;
		}
		if (kind != CodePromptKind::DirectConnectCode)
		{
			std::lock_guard lk(g_mtx);
			g_keypadSuggestionFull.clear();
			g_keypadGhostSuffix.clear();
			g_keypadSuggestIndex = 0u;
			return;
		}

		std::string full;
		uint32_t newIdx = curIdx;
		std::vector<std::string> refreshedCodes;
		bool hasRefreshedCodes = false;

		if (BrawlOnlineCore::IsAvailable() && g_coreInited)
		{
			const auto acc = BrawlOnlineCore::GetAccountInfo();
			const auto sug = BrawlOnlineCore::RecentCodesSuggest(acc.uid, text, curIdx, scrollMode);
			if (sug.found)
			{
				full = sug.code;
				newIdx = sug.index;
			}
			if (scrollMode == 3u)
			{
				refreshedCodes = BrawlOnlineCore::RecentCodesList(acc.uid);
				hasRefreshedCodes = true;
			}
		}
		else
		{
			std::vector<std::string> codes;
			{
				std::lock_guard lk(g_mtx);
				codes = g_recentCodes;
			}
			if (codes.empty() && !onlineDir.empty())
			{
				codes = Smash4Persistence::LoadDirectCodes(onlineDir, "");
				refreshedCodes = codes;
				hasRefreshedCodes = true;
			}
			std::vector<std::string> matches;
			for (const auto& c : codes)
			{
				if (text.empty() || (c.size() >= text.size() && c.compare(0, text.size(), text) == 0))
					matches.push_back(c);
			}
			if (!matches.empty())
			{
				const uint32_t n = static_cast<uint32_t>(matches.size());
				if (scrollMode == 3u) newIdx = 0u;
				else if (scrollMode == 1u) newIdx = (curIdx + 1u) % n;
				else if (scrollMode == 2u) newIdx = (curIdx + n - 1u) % n;
				else newIdx = std::min(curIdx, n - 1u);
				full = matches[newIdx];
			}
			else
			{
				newIdx = 0u;
			}
		}

		std::string ghost;
		if (!full.empty() && full.size() >= text.size())
		{
			bool prefixMatch = true;
			for (size_t i = 0; i < text.size(); ++i)
			{
				if (std::toupper(static_cast<unsigned char>(full[i])) !=
				    std::toupper(static_cast<unsigned char>(text[i])))
				{
					prefixMatch = false;
					break;
				}
			}
			if (prefixMatch)
				ghost = full.substr(text.size());
		}
		std::lock_guard lk(g_mtx);
		g_keypadSuggestionFull = std::move(full);
		g_keypadGhostSuffix = std::move(ghost);
		g_keypadSuggestIndex = newIdx;
		if (hasRefreshedCodes)
		{
			g_recentCodes = std::move(refreshedCodes);
			g_recentCodeIdx = g_recentCodes.empty() ? 0 : static_cast<int>(std::min<uint32_t>(newIdx, static_cast<uint32_t>(g_recentCodes.size() - 1)));
		}
	}


} // namespace Smash4Online::Detail

namespace Smash4Online
{
	using namespace Detail;

	void OpenCodePrompt(CodePromptKind kind)
	{
		if (kind == CodePromptKind::RoomRulesModal)
		{
			if (g_inNativeRuleFlow.load(std::memory_order_acquire))
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::RoomRulesModal;
				g_codePromptError.clear();
				g_roomRulesTab = 0;
				g_roomRulesCursor = 0;
				g_modalCrossSourceDeduper.Reset();
				BumpFilterSnapEpoch();
				g_pendingCssSfx.store(1u, std::memory_order_release);
				return;
			}
			bool enterNative = false;
			{
				std::lock_guard lk(g_mtx);
				enterNative = g_inRoomSessionMode && g_onCssLive && g_onlineCssSession;
			}
			if (enterNative)
				g_pendingOpenNativeRules.store(true, std::memory_order_release);
			return;
		}
		if (kind == CodePromptKind::RankedPingPopup && g_hasNativePopup)
		{
			uint32_t rttMs = 0u;
			{
				std::lock_guard lk(g_mtx);
				rttMs = g_pingCheckMeasuredMs;
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
			}
			QueueNativePopup(1u, "High Ping (" + std::to_string(rttMs) + " ms)\nPlay anyway?", 0u, NativePopupPurpose::RankedPingCheck);
			return;
		}
		{
			std::lock_guard lk(g_mtx);
			g_codePrompt = kind;
			g_codePromptError.clear();
			g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
			g_resetInputEdgesMask.store(0x07u, std::memory_order_release);
			g_modalCrossSourceDeduper.Reset();
			if (kind == CodePromptKind::WithFriendsMenu)
			{
				g_withFriendsCursor = std::clamp(g_withFriendsCursor, 0, 2);
			}
			else if (kind == CodePromptKind::DirectConnectCode || kind == CodePromptKind::JoinRoomCode || kind == CodePromptKind::RulesetCode)
			{
				g_keypadText.clear();
				g_keypadSuggestionFull.clear();
				g_keypadGhostSuffix.clear();
				g_keypadSuggestIndex = 0u;
				g_keypadRow = 0;
				g_keypadCol = 0;
				if (!IsKeypadCellEnabled(kind, g_keypadRow, g_keypadCol))
				{
					for (int r = 0; r < kKeypadRows; ++r)
					{
						bool found = false;
						for (int c = 0; c < kKeypadCols; ++c)
						{
							if (IsKeypadCellEnabled(kind, r, c))
							{
								g_keypadRow = r;
								g_keypadCol = c;
								found = true;
								break;
							}
						}
						if (found) break;
					}
				}
			}
			else if (kind == CodePromptKind::RankedPingPopup)
			{
				g_pingPopupCursor = 1; // Default to CANCEL
				g_pingPopupGuardFrames = 30;
			}
		}
		if (kind == CodePromptKind::DirectConnectCode)
			UpdateKeypadSuggestion(3u);
	}

	static_assert(static_cast<uint8_t>(CodePromptKind::None) == static_cast<uint8_t>(ClipboardPromptKind::None));
	static_assert(static_cast<uint8_t>(CodePromptKind::DirectConnectCode) == static_cast<uint8_t>(ClipboardPromptKind::DirectConnectCode));
	static_assert(static_cast<uint8_t>(CodePromptKind::JoinRoomCode) == static_cast<uint8_t>(ClipboardPromptKind::JoinRoomCode));
	static_assert(static_cast<uint8_t>(CodePromptKind::RulesetCode) == static_cast<uint8_t>(ClipboardPromptKind::RulesetCode));

	void SetKeypadText(const std::string& text)
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			g_keypadText = SanitizeClipboardForPrompt(g_codePrompt, text, /*isDirectAppend=*/false);
			g_codePromptError.clear();
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadPasteText(const char* raw)
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			const std::string_view sv = raw ? std::string_view(raw) : std::string_view{};
			const std::string clean = SanitizeClipboardForPrompt(g_codePrompt, sv, /*isDirectAppend=*/true);
			if (clean.empty())
			{
				g_codePromptError = "Clipboard has no valid code.";
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return;
			}
			g_keypadText = clean;
			g_codePromptError.clear();
			g_pendingCssSfx.store(1u, std::memory_order_release);
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void SetRoomRulesToast(const std::string& text, int durationSecs)
	{
		const int clampedSecs = std::clamp(durationSecs, 1, 10);
		std::lock_guard lk(g_mtx);
		g_roomRulesToast = text;
		g_roomRulesToastUntil = std::chrono::steady_clock::now() + std::chrono::seconds(clampedSecs);
	}

	namespace
	{
		std::atomic<int64_t> g_clipSavedToastUntilMs{ 0 };
	}

	void TriggerClipSavedToast(int durationSecs) noexcept
	{
		const int clampedSecs = std::clamp(durationSecs, 1, 6);
		const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		g_clipSavedToastUntilMs.store(nowMs + static_cast<int64_t>(clampedSecs) * 1000LL,
		                              std::memory_order_release);
	}

	int64_t GetClipSavedToastRemainingMs() noexcept
	{
		const int64_t untilMs = g_clipSavedToastUntilMs.load(std::memory_order_acquire);
		if (untilMs <= 0)
			return 0;
		const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		return (untilMs > nowMs) ? (untilMs - nowMs) : 0;
	}

	void ToggleCssMultiModOnlyThis()
	{
		if (!BrawlOnlineCore::IsAvailable() || !g_coreInited)
			return;
		BrawlOnlineCore::SearchMode mode = BrawlOnlineCore::SearchMode::Unranked;
		{
			std::lock_guard lk(g_mtx);
			if (g_inRoomSessionMode || g_onlineCssLock || g_state.load(std::memory_order_acquire) == State::Searching)
				return;
			mode = g_activeSearchMode;
		}
		if (mode != BrawlOnlineCore::SearchMode::Unranked && mode != BrawlOnlineCore::SearchMode::Ranked)
			return;
		const auto cur = BrawlOnlineCore::GetMultiModSearchSummary(mode);
		if (!cur.hasAltProfiles || cur.pairedRequeue)
			return;
		const bool nextOnlyThis = !cur.onlyThis;
		if (BrawlOnlineCore::SetMultiModSearchOnlyThis(nextOnlyThis))
		{
			g_pendingCssSfx.store(1u, std::memory_order_release);
			SetRoomRulesToast(
				nextOnlyThis ? "Searching this mod only" : "Searching all ticked mods",
				2);
		}
	}

	void KeypadAppendChar(char raw)
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
			if (g_codePrompt == CodePromptKind::JoinRoomCode)
			{
				if (!Smash4Online::IsJoinRoomCodeCharAllowed(ch))
				{
					g_codePromptError = "Room codes use A-Z (no I, O) and 2-9.";
					return;
				}
				if (g_keypadText.size() < Smash4Online::kJoinRoomCodeMaxLen)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
			}
			else if (g_codePrompt == CodePromptKind::RulesetCode)
			{
				if (!IsRoomCodeCharAllowed(ch))
				{
					g_codePromptError = "Ruleset codes use consonants only (no A, E, I, O, U, Y).";
					return;
				}
				if (g_keypadText.size() < 6u)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
			}
			else if (g_codePrompt == CodePromptKind::DirectConnectCode)
			{
				if (ch == '#' && g_keypadText.find('#') != std::string::npos)
					return;
				if (((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '#') && g_keypadText.size() < 10u)
				{
					g_keypadText.push_back(ch);
					g_codePromptError.clear();
				}
				isDirect = true;
			}
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadBackspace()
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			if (!g_keypadText.empty())
			{
				g_keypadText.pop_back();
				g_codePromptError.clear();
			}
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void KeypadClear()
	{
		bool isDirect = false;
		{
			std::lock_guard lk(g_mtx);
			g_keypadText.clear();
			g_codePromptError.clear();
			isDirect = (g_codePrompt == CodePromptKind::DirectConnectCode);
		}
		if (isDirect)
			UpdateKeypadSuggestion(3u);
	}

	void AcceptKeypadSuggestion()
	{
		bool accepted = false;
		{
			std::lock_guard lk(g_mtx);
			if (g_codePrompt == CodePromptKind::DirectConnectCode && !g_keypadSuggestionFull.empty())
			{
				g_keypadText = g_keypadSuggestionFull;
				g_codePromptError.clear();
				accepted = true;
			}
		}
		if (accepted)
		{
			UpdateKeypadSuggestion(3u);
			g_pendingCssSfx.store(1u, std::memory_order_release);
		}
	}

	void CycleKeypadSuggestion(int delta)
	{
		UpdateKeypadSuggestion(delta >= 0 ? 1u : 2u);
	}


	void ChooseWithFriendsOption(int optionIndex)
	{
		if (MaybePromptMaintenanceIfBlocked(/*allowRefresh=*/true))
		{
			std::lock_guard lk(g_mtx);
			ArmModalCloseDrainIfPromptOpenLocked();
			g_codePrompt = CodePromptKind::None;
			g_codePromptError.clear();
			g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
			return;
		}
		if (optionIndex == 0)
		{
			// Direct 1v1 (docs/game-code.md §6 & rooms.md §1 #2-3):
			// Jump straight into Direct 1v1 CSS in IDLE (player picks character -> presses START for keypad),
			// unless CEMU_BRAWL_ONLINE_DIRECT_CODE is explicitly set for automation.
			std::string envCode;
			if (const char* dc = std::getenv("CEMU_BRAWL_ONLINE_DIRECT_CODE"); dc && dc[0])
				envCode = dc;
			{
				std::lock_guard lk(g_mtx);
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_roomLocalReady = false;
				g_inRoomSessionMode = false;
				g_inTwosPartyMode = false;
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Direct;
				g_activeConnectCode = envCode;
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
				g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
			}
			EnsureBrawlOnlineCoreInit();
			BrawlOnlineCore::SetDirectSearchOptions(2u, false, 0xFFu);
			UpdateOnlineCssMsbtOverrides();
			SaveOfflineRulesIfNeeded();
			WriteBE32(kVaGlobalModeId, 0x01u);
			if (!envCode.empty())
				StartMatchmaking(BrawlOnlineCore::SearchMode::Direct, envCode);
			ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends -> Direct 1v1 -> jumping to Direct CSS (idle={})",
				envCode.empty() ? 1 : 0);
		}
		else if (optionIndex == 1)
		{
			// Fail closed before jumping to 4-Panel Room CSS if unauthenticated (report-60):
			// never open an editable ghost Room CSS when SM4M will reject with status=auth_required.
			if (IsForGloryMode() && BrawlOnlineCore::IsAvailable() && g_coreInited &&
			    !BrawlOnlineCore::GetAccountInfo().loggedIn)
			{
				const std::string authMsg = "Sign in via the 4Glory launcher to play online.";
				{
					std::lock_guard lk(g_mtx);
					g_codePromptError = authMsg;
				}
				QueueNativePopup(0u, authMsg, 0u, NativePopupPurpose::OnlineMenuNotice);
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends -> Create Room blocked (not signed in)");
				return;
			}
			// Create Room -> open 4-Panel Room CSS immediately & post ROOM_CREATE (public, slots 1-2 open, 3-4 closed)
			{
				std::lock_guard lk(g_mtx);
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
				g_cssSceneThis = 0u;
				ClearCssLumenWidgetCachesAndPickerLocked();
				g_cssLastPanelOccMask = 0xFFu;
				g_cssLastPanelClosedMask = 0xFFu;
				g_cssLastPanelHidePromptMask = 0xFFu;
				g_cssLastPanelWinVisMask = 0xFFu;
				g_cssLast1v1HideP2 = -1;
				g_cssLastRoomLockSig = 0u;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_inRoomSessionMode = true;
				g_returningFromRoomMatch = false;
				g_inTwosPartyMode = false;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				ResetRoomRulesOverridesLocked();
				g_lastCommittedPanel.fill({});
				g_cssBoundLumenTexts.clear();
				g_cssReadyBannerShown = false;
				g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
			}
			SaveOfflineRulesIfNeeded();
			WriteBE32(kVaGlobalModeId, 0x01u);
			RoomCreate(true, false);
			UpdateOnlineCssMsbtOverrides();
			ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] With Friends -> Create Room -> jumping immediately to 4-Panel Room CSS");
		}
		else if (optionIndex == 2)
		{
			// Join Room -> 4-letter Room Code controller keypad (BCDFGHJKLMNPQRSTVWXZ only, no vowels/Y)
			{
				std::lock_guard lk(g_mtx);
				g_inTwosPartyMode = false;
				g_keypadOpenedFromCss = false;
			}
			OpenCodePrompt(CodePromptKind::JoinRoomCode);
		}
	}

	void SubmitCodePrompt(const std::string& code)
	{
		CodePromptKind kind = CodePromptKind::None;
		bool alreadyOnCss = false;
		bool wasInRoom = false;
		{
			std::lock_guard lk(g_mtx);
			kind = g_codePrompt;
			alreadyOnCss = g_onCssLive && g_onlineCssSession;
			wasInRoom = g_inRoomSessionMode;
		}
		if (code.empty())
		{
			std::lock_guard lk(g_mtx);
			g_codePromptError = (kind == CodePromptKind::JoinRoomCode) ? "Enter a 6-character room code."
				: ((kind == CodePromptKind::RulesetCode) ? "Enter a 6-letter ruleset code." : "Enter a connect code (e.g. ABCD#123).");
			return;
		}
		if (kind == CodePromptKind::DirectConnectCode)
		{
			if (MaybePromptMaintenanceIfBlocked(/*allowRefresh=*/true))
			{
				std::lock_guard lk(g_mtx);
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
				return;
			}
			auto norm = BrawlOnlineCore::NormalizeConnectCode(code);
			if (!norm.has_value())
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = "Invalid connect code (use e.g. ABCD#123).";
				return;
			}
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				const auto acc = BrawlOnlineCore::GetAccountInfo();
				BrawlOnlineCore::RecentCodesAdd(acc.uid, *norm);
				auto list = BrawlOnlineCore::RecentCodesList(acc.uid);
				std::lock_guard lk(g_mtx);
				g_recentCodes = std::move(list);
				g_recentCodeIdx = 0;
			}
			else
			{
				std::string onlineDir;
				std::vector<std::string> codesCopy;
				{
					std::lock_guard lk(g_mtx);
					PushRecentCodeLocked(*norm);
					onlineDir = g_onlineDir;
					codesCopy = g_recentCodes;
				}
				if (!onlineDir.empty())
					(void)Smash4Persistence::SaveDirectCodes(onlineDir, "", codesCopy);
			}
			{
				std::lock_guard lk(g_mtx);
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_keypadSuggestionFull.clear();
				g_keypadGhostSuffix.clear();
				g_inRoomSessionMode = false;
				g_onlineCssSession = true;
				g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
			}
			SaveOfflineRulesIfNeeded();
			WriteBE32(kVaGlobalModeId, 0x01u);
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Submitted Direct Connect Code '{}' -> searching (onCss={})", *norm, alreadyOnCss ? 1 : 0);
			StartMatchmaking(BrawlOnlineCore::SearchMode::Direct, *norm);
			if (!alreadyOnCss)
				ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
		}
		else if (kind == CodePromptKind::JoinRoomCode)
		{
			if (MaybePromptMaintenanceIfBlocked(/*allowRefresh=*/true))
			{
				std::lock_guard lk(g_mtx);
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
				return;
			}
			if (IsForGloryMode() && BrawlOnlineCore::IsAvailable() && g_coreInited &&
			    !BrawlOnlineCore::GetAccountInfo().loggedIn)
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = "Sign in via the 4Glory launcher to play online.";
				cemuLog_log(LogType::Force, "[Smash4OnlineUI] Join Room '{}' blocked (not signed in)", code);
				return;
			}
			std::string err;
			if (!BrawlOnlineCore::RoomJoin(code, &err))
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = err.empty() ? "Room not found." : err;
				return;
			}
			const bool needRebuild = !alreadyOnCss || !wasInRoom;
			{
				std::lock_guard lk(g_mtx);
				g_deferredQueue.Clear();
				ArmModalCloseDrainIfPromptOpenLocked();
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
				g_roomLocalReady = false;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_inRoomSessionMode = true;
				g_returningFromRoomMatch = false;
				g_onlineCssSession = true;
				ResetRoomRulesOverridesLocked();
				g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
				if (needRebuild)
				{
					g_onCssLive = false;
					g_cssSceneThis = 0u;
					ClearCssLumenWidgetCachesAndPickerLocked();
					g_cssLastPanelOccMask = 0xFFu;
					g_cssLastPanelClosedMask = 0xFFu;
					g_cssLastPanelHidePromptMask = 0xFFu;
					g_cssLastPanelWinVisMask = 0xFFu;
					g_cssLast1v1HideP2 = -1;
					g_cssLastRoomLockSig = 0u;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					g_lastCommittedPanel.fill({});
					g_cssReadyBannerShown = false;
				}
			}
			SaveOfflineRulesIfNeeded();
			WriteBE32(kVaGlobalModeId, 0x01u);
			UpdateOnlineCssMsbtOverrides();
			cemuLog_log(LogType::Force, "[Smash4OnlineUI] Submitted Join Room Code '{}' -> joining room (rebuildCss={})", code, needRebuild ? 1 : 0);
			if (needRebuild)
				ArmPendingOnlineCssReplace(kVaMeleeLocalSeqSceneName);
		}
		else if (kind == CodePromptKind::RulesetCode)
		{
			std::string norm;
			norm.reserve(code.size());
			for (char raw : code)
			{
				const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
				if (!IsRoomCodeCharAllowed(ch))
				{
					std::lock_guard lk(g_mtx);
					g_codePromptError = "Ruleset codes use consonants only (no A, E, I, O, U, Y).";
					return;
				}
				norm.push_back(ch);
			}
			if (norm.size() != 6u)
			{
				std::lock_guard lk(g_mtx);
				g_codePromptError = "Enter a 6-letter consonant ruleset code.";
				return;
			}
			bool ok = false;
			if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				ok = BrawlOnlineCore::RoomSetRuleset(norm);
			if (!ok)
			{
				std::string errMsg = "Invalid or rejected ruleset code.";
				if (BrawlOnlineCore::IsAvailable() && g_coreInited)
				{
					const auto rm = BrawlOnlineCore::GetRoomSnapshot();
					if (!rm.rulesError.empty())
						errMsg = rm.rulesError;
				}
				std::lock_guard lk(g_mtx);
				g_codePromptError = errMsg;
				g_pendingCssSfx.store(3u, std::memory_order_release);
				return;
			}
			g_pendingCssSfx.store(1u, std::memory_order_release);
			OpenCodePrompt(CodePromptKind::RoomRulesModal);
		}
	}

	void CancelCodePrompt()
	{
		std::lock_guard lk(g_mtx);
		ArmModalCloseDrainIfPromptOpenLocked();
		g_codePrompt = CodePromptKind::None;
		g_codePromptError.clear();
		g_modalCrossSourceDeduper.Reset();
		g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
	}


	namespace
	{
		constexpr uint32_t kMenuBtnA     = 0x8000u;
		constexpr uint32_t kMenuBtnB     = 0x4000u;
		constexpr uint32_t kMenuBtnX     = 0x2000u;
		constexpr uint32_t kMenuBtnY     = 0x1000u;
		constexpr uint32_t kMenuBtnLeft  = 0x0800u;
		constexpr uint32_t kMenuBtnRight = 0x0400u;
		constexpr uint32_t kMenuBtnUp    = 0x0200u;
		constexpr uint32_t kMenuBtnDown  = 0x0100u;
		constexpr uint32_t kMenuBtnZL    = 0x0080u;
		constexpr uint32_t kMenuBtnZR    = 0x0040u;
		constexpr uint32_t kMenuBtnL     = 0x0020u;
		constexpr uint32_t kMenuBtnR     = 0x0010u;
		constexpr uint32_t kMenuBtnPlus  = 0x0008u;
		constexpr uint32_t kMenuBtnMinus = 0x0004u;

		uint32_t ProButtonsToCanonical(uint32_t p) noexcept
		{
			uint32_t v = 0u;
			if (p & 0x0010u) v |= kMenuBtnA;
			if (p & 0x0040u) v |= kMenuBtnB;
			if (p & 0x0008u) v |= kMenuBtnX;
			if (p & 0x0020u) v |= kMenuBtnY;
			if (p & 0x2000u) v |= kMenuBtnL;
			if (p & 0x0200u) v |= kMenuBtnR;
			if (p & 0x0080u) v |= kMenuBtnZL;
			if (p & 0x0004u) v |= kMenuBtnZR;
			if (p & 0x0400u) v |= kMenuBtnPlus;
			if (p & 0x1000u) v |= kMenuBtnMinus;
			if (p & 0x0001u) v |= kMenuBtnUp;
			if (p & 0x4000u) v |= kMenuBtnDown;
			if (p & 0x0002u) v |= kMenuBtnLeft;
			if (p & 0x8000u) v |= kMenuBtnRight;
			return v;
		}

		uint32_t CanonicalToProButtons(uint32_t v) noexcept
		{
			uint32_t p = 0u;
			if (v & kMenuBtnA)     p |= 0x0010u;
			if (v & kMenuBtnB)     p |= 0x0040u;
			if (v & kMenuBtnX)     p |= 0x0008u;
			if (v & kMenuBtnY)     p |= 0x0020u;
			if (v & kMenuBtnL)     p |= 0x2000u;
			if (v & kMenuBtnR)     p |= 0x0200u;
			if (v & kMenuBtnZL)    p |= 0x0080u;
			if (v & kMenuBtnZR)    p |= 0x0004u;
			if (v & kMenuBtnPlus)  p |= 0x0400u;
			if (v & kMenuBtnMinus) p |= 0x1000u;
			if (v & kMenuBtnUp)    p |= 0x0001u;
			if (v & kMenuBtnDown)  p |= 0x4000u;
			if (v & kMenuBtnLeft)  p |= 0x0002u;
			if (v & kMenuBtnRight) p |= 0x8000u;
			return p;
		}

		bool IsWiimoteCoreOrFreestyleDevType(uint8_t devType) noexcept
		{
			return devType == kWAPDevCore || devType == kWAPDevMPLS ||
			       devType == kWAPDevFreestyle || devType == kWAPDevMPLSFreeStyle;
		}

		uint32_t WiimoteButtonsToCanonical(uint32_t w, uint8_t devType) noexcept
		{
			const bool isFreestyle = (devType == kWAPDevFreestyle || devType == kWAPDevMPLSFreeStyle);
			uint32_t v = 0u;
			if (isFreestyle)
			{
				if (w & kWPADButton_A)     v |= kMenuBtnA;
				if (w & kWPADButton_B)     v |= kMenuBtnB;
				if (w & kWPADButton_C)     v |= kMenuBtnX;
				if (w & kWPADButton_2)     v |= kMenuBtnY;
				if (w & kWPADButton_Z)     v |= kMenuBtnL;
				if (w & kWPADButton_1)     v |= kMenuBtnZR;
				if (w & kWPADButton_Plus)  v |= kMenuBtnPlus;
				if (w & kWPADButton_Minus) v |= kMenuBtnMinus;
				if (w & kWPADButton_Up)    v |= kMenuBtnUp;
				if (w & kWPADButton_Down)  v |= kMenuBtnDown;
				if (w & kWPADButton_Left)  v |= kMenuBtnLeft;
				if (w & kWPADButton_Right) v |= kMenuBtnRight;
			}
			else
			{
				// Sideways Wiimote: 2=Confirm/A, 1=Back/B, B=L, A=ZR, D-pad rotated 90 deg CCW
				if (w & kWPADButton_2)     v |= kMenuBtnA;
				if (w & kWPADButton_1)     v |= kMenuBtnB;
				if (w & kWPADButton_B)     v |= kMenuBtnL;
				if (w & kWPADButton_A)     v |= kMenuBtnZR;
				if (w & kWPADButton_Plus)  v |= kMenuBtnPlus;
				if (w & kWPADButton_Minus) v |= kMenuBtnMinus;
				if (w & kWPADButton_Right) v |= kMenuBtnUp;
				if (w & kWPADButton_Left)  v |= kMenuBtnDown;
				if (w & kWPADButton_Up)    v |= kMenuBtnLeft;
				if (w & kWPADButton_Down)  v |= kMenuBtnRight;
			}
			return v;
		}

		uint32_t CanonicalToWiimoteButtons(uint32_t v, uint8_t devType) noexcept
		{
			const bool isFreestyle = (devType == kWAPDevFreestyle || devType == kWAPDevMPLSFreeStyle);
			uint32_t w = 0u;
			if (isFreestyle)
			{
				if (v & kMenuBtnA)     w |= kWPADButton_A;
				if (v & kMenuBtnB)     w |= kWPADButton_B;
				if (v & kMenuBtnX)     w |= kWPADButton_C;
				if (v & kMenuBtnY)     w |= kWPADButton_2;
				if (v & kMenuBtnL)     w |= kWPADButton_Z;
				if (v & kMenuBtnZR)    w |= kWPADButton_1;
				if (v & kMenuBtnPlus)  w |= kWPADButton_Plus;
				if (v & kMenuBtnMinus) w |= kWPADButton_Minus;
				if (v & kMenuBtnUp)    w |= kWPADButton_Up;
				if (v & kMenuBtnDown)  w |= kWPADButton_Down;
				if (v & kMenuBtnLeft)  w |= kWPADButton_Left;
				if (v & kMenuBtnRight) w |= kWPADButton_Right;
			}
			else
			{
				if (v & kMenuBtnA)     w |= kWPADButton_2;
				if (v & kMenuBtnB)     w |= kWPADButton_1;
				if (v & kMenuBtnL)     w |= kWPADButton_B;
				if (v & kMenuBtnZR)    w |= kWPADButton_A;
				if (v & kMenuBtnPlus)  w |= kWPADButton_Plus;
				if (v & kMenuBtnMinus) w |= kWPADButton_Minus;
				if (v & kMenuBtnUp)    w |= kWPADButton_Right;
				if (v & kMenuBtnDown)  w |= kWPADButton_Left;
				if (v & kMenuBtnLeft)  w |= kWPADButton_Up;
				if (v & kMenuBtnRight) w |= kWPADButton_Down;
			}
			return w;
		}

		uint32_t GcButtonsToCanonical(uint16_t b) noexcept
		{
			uint32_t v = 0u;
			if (b & GameCube::BTN_A)     v |= kMenuBtnA;
			if (b & GameCube::BTN_B)     v |= kMenuBtnB;
			if (b & GameCube::BTN_X)     v |= kMenuBtnX;
			if (b & GameCube::BTN_Y)     v |= kMenuBtnY;
			if (b & GameCube::BTN_L)     v |= kMenuBtnL;
			if (b & GameCube::BTN_R)     v |= kMenuBtnR;
			if (b & GameCube::BTN_Z)     v |= kMenuBtnZR;
			if (b & GameCube::BTN_START) v |= kMenuBtnPlus;
			if (b & GameCube::BTN_UP)    v |= kMenuBtnUp;
			if (b & GameCube::BTN_DOWN)  v |= kMenuBtnDown;
			if (b & GameCube::BTN_LEFT)  v |= kMenuBtnLeft;
			if (b & GameCube::BTN_RIGHT) v |= kMenuBtnRight;
			return v;
		}

		uint32_t GcPadToCanonicalInMatch(const GameCube::PadStatus& pad) noexcept
		{
			uint32_t v = GcButtonsToCanonical(pad.buttons);
			if (pad.triggerL >= kGcLrasTriggerThreshold)
				v |= kMenuBtnL;
			if (pad.triggerR >= kGcLrasTriggerThreshold)
				v |= kMenuBtnR;
			return v;
		}

		uint16_t CanonicalToGcButtons(uint32_t v) noexcept
		{
			uint16_t b = 0u;
			if (v & kMenuBtnA)     b |= GameCube::BTN_A;
			if (v & kMenuBtnB)     b |= GameCube::BTN_B;
			if (v & kMenuBtnX)     b |= GameCube::BTN_X;
			if (v & kMenuBtnY)     b |= GameCube::BTN_Y;
			if (v & kMenuBtnL)     b |= GameCube::BTN_L;
			if (v & kMenuBtnR)     b |= GameCube::BTN_R;
			if (v & (kMenuBtnZR | kMenuBtnZL)) b |= GameCube::BTN_Z;
			if (v & kMenuBtnPlus)  b |= GameCube::BTN_START;
			if (v & kMenuBtnUp)    b |= GameCube::BTN_UP;
			if (v & kMenuBtnDown)  b |= GameCube::BTN_DOWN;
			if (v & kMenuBtnLeft)  b |= GameCube::BTN_LEFT;
			if (v & kMenuBtnRight) b |= GameCube::BTN_RIGHT;
			return b;
		}

		bool HasActiveCanonicalInput(uint32_t hold, float lx, float ly, float rx, float ry) noexcept
		{
			return hold != 0u || std::fabs(lx) >= 0.35f || std::fabs(ly) >= 0.35f ||
			       std::fabs(rx) >= 0.35f || std::fabs(ry) >= 0.35f;
		}

		// Per-source / per-port rising-edge & stick-motion-delta trackers so static held buttons
		// or tilted sticks on a stuck secondary controller can never steal ownership or refresh
		// activePadLastActiveFrame / deadlock P1 on Online CSS, Modals, or Practice.
		std::mutex g_padEdgeTrackerMtx;
		std::array<OnlinePadEdgeTracker, 2> g_vpadEdgeTracker{};
		std::array<OnlinePadEdgeTracker, 7> g_kpadEdgeTracker{};
		std::array<OnlinePadEdgeTracker, 8> g_gcEdgeTracker{};
		std::atomic<uint8_t> g_activeDeltaPhysicalGcInputMask{ 0u };

		OnlinePadActivitySample ObserveCanonicalPadActivity(LocalPadSource src, int channelOrGcPort,
		                                                    uint32_t hold, float lx, float ly, float rx, float ry) noexcept
		{
			std::lock_guard lk(g_padEdgeTrackerMtx);
			if (src == LocalPadSource::Vpad)
			{
				const size_t idx = (channelOrGcPort >= 0 && channelOrGcPort < 2) ? static_cast<size_t>(channelOrGcPort) : 0u;
				return g_vpadEdgeTracker[idx].ObserveCanonical(hold, lx, ly, rx, ry);
			}
			if (src == LocalPadSource::Kpad)
			{
				const size_t idx = (channelOrGcPort >= 0 && channelOrGcPort < 7) ? static_cast<size_t>(channelOrGcPort) : 0u;
				return g_kpadEdgeTracker[idx].ObserveCanonical(hold, lx, ly, rx, ry);
			}
			const size_t idx = (channelOrGcPort >= 0 && channelOrGcPort < 8) ? static_cast<size_t>(channelOrGcPort) : 0u;
			return g_gcEdgeTracker[idx].ObserveCanonical(hold, lx, ly, rx, ry);
		}

		OnlinePadActivitySample ObserveGcPadActivity(uint32_t globalPort, const GameCube::PadStatus& pad) noexcept
		{
			if (globalPort >= 8u)
				return {};
			std::lock_guard lk(g_padEdgeTrackerMtx);
			return g_gcEdgeTracker[globalPort].ObserveGc(
				pad.IsConnected(), pad.buttons,
				pad.stickX, pad.stickY, pad.cStickX, pad.cStickY,
				pad.triggerL, pad.triggerR);
		}

		bool FilterCanonicalMenuInput(LocalPadSource src, int channelOrGcPort,
		                              uint32_t& hold, uint32_t& trig, uint32_t& release,
		                              float& lx, float& ly, float& rx, float& ry,
		                              const MenuFilterSnapshot* preSnap = nullptr,
		                              bool allowSourceSwitch = true,
		                              const OnlinePadActivitySample* preObservedAct = nullptr)
		{
			if (!g_enabled.load(std::memory_order_relaxed))
				return false;
			const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
			const State curState = MatchLifecyclePhaseToState(curPhase);
			if (Smash4Spectate::IsRoomWatchMode())
			{
				CloseCssMiiSpecialsPickerIfOpen();
				// During in-process RoomWatch: neutralize all live host inputs to the guest.
				// Unified 0.5s Hold-B exit across WUP-028 GC adapters and all mapped controllers
				// is handled in Smash4SpectateOverlay::RenderSpectateOverlay via DetectRoomWatchHoldBExit.
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
			if (curPhase == MatchLifecyclePhase::LaunchingMatch)
			{
				CloseCssMiiSpecialsPickerIfOpen();
				// Neutralize all live host inputs while MeleeScene loads (RestoreBaseSnapshot through
				// MeleePause::State_Unpaused tick 12) BEFORE touching g_activeLocalSource so button presses
				// or stick drift during stage load never leak host controller source transitions or inputs
				// into FighterControlModule before Frame-0 Rollback engages.
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
			if (curPhase == MatchLifecyclePhase::ReturningToCss ||
			    curPhase == MatchLifecyclePhase::MatchEndedPendingExit ||
			    curPhase == MatchLifecyclePhase::ViewingResults ||
			    ShouldBlockCanonicalInputForMeleeScene(
			        curPhase,
			        g_inMeleeScene.load(std::memory_order_acquire),
			        g_inPracticeQueue.load(std::memory_order_acquire)))
			{
				CloseCssMiiSpecialsPickerIfOpen();
				if (curPhase == MatchLifecyclePhase::ReturningToCss)
					Rollback::ResetActiveMappedShoulderRouting();
				if (curPhase != MatchLifecyclePhase::ViewingResults)
					Rollback::SetLastLocalMappedVpadHold(0u);
				// Hard-guard ReturningToCss, MatchEndedPendingExit, ViewingResults, and MeleeScene:
				// NEVER mutate g_activeLocalSource or route CSS/menu inputs into StartMatchmaking;
				// allow local controller presses straight into retail MeleeViewResultScene during ViewingResults.
				return false;
			}
			const bool inStageStrike = (curPhase == MatchLifecyclePhase::StageStriking) || g_inOnlineStageStrike.load(std::memory_order_acquire);
			const int clampedPortOrCh = std::max(channelOrGcPort, 0);
			const uint64_t bootFrameNow = Rollback::GetBootSwapCount();
			const OnlinePadActivitySample act = preObservedAct
				? *preObservedAct
				: ObserveCanonicalPadActivity(src, clampedPortOrCh, hold, lx, ly, rx, ry);
			if (curPhase == MatchLifecyclePhase::InMatchActive)
			{
				CloseCssMiiSpecialsPickerIfOpen();
				// Never hijack active local pad mid-match from a bumped secondary controller (P4).
				const LocalOnlinePadBinding curB = LoadLocalOnlinePadBinding();
				const bool matchesActive =
					(curB.source == src) &&
					((src == LocalPadSource::GameCube)
						? (static_cast<uint32_t>(clampedPortOrCh) == curB.gcPort)
						: ((src == LocalPadSource::Kpad)
							? (static_cast<uint32_t>(clampedPortOrCh) == curB.kpadChannel)
							: (static_cast<uint32_t>(clampedPortOrCh) == curB.vpadChannel)));
				if (matchesActive)
				{
					g_lastInMatchVpadHold.store(hold, std::memory_order_relaxed);
					g_lastPrimaryHoldCanonical.store(hold, std::memory_order_relaxed);
					if (act.activeDelta)
						g_localOnlinePadState.activePadLastActiveFrame.store(bootFrameNow, std::memory_order_release);
					const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
					const bool plusNow = (hold & kMenuBtnPlus) != 0u;
					const bool plusEdge = plusNow && !g_prevInMatchPlus[srcIdx];
					g_prevInMatchPlus[srcIdx] = plusNow;
					if (plusEdge)
					{
						bool pauseOn = false;
						bool rankedNow = false;
						{
							std::lock_guard lk(g_mtx);
							pauseOn = g_activeSetup.pauseEnabled;
							rankedNow = g_activeSetup.rankedMode || (g_activeHandover.mode == BrawlOnlineCore::SearchMode::Ranked);
						}
						if (ShouldShowPauseQuitHintForMatch(rankedNow, pauseOn))
							g_pauseQuitHintFrames.store(180, std::memory_order_release);
					}
				}
				return false;
			}
			if (allowSourceSwitch && !inStageStrike && act.activeDelta)
			{
				LocalOnlinePadBinding curB = LoadLocalOnlinePadBinding();
				const bool samePad =
					(curB.source == src) &&
					((src == LocalPadSource::GameCube)
						? (static_cast<uint32_t>(clampedPortOrCh) == curB.gcPort)
						: ((src == LocalPadSource::Kpad)
							? (static_cast<uint32_t>(clampedPortOrCh) == curB.kpadChannel)
							: (static_cast<uint32_t>(clampedPortOrCh) == curB.vpadChannel)));
				if (samePad)
				{
					if (!curB.explicitlyChosen)
					{
						curB.explicitlyChosen = true;
						StoreLocalOnlinePadBinding(curB, /*allowCssCursorRebind=*/false);
					}
					g_localOnlinePadState.activePadLastActiveFrame.store(bootFrameNow, std::memory_order_release);
				}
				else
				{
					const bool onOnlineCssNow = preSnap ? preSnap->onlineCssSession : SnapshotMenuFilterState(curState).onlineCssSession;
					const bool gcActiveNow = (curB.source == LocalPadSource::GameCube) &&
					                         ((g_activeDeltaPhysicalGcInputMask.load(std::memory_order_acquire) & (1u << curB.gcPort)) != 0u);
					const uint64_t lastActF = g_localOnlinePadState.activePadLastActiveFrame.load(std::memory_order_acquire);
					const bool allowSwitchNow = !onOnlineCssNow
						? (!gcActiveNow)
						: CanSwitchOnlineActivePad(true, gcActiveNow, bootFrameNow, lastActF, act.digitalRisingEdge);
					if (allowSwitchNow)
					{
						LocalOnlinePadBinding nextB = curB;
						nextB.source = src;
						if (src == LocalPadSource::GameCube && clampedPortOrCh < 8)
							nextB.gcPort = static_cast<uint8_t>(clampedPortOrCh);
						else if (src == LocalPadSource::Kpad && clampedPortOrCh < 7)
							nextB.kpadChannel = static_cast<uint8_t>(clampedPortOrCh);
						else if (src == LocalPadSource::Vpad && clampedPortOrCh < 2)
							nextB.vpadChannel = static_cast<uint8_t>(clampedPortOrCh);
						nextB.explicitlyChosen = true;
						StoreLocalOnlinePadBinding(nextB, /*allowCssCursorRebind=*/onOnlineCssNow);
						g_localOnlinePadState.activePadLastActiveFrame.store(bootFrameNow, std::memory_order_release);
					}
				}
			}

			constexpr uint32_t kBtnA     = kMenuBtnA;
			constexpr uint32_t kBtnB     = kMenuBtnB;
			constexpr uint32_t kBtnX     = kMenuBtnX;
			constexpr uint32_t kBtnY     = kMenuBtnY;
			constexpr uint32_t kBtnLeft  = kMenuBtnLeft;
			constexpr uint32_t kBtnRight = kMenuBtnRight;
			constexpr uint32_t kBtnUp    = kMenuBtnUp;
			constexpr uint32_t kBtnDown  = kMenuBtnDown;
			constexpr uint32_t kBtnZL    = kMenuBtnZL;
			constexpr uint32_t kBtnZR    = kMenuBtnZR;
			constexpr uint32_t kBtnL     = kMenuBtnL;
			constexpr uint32_t kBtnR     = kMenuBtnR;
			constexpr uint32_t kBtnPlus  = kMenuBtnPlus;
			constexpr uint32_t kBtnMinus = kMenuBtnMinus;
			(void)kBtnY;

			// While waiting in Online Training (PracticeScene) during Unranked/Ranked search:
			// allow full fighter control, swallow START/+ so native Pause never opens, and cancel
			// only on a deliberate continuous Hold START (>= 36 frames = 0.60s) once initial entry
			// START has been released (brief START taps never exit).
			if (g_inPracticeQueue.load(std::memory_order_acquire))
			{
				CloseCssMiiSpecialsPickerIfOpen();
				const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
				auto& st = g_srcInput[srcIdx];
				const uint64_t frameNow = Rollback::GetBootSwapCount();
				const bool newFrame = (frameNow != st.lastTickFrame);
				if (newFrame)
				{
					st.lastTickFrame = frameNow;
					const int prevMaxHold = g_practiceCancelHoldFrames.load(std::memory_order_acquire);
					const bool cancelled = EvaluatePracticeCancelStart(
						(hold & kBtnPlus) != 0u, st.practiceWaitStartRelease, st.practiceCancelHoldFrames);
					if (cancelled)
					{
						st.practiceBlockCssStart = (hold & kBtnPlus) != 0u;
						g_practiceCancelHoldFrames.store(0, std::memory_order_release);
						const auto cue = EvaluatePracticeCancelHoldSfx(prevMaxHold, 0, true);
						if (cue.shouldPlay)
							g_practiceCancelSfx.Enqueue(cue.seCode, cue.pitchCents);
						if (g_waitingRoomState.isRoomWaiting.load(std::memory_order_acquire))
							ExitRoomWaitingRoomToCss();
						else
							CancelMatchmaking();
					}
					else
					{
						int maxHold = 0;
						for (const auto& s : g_srcInput)
						{
							if (s.practiceCancelHoldFrames > maxHold)
								maxHold = s.practiceCancelHoldFrames;
						}
						g_practiceCancelHoldFrames.store(maxHold, std::memory_order_release);
						if (maxHold == 0)
						{
							g_practiceCancelSfx.Clear();
						}
						else
						{
							const auto cue = EvaluatePracticeCancelHoldSfx(prevMaxHold, maxHold, false);
							if (cue.shouldPlay)
								g_practiceCancelSfx.Enqueue(cue.seCode, cue.pitchCents);
						}
					}
				}
				if ((hold | trig | release) & kBtnPlus)
				{
					hold &= ~kBtnPlus;
					trig &= ~kBtnPlus;
					release &= ~kBtnPlus;
					return true;
				}
				return false;
			}

			// While on native StageSelectScene (Direct 1v1, Rooms, or Ranked SSS):
			// strictly enforce single-local-cursor ownership so zero secondary controllers or ports
			// can hijack or fight over the local cursor; strip B-cancel, and in anyonePicks
			// intercept START/+ rising edge for the seeded random stage pool.
			if (inStageStrike)
			{
				CloseCssMiiSpecialsPickerIfOpen();
				LocalPadSource lockedSrc = static_cast<LocalPadSource>(g_sssLockedPadSource.load(std::memory_order_acquire));
				uint32_t lockedGc = g_sssLockedGcPort.load(std::memory_order_acquire) & 7u;
				uint32_t lockedKpad = std::min<uint32_t>(g_sssLockedKpadChannel.load(std::memory_order_acquire), 6u);
				uint32_t lockedVpad = g_sssLockedVpadChannel.load(std::memory_order_acquire) & 1u;
				if (allowSourceSwitch && !g_localSourceExplicitlyChosen.load(std::memory_order_acquire) && hold != 0u)
				{
					const bool differs =
						(src != lockedSrc) ||
						(src == LocalPadSource::GameCube && static_cast<uint32_t>(clampedPortOrCh) != lockedGc) ||
						(src == LocalPadSource::Kpad && static_cast<uint32_t>(clampedPortOrCh) != lockedKpad) ||
						(src == LocalPadSource::Vpad && static_cast<uint32_t>(clampedPortOrCh) != lockedVpad);
					if (differs)
					{
						LocalOnlinePadBinding promoted = LoadLocalOnlinePadBinding();
						promoted.source = src;
						if (src == LocalPadSource::GameCube && clampedPortOrCh < 8)
							promoted.gcPort = static_cast<uint8_t>(clampedPortOrCh);
						else if (src == LocalPadSource::Kpad && clampedPortOrCh < 7)
							promoted.kpadChannel = static_cast<uint8_t>(clampedPortOrCh);
						else if (src == LocalPadSource::Vpad && clampedPortOrCh < 2)
							promoted.vpadChannel = static_cast<uint8_t>(clampedPortOrCh);
						promoted.explicitlyChosen = true;
						StoreLocalOnlinePadBinding(promoted, /*allowCssCursorRebind=*/false);
						g_sssLockedPadSource.store(static_cast<uint8_t>(promoted.source), std::memory_order_release);
						g_sssLockedGcPort.store(static_cast<uint32_t>(promoted.gcPort), std::memory_order_release);
						g_sssLockedKpadChannel.store(static_cast<uint32_t>(promoted.kpadChannel), std::memory_order_release);
						g_sssLockedVpadChannel.store(static_cast<uint32_t>(promoted.vpadChannel), std::memory_order_release);
						lockedSrc = promoted.source;
						lockedGc = promoted.gcPort;
						lockedKpad = promoted.kpadChannel;
						lockedVpad = promoted.vpadChannel;
					}
				}
				const bool anyonePicks = g_sssAnyonePicksActive.load(std::memory_order_acquire);
				bool allowYOmegaToggle = false;
				bool allowBCloseDrawer = false;
				bool stripPageTurnLR = false;
#if defined(ENABLE_4GLORY_PLUGIN)
				if (IsForGloryMode())
				{
					allowYOmegaToggle = ForGloryOnline::Extensions::IsRankedSssOmegaTogglePermittedNow();
					allowBCloseDrawer = ForGloryOnline::Extensions::IsRankedSssDrawerOpenNow();
					stripPageTurnLR = ForGloryOnline::Extensions::IsRankedSssActive();
				}
#endif
				const int chOrPort = clampedPortOrCh;
				const bool sssLive = (g_sssLifecycle.load(std::memory_order_acquire) == SssSceneLifecycle::Live);
				const uint32_t sssFrames = g_sssUpdateFrames.load(std::memory_order_acquire);
				StageSelectInputFilterResult res{};
				{
					std::lock_guard lk(g_mtx);
					const bool sssInteractiveReady = IsSssInteractiveReady(sssLive, g_sssIconGridPtr, sssFrames);
					res = EvaluateStageSelectControllerFilter(
						src, chOrPort, lockedSrc, lockedGc, anyonePicks,
						(hold & kBtnPlus) != 0u, g_sssStartNeedRelease, g_sssPrevPlusHeld,
						allowYOmegaToggle, sssInteractiveReady, allowBCloseDrawer, stripPageTurnLR,
						lockedKpad, lockedVpad);
				}
				if (res.blockAll)
				{
					hold = trig = release = 0u;
					lx = ly = rx = ry = 0.0f;
					return true;
				}
				bool modified = false;
				if (res.stripB && ((hold | trig | release) & kBtnB))
				{
					hold &= ~kBtnB;
					trig &= ~kBtnB;
					release &= ~kBtnB;
					modified = true;
				}
				if (res.stripY && ((hold | trig | release) & kBtnY))
				{
					hold &= ~kBtnY;
					trig &= ~kBtnY;
					release &= ~kBtnY;
					modified = true;
				}
				if (res.stripLR && ((hold | trig | release) & (kBtnL | kBtnR | kBtnZL | kBtnZR)))
				{
					constexpr uint32_t kLrMask = kBtnL | kBtnR | kBtnZL | kBtnZR;
					hold &= ~kLrMask;
					trig &= ~kLrMask;
					release &= ~kLrMask;
					modified = true;
				}
				if (res.stripPlus && ((hold | trig | release) & kBtnPlus))
				{
					hold &= ~kBtnPlus;
					trig &= ~kBtnPlus;
					release &= ~kBtnPlus;
					modified = true;
				}
				if (res.triggerRandom)
					g_sssPendingRandomTrigger.store(true, std::memory_order_release);
				return modified;
			}

			auto zeroAll = [&]() {
				hold = 0u;
				trig = 0u;
				release = 0u;
				lx = ly = rx = ry = 0.0f;
			};

			const MenuFilterSnapshot snap = preSnap ? *preSnap : SnapshotMenuFilterState(curState);
			const bool onCss = CanRouteOnlineCssInput(
				curPhase, snap.onlineCssSession, snap.onCssLive, g_inMeleeScene.load(std::memory_order_acquire));
			const bool inRoom = snap.inRoom;
			const bool locked = snap.locked;
			const bool barFocused = snap.barFocused;
			const CodePromptKind prompt = snap.prompt;

			const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
			auto& st = g_srcInput[srcIdx];
			const bool inNativeRuleFlow = g_inNativeRuleFlow.load(std::memory_order_acquire);

			if (!ShouldRouteCanonicalInputPastCssGate(onCss, inNativeRuleFlow, prompt))
			{
				CloseCssMiiSpecialsPickerIfOpen();
				if (ShouldDrainModalCloseReleaseFrame(st.lastFrameConsumedByModal, hold, release))
				{
					zeroAll();
					return true;
				}
				if (g_nativePopupDrainRelease.load(std::memory_order_acquire))
				{
					if (hold == 0u)
					{
						g_nativePopupDrainRelease.store(false, std::memory_order_release);
						if (release != 0u)
						{
							zeroAll();
							return true;
						}
					}
					else
					{
						zeroAll();
						return true;
					}
				}
				return false;
			}

			// Per-source edge/repeat tracking so idle VPAD polling never swallows KPAD/GC rising edges!
			const uint8_t bit = static_cast<uint8_t>(1u << srcIdx);
			const uint64_t frameNow = Rollback::GetBootSwapCount();
			const bool newFrame = (frameNow != st.lastTickFrame);
			const int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();

			uint32_t dirNow = 0u;
			if ((hold & kBtnUp) || ly >= 0.55f) dirNow |= kBtnUp;
			else if ((hold & kBtnDown) || ly <= -0.55f) dirNow |= kBtnDown;
			if ((hold & kBtnLeft) || lx <= -0.55f) dirNow |= kBtnLeft;
			else if ((hold & kBtnRight) || lx >= 0.55f) dirNow |= kBtnRight;

			uint32_t edgePress = 0u;
			uint32_t edgeRelease = 0u;
			uint32_t dirStep = 0u;
			if (newFrame)
			{
				st.lastTickFrame = frameNow;
				const bool resetEdgesPending =
					(g_resetInputEdgesMask.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_acq_rel) & bit) != 0u;
				const auto edgeStep = StepCanonicalSourceInputEdgesTimed(
					hold, dirNow, resetEdgesPending, nowUs,
					st.prevHold, st.prevDir, st.dirHoldFrames, st.dirLastTickUs);
				edgePress = edgeStep.edgePress;
				edgeRelease = edgeStep.edgeRelease;
				dirStep = edgeStep.dirStep;
			}

			// ---- PRIORITY 1: Controller-driven BrawlOnline Modals ----
			if (prompt != CodePromptKind::None)
			{
				CloseCssMiiSpecialsPickerIfOpen();
				if (newFrame)
				{
					{
						std::lock_guard lk(g_mtx);
						g_modalCrossSourceDeduper.Filter(srcIdx, frameNow, nowUs, dirStep, edgePress);
					}
					if (prompt == CodePromptKind::WithFriendsMenu)
					{
						int cur = 0;
						{
							std::lock_guard lk(g_mtx);
							if (dirStep & kBtnUp) g_withFriendsCursor = (g_withFriendsCursor + 2) % 3;
							else if (dirStep & kBtnDown) g_withFriendsCursor = (g_withFriendsCursor + 1) % 3;
							g_withFriendsCursor = std::clamp(g_withFriendsCursor, 0, 2);
							cur = g_withFriendsCursor;
						}
						if (edgePress & (kBtnA | kBtnPlus))
							ChooseWithFriendsOption(cur);
						else if (edgePress & kBtnB)
							CancelCodePrompt();
					}
					else if (prompt == CodePromptKind::DirectConnectCode || prompt == CodePromptKind::JoinRoomCode || prompt == CodePromptKind::RulesetCode)
					{
						auto moveKeypad = [&](int dr, int dc) {
							std::lock_guard lk(g_mtx);
							int r = g_keypadRow;
							int c = g_keypadCol;
							for (int tries = 0; tries < kKeypadRows * kKeypadCols; ++tries)
							{
								r = (r + dr + kKeypadRows) % kKeypadRows;
								c = (c + dc + kKeypadCols) % kKeypadCols;
								if (IsKeypadCellEnabled(prompt, r, c))
								{
									g_keypadRow = r;
									g_keypadCol = c;
									break;
								}
								if (dr != 0 && tries >= kKeypadRows - 1) c = (c + 1) % kKeypadCols;
								else if (dc != 0 && tries >= kKeypadCols - 1) r = (r + 1) % kKeypadRows;
							}
						};
						if (dirStep & kBtnUp) moveKeypad(-1, 0);
						else if (dirStep & kBtnDown) moveKeypad(1, 0);
						if (dirStep & kBtnLeft) moveKeypad(0, -1);
						else if (dirStep & kBtnRight) moveKeypad(0, 1);

						if (prompt == CodePromptKind::DirectConnectCode)
						{
							if (edgePress & kBtnL) CycleKeypadSuggestion(-1);
							else if (edgePress & kBtnR) CycleKeypadSuggestion(1);
							if (edgePress & (kBtnZL | kBtnZR)) AcceptKeypadSuggestion();
						}

						if (edgePress & kBtnA)
						{
							char cell = 0;
							std::string textCopy;
							{
								std::lock_guard lk(g_mtx);
								cell = kKeypadGrid[g_keypadRow][g_keypadCol];
								textCopy = g_keypadText;
							}
							if (cell == '<') KeypadBackspace();
							else if (cell == '!') KeypadClear();
							else if (cell == '+') SubmitCodePrompt(textCopy);
							else if (cell != 0) KeypadAppendChar(cell);
						}
						else if (edgePress & kBtnX) KeypadClear();
						else if (edgePress & kBtnPlus)
						{
							std::string textCopy;
							{
								std::lock_guard lk(g_mtx);
								textCopy = g_keypadText;
							}
							SubmitCodePrompt(textCopy);
						}
						else if (edgePress & kBtnB)
						{
							bool wasEmpty = false;
							bool fromCss = false;
							{
								std::lock_guard lk(g_mtx);
								wasEmpty = g_keypadText.empty();
								fromCss = g_keypadOpenedFromCss;
							}
							if (!wasEmpty) KeypadBackspace();
							else if (prompt == CodePromptKind::RulesetCode) OpenCodePrompt(CodePromptKind::RoomRulesModal);
							else if (fromCss) CancelCodePrompt();
							else OpenCodePrompt(CodePromptKind::WithFriendsMenu);
						}
					}
					else if (prompt == CodePromptKind::RoomRulesModal)
					{
						if (edgePress & (kBtnL | kBtnR))
						{
							int nextTab = 0;
							{
								std::lock_guard lk(g_mtx);
								nextTab = (g_roomRulesTab + ((edgePress & kBtnR) ? 1 : 2)) % 3;
							}
							SetRoomRulesTab(nextTab);
							g_pendingCssSfx.store(1u, std::memory_order_release);
						}
						int tab = 0;
						{
							std::lock_guard lk(g_mtx);
							tab = std::clamp(g_roomRulesTab, 0, 2);
						}
						const int maxRows = (tab == 0) ? 6 : 10;
						int cur = 0;
						{
							std::lock_guard lk(g_mtx);
							if (dirStep & kBtnUp) g_roomRulesCursor = (g_roomRulesCursor + maxRows - 1) % maxRows;
							else if (dirStep & kBtnDown) g_roomRulesCursor = (g_roomRulesCursor + 1) % maxRows;
							g_roomRulesCursor = std::clamp(g_roomRulesCursor, 0, maxRows - 1);
							cur = g_roomRulesCursor;
						}
						if (dirStep & kBtnLeft) CycleRoomRuleRow(cur, -1);
						else if ((dirStep & kBtnRight) || (edgePress & kBtnA)) CycleRoomRuleRow(cur, 1);
						if (edgePress & (kBtnB | kBtnPlus | kBtnX))
							CancelCodePrompt();
					}
					else if (prompt == CodePromptKind::RankedPingPopup)
					{
						int cur = 1;
						int guard = 0;
						{
							std::lock_guard lk(g_mtx);
							if (g_pingPopupGuardFrames > 0)
								--g_pingPopupGuardFrames;
							guard = g_pingPopupGuardFrames;
							if (dirStep & (kBtnLeft | kBtnRight)) g_pingPopupCursor ^= 1;
							cur = g_pingPopupCursor;
						}
						if (guard == 0)
						{
							if (edgePress & (kBtnA | kBtnPlus))
								RespondRankedPingCheck(cur == 0);
							else if (edgePress & kBtnB)
								RespondRankedPingCheck(false);
						}
					}
				}
				st.lastFrameConsumedByModal = true;
				zeroAll();
				return true;
			}

			if (ShouldDrainModalCloseReleaseFrame(st.lastFrameConsumedByModal, hold, release))
			{
				zeroAll();
				return true;
			}

			if (g_nativePopupOpen.load(std::memory_order_acquire))
			{
				CloseCssMiiSpecialsPickerIfOpen();
				return false;
			}
			if (g_nativePopupDrainRelease.load(std::memory_order_acquire))
			{
				if (hold == 0u)
					g_nativePopupDrainRelease.store(false, std::memory_order_release);
				else
				{
					zeroAll();
					return true;
				}
			}
			if (inNativeRuleFlow)
			{
				CloseCssMiiSpecialsPickerIfOpen();
				bool onMainRuleScene = false;
				{
					std::lock_guard lk(g_mtx);
					onMainRuleScene = g_inRoomSessionMode && (g_currentScene == "RuleViewRuleScene");
				}
				if (onMainRuleScene && newFrame)
				{
					uint32_t ruleEdgePress = edgePress;
					uint32_t ruleDirStep = 0u;
					{
						std::lock_guard lk(g_mtx);
						g_modalCrossSourceDeduper.Filter(srcIdx, frameNow, nowUs, ruleDirStep, ruleEdgePress);
					}
					if ((ruleEdgePress & kBtnX) != 0u)
					{
						OpenCodePrompt(CodePromptKind::RoomRulesModal);
						st.lastFrameConsumedByModal = true;
						zeroAll();
						return true;
					}
				}
				return false;
			}

			// ---- PRIORITY 2: Visible Room Bar & Slot Focus Mode on 4-Panel Room CSS ----
			if (onCss && inRoom && barFocused)
			{
				CloseCssMiiSpecialsPickerIfOpen();
				if (newFrame)
				{
					{
						std::lock_guard lk(g_mtx);
						g_modalCrossSourceDeduper.Filter(srcIdx, frameNow, nowUs, dirStep, edgePress);
					}
					int idx = 0;
					{
						std::lock_guard lk(g_mtx);
						if (dirStep & kBtnLeft)
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? ((g_roomBarFocusIdx + 3) % 4) : (4 + ((g_roomBarFocusIdx - 4 + 3) % 4));
							g_roomKickHoldFrames = 0;
						}
						else if (dirStep & kBtnRight)
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? ((g_roomBarFocusIdx + 1) % 4) : (4 + ((g_roomBarFocusIdx - 4 + 1) % 4));
							g_roomKickHoldFrames = 0;
						}
						else if (dirStep & (kBtnUp | kBtnDown))
						{
							g_roomBarFocusIdx = (g_roomBarFocusIdx < 4) ? (g_roomBarFocusIdx + 4) : (g_roomBarFocusIdx - 4);
							g_roomKickHoldFrames = 0;
						}
						idx = g_roomBarFocusIdx;
					}

					const auto rm = GetEffectiveRoomSnapshot();
					if (edgePress & (kBtnB | kBtnMinus))
					{
						SetRoomBarFocus(false);
					}
					else if (idx < 4)
					{
						if (edgePress & kBtnA)
							TriggerRoomBarButton(idx);
					}
					else
					{
						const int slotIdx = idx - 4;
						if (slotIdx >= 0 && slotIdx < static_cast<int>(rm.slots.size()))
						{
							const auto& sl = rm.slots[slotIdx];
							if (sl.occupied && rm.isHost && slotIdx != rm.localSlot && rm.roomStatus == 0)
							{
								if (hold & kBtnA)
								{
									bool doKick = false;
									{
										std::lock_guard lk(g_mtx);
										g_roomKickHoldSlot = slotIdx;
										if (++g_roomKickHoldFrames >= 48)
										{
											g_roomKickHoldFrames = 0;
											g_roomKickHoldSlot = -1;
											doKick = true;
										}
									}
									if (doKick)
									{
										RoomKick(slotIdx);
										g_pendingCssSfx.store(2u, std::memory_order_release);
									}
								}
								else
								{
									std::lock_guard lk(g_mtx);
									g_roomKickHoldFrames = 0;
									g_roomKickHoldSlot = -1;
								}
							}
							else
							{
								{
									std::lock_guard lk(g_mtx);
									g_roomKickHoldFrames = 0;
									g_roomKickHoldSlot = -1;
								}
								if (edgePress & kBtnA)
								{
									if (!sl.occupied && rm.isHost && rm.roomStatus == 0)
									{
										int openCount = 0;
										for (const auto& s : rm.slots) if (s.open) ++openCount;
										if (!sl.open || openCount > 2)
											RoomSetSlot(slotIdx, !sl.open);
										else
											g_pendingCssSfx.store(3u, std::memory_order_release);
									}
									else if (slotIdx == rm.localSlot && rm.teams)
									{
										const uint8_t teamMod = (rm.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
										                         rm.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams)
											? 2u : 3u;
										RoomSetTeamColor(static_cast<uint8_t>((sl.team + 1u) % teamMod));
									}
								}
							}
						}
					}
				}
				zeroAll();
				return true;
			}

			// ---- PRIORITY 3: D-Pad QuickChat on Online CSS ----
			bool consumedQuickChat = false;
			const bool miiPickerOpenBeforeQc = IsCssMiiSpecialsPickerOpen();
			if (onCss && !miiPickerOpenBeforeQc && newFrame && BrawlOnlineCore::IsAvailable() && g_coreInited)
			{
				uint16_t gcDpad = 0u;
				if (hold & kBtnLeft)  gcDpad |= 0x0001u;
				if (hold & kBtnRight) gcDpad |= 0x0002u;
				if (hold & kBtnDown)  gcDpad |= 0x0004u;
				if (hold & kBtnUp)    gcDpad |= 0x0008u;
				if (hold & kBtnB)     gcDpad |= 0x0200u;
				const uint16_t beforeQc = gcDpad;
				BrawlOnlineCore::QuickChatFilterPad(0, &gcDpad);
				if ((beforeQc & 0x000Fu) != 0u && (gcDpad & 0x000Fu) == 0u)
				{
					hold &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					trig &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					release &= ~(kBtnLeft | kBtnRight | kBtnDown | kBtnUp);
					consumedQuickChat = true;
				}
				if ((beforeQc & 0x0200u) != 0u && (gcDpad & 0x0200u) == 0u)
				{
					hold &= ~kBtnB;
					trig &= ~kBtnB;
					release &= ~kBtnB;
					consumedQuickChat = true;
				}
			}

			// Tick direct face2 Hold-A kick (48f) in both locked and unlocked Room CSS.
			auto tickDirectKick = [&]() {
				int kickSlot = -1;
				{
					std::lock_guard lk(g_mtx);
					kickSlot = g_directKickHoldSlot;
				}
				if (kickSlot < 0)
					return;
				const auto rm = GetEffectiveRoomSnapshot();
				const bool validTarget = (hold & kBtnA) != 0u && rm.isHost && rm.roomStatus == 0 &&
				                         kickSlot != rm.localSlot && kickSlot < static_cast<int>(rm.slots.size()) &&
				                         rm.slots[kickSlot].occupied;
				if (!validTarget)
				{
					std::lock_guard lk(g_mtx);
					g_directKickHoldSlot = -1;
					g_directKickHoldFrames = 0;
					return;
				}
				bool doKick = false;
				{
					std::lock_guard lk(g_mtx);
					if (++g_directKickHoldFrames >= 48)
					{
						g_directKickHoldFrames = 0;
						g_directKickHoldSlot = -1;
						doKick = true;
					}
				}
				if (doKick)
				{
					RoomKick(kickSlot);
					g_pendingCssSfx.store(2u, std::memory_order_release);
				}
			};

			// Slippi Hold-Z on Online CSS (Unranked paired & Direct connected/latched ONLY; strictly blocked in Ranked & Rooms).
			const bool holdZEligible = CanHoldZDisconnectOnCss(
				onCss, inRoom, snap.searchMode, prompt, snap.quickChatOpen,
				snap.pairedPeerConnected, snap.directCodeLatched, snap.isSearchingUnpaired);
			auto tickHoldZDisconnect = [&]() -> bool {
				const bool zHeld = (hold & kBtnZR) != 0u;
				const bool otherHeld = ((hold & kCssHoldZButtonMask) & ~kBtnZR) != 0u;
				const bool fired = st.holdZ.Step(holdZEligible, zHeld, otherHeld);
				int maxFrames = 0;
				for (const auto& s : g_srcInput)
					maxFrames = std::max(maxFrames, s.holdZ.holdFrames);
				g_cssDisconnectHoldFrames.store(maxFrames, std::memory_order_release);
				if (fired)
				{
					DisconnectPairedPeerStayOnCss(/*remoteInitiated=*/false);
					return true;
				}
				return false;
			};

			// ---- PRIORITY 3b: PlayInSwitching full-screen curtain (B or START cancels cleanly) ----
			if (curState == State::PlayInSwitching)
			{
				if (newFrame && CanCancelSearchingByButton(
						GetMatchLifecyclePhase(),
						inRoom,
						false,
						(edgePress & kBtnPlus) != 0u,
						(edgePress & kBtnB) != 0u,
						true))
				{
					st.practiceBlockCssStart = true;
					g_pendingCssSfx.store(2u, std::memory_order_release);
					CancelMatchmaking();
				}
				zeroAll();
				return true;
			}

			// ---- PRIORITY 4: Locked / Searching State on Online CSS ----
			if (onCss && locked)
			{
				CloseCssMiiSpecialsPickerIfOpen();
				const bool inActiveTransition = ShouldSealLockedOnlineCssInput(
					IsCssVisualRefreshSuppressedDuringTransition(),
					snap.pendingBetweenGameTransition,
					curState);
				if (inActiveTransition)
				{
					// Fail completely closed during LaunchingMatch / StageStriking / Ready-To-Fight
					// CSS exit / between-game Bo3 pass-through so neither START, A, B, nor Hold-Z
					// inputs leak mid-transition.
					st.bHoldFramesWhileLocked = 0;
					zeroAll();
					return true;
				}

				const bool subWidgetOpen = HasActiveLocalCssSubWidget();
				bool pairedRematchLocked = false;
				bool charPickActiveCopy = false;
				bool charPickMyLockedCopy = false;
				bool charPickPeerLockedCopy = false;
				bool pairedCssLocalReadyCopy = false;
				std::string pairedOppLocked;
				std::chrono::steady_clock::time_point searchStartCopy{};
				{
					std::lock_guard lk(g_mtx);
					pairedRematchLocked = !inRoom && curState != State::Searching &&
					                      (g_pairedRematchState == PairedRematchState::ActiveOnCss);
					charPickActiveCopy = g_charPickActive;
					charPickMyLockedCopy = g_charPickMyLocked;
					charPickPeerLockedCopy = g_charPickPeerLocked;
					pairedCssLocalReadyCopy = g_pairedCssLocalReady;
					pairedOppLocked = g_pairedOpponentName;
					searchStartCopy = g_searchStartedAt;
				}
				const bool canBackOut = CanBackOutFromOnlineCss(
					curState, snap.searchMode, inRoom, pairedRematchLocked, charPickActiveCopy);
				const bool canUnready =
					(ResolveCssUnselectFighterAction(
						true, true, curState, snap.searchMode, inRoom,
						pairedRematchLocked, charPickMyLockedCopy, charPickPeerLockedCopy) ==
					 CssUnselectFighterAction::UnreadyAndAllowUnselect);

				// When a native CSS sub-widget (Nametag dropdown / Name Entry / Mii picker) is open,
				// pass ALL stick/D-pad/A/B inputs cleanly to the dialog and ignore the closing B release.
				if (subWidgetOpen)
				{
					st.bHoldFramesWhileLocked = 0;
					st.ignoreLockedBReleaseUntilNeutral = true;
					return consumedQuickChat;
				}
				if (st.ignoreLockedBReleaseUntilNeutral && (hold & kBtnB) == 0u)
					st.ignoreLockedBReleaseUntilNeutral = false;

				bool passLockedBToNativeUnselect = false;
				bool localCoinPlacedLocked = false;
				{
					std::lock_guard lk(g_mtx);
					localCoinPlacedLocked = g_localCoinPlaced;
				}
				if (newFrame)
				{
					const bool rawZHeldLocked = (hold & kBtnZR) != 0u;
					const bool rawOtherHeldLocked = ((hold & kCssHoldZButtonMask) & ~kBtnZR) != 0u;
					const bool holdZStepLocked = st.holdZClock.ShouldStep(
						true, rawZHeldLocked, rawOtherHeldLocked, false, nowUs);
					const int prevHoldZFrames = st.holdZ.holdFrames;
					const bool prevHoldZWaitRelease = st.holdZ.waitRelease;
					if (!pairedRematchLocked && holdZStepLocked && tickHoldZDisconnect())
					{
						st.bHoldFramesWhileLocked = 0;
						zeroAll();
						return true;
					}
					if (inRoom)
						tickDirectKick();
					if (pairedRematchLocked)
					{
						st.holdZ.Reset(false);
						const uint32_t zSrcIdxLocked = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
						bool prevPairedWaitRelease = false;
						bool doDisc = false;
						if (holdZStepLocked)
						{
							std::lock_guard lk(g_mtx);
							prevPairedWaitRelease = g_pairedUnlockedHoldZ[zSrcIdxLocked].waitRelease;
							const bool pairedActiveNow = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
							doDisc = g_pairedUnlockedHoldZ[zSrcIdxLocked].Step(
								pairedActiveNow, rawZHeldLocked, rawOtherHeldLocked);
							g_holdZTracker.holdFrames = AggregateMaxHoldZFrames(g_pairedUnlockedHoldZ);
						}
						else
						{
							std::lock_guard lk(g_mtx);
							prevPairedWaitRelease = g_pairedUnlockedHoldZ[zSrcIdxLocked].waitRelease;
						}
						if (doDisc)
						{
							const std::string opp = pairedOppLocked.empty() ? "opponent" : pairedOppLocked;
							DisconnectPairedRematch(true, "Disconnected from " + opp);
							g_pendingCssSfx.store(2u, std::memory_order_release);
						}
						else if ((edgeRelease & kBtnZR) && !prevPairedWaitRelease)
						{
							// Short Z tap while locked un-readies without disconnecting.
							if (!canUnready)
							{
								g_pendingCssSfx.store(3u, std::memory_order_release);
							}
							else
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
								g_pendingCssSfx.store(2u, std::memory_order_release);
							}
						}
						else if (!st.ignoreLockedBReleaseUntilNeutral && (edgePress & kBtnB))
						{
							if (!canUnready)
							{
								g_pendingCssSfx.store(3u, std::memory_order_release);
								st.ignoreLockedBReleaseUntilNeutral = true;
							}
							else
							{
								{
									std::lock_guard lk(g_mtx);
									g_charPickMyLocked = false;
									g_onlineCssLock = false;
									g_cssCoinEntrySnapPending = false;
									g_cssMsbtRefreshPending = true;
								}
								NotifyS4cpLocalUnlocked();
								SendS4cpPacket();
								BumpFilterSnapEpoch();
								UpdateOnlineCssMsbtOverrides();
								if (ShouldPassLockedCssBPressToNativeUnselect(
								        inActiveTransition, canUnready, localCoinPlacedLocked, true))
								{
									passLockedBToNativeUnselect = true;
								}
								else
								{
									g_pendingCssSfx.store(2u, std::memory_order_release);
								}
								st.ignoreLockedBReleaseUntilNeutral = true;
							}
							st.bHoldFramesWhileLocked = 0;
						}
						else
						{
							st.bHoldFramesWhileLocked = 0;
						}
					}
					else if (inRoom && (edgePress & kBtnMinus))
					{
						SetRoomBarFocus(true, 0);
					}
					else if (holdZEligible && (edgeRelease & kBtnZR) && !prevHoldZWaitRelease &&
					         prevHoldZFrames > 0 && prevHoldZFrames < kCssDisconnectHoldFrames)
					{
						// Short tap Z while locked-in waiting on a paired opponent unreadies without disconnecting.
						if (!canUnready)
						{
							g_pendingCssSfx.store(3u, std::memory_order_release);
						}
						else
						{
							bool wasPairedLocked = false;
							{
								std::lock_guard lk(g_mtx);
								if (g_pairedCssLocalReady)
								{
									g_pairedCssLocalReady = false;
									g_onlineCssLock = false;
									wasPairedLocked = true;
								}
							}
							if (wasPairedLocked)
							{
								BumpFilterSnapEpoch();
								UpdateOnlineCssMsbtOverrides();
								g_pendingCssSfx.store(2u, std::memory_order_release);
							}
							else
							{
								CancelMatchmaking();
							}
						}
					}
					else if (!inRoom && !pairedRematchLocked && curState == State::Searching &&
					         CanCancelSearchingOnCssStartPress(
					             (searchStartCopy.time_since_epoch().count() > 0)
					                 ? std::chrono::duration_cast<std::chrono::milliseconds>(
					                       std::chrono::steady_clock::now() - searchStartCopy).count()
					                 : kCssSearchingStartCancelDebounceMs,
					             (edgePress & kBtnPlus) != 0u))
					{
						st.practiceBlockCssStart = true;
						g_pendingCssSfx.store(2u, std::memory_order_release);
						CancelMatchmaking();
					}
					else if (!holdZEligible && (edgePress & kBtnZR))
					{
						if (!canUnready) g_pendingCssSfx.store(3u, std::memory_order_release);
						else if (inRoom) RoomSetReady(false);
						else CancelMatchmaking();
					}
					else if (!st.ignoreLockedBReleaseUntilNeutral && (edgePress & kBtnB))
					{
						if (!canUnready)
						{
							g_pendingCssSfx.store(3u, std::memory_order_release);
							st.bHoldFramesWhileLocked = 1;
						}
						else
						{
							{
								std::lock_guard lk(g_mtx);
								g_cssCoinEntrySnapPending = false;
							}
							if (inRoom)
							{
								RoomSetReady(false);
							}
							else if (pairedCssLocalReadyCopy)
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
							if (ShouldPassLockedCssBPressToNativeUnselect(
							        inActiveTransition, canUnready, localCoinPlacedLocked, true))
							{
								passLockedBToNativeUnselect = true;
							}
							else
							{
								g_pendingCssSfx.store(2u, std::memory_order_release);
							}
							st.ignoreLockedBReleaseUntilNeutral = true;
							st.bHoldFramesWhileLocked = 0;
						}
					}
					else if (!st.ignoreLockedBReleaseUntilNeutral && !canUnready && (hold & kBtnB))
					{
						++st.bHoldFramesWhileLocked;
						if (!canBackOut && st.bHoldFramesWhileLocked == 10)
							g_pendingCssSfx.store(3u, std::memory_order_release);
					}
					else
					{
						st.bHoldFramesWhileLocked = 0;
					}
				}
				const LockedCssInputPolicyResult lockedPol = EvaluateLockedCssInputPolicy(
					false, inActiveTransition, canBackOut, canUnready,
					!st.ignoreLockedBReleaseUntilNeutral && (hold & kBtnB) != 0u && st.bHoldFramesWhileLocked >= 10);
				if (passLockedBToNativeUnselect)
				{
					// Pass retail B edge-press cleanly to Smash 4 (0x02052700 -> 0x0204CD6C -> 0x0289D93C)
					// so pressing B outside face_group/collide_mc keeps puck on fighter and brings hand back to puck!
					hold = (hold & kBtnA) | kBtnB;
					trig = (trig & kBtnA) | kBtnB;
					release = 0u;
					rx = ry = 0.0f;
					return true;
				}
				if (lockedPol.allowHoldBBackOut)
				{
					hold = kBtnB;
					trig = (st.bHoldFramesWhileLocked == 10) ? kBtnB : 0u;
					release = 0u;
					rx = ry = 0.0f;
					return true;
				}
				// Preserve left analog stick (lx, ly) and A clicks so P1's CSS hand stays 100% free
				// to move, open the nametag box, click the Back arrow, click Room controls, or pick up
				// their own coin, while stripping costume-cycling/start buttons until unreadied.
				const uint32_t allowedMask = lockedPol.allowButtonA ? kBtnA : 0u;
				const bool hadStripped = (((hold | trig | release) & ~allowedMask) != 0u) ||
				                         (rx != 0.0f) || (ry != 0.0f);
				hold &= allowedMask;
				trig &= allowedMask;
				release &= allowedMask;
				rx = ry = 0.0f;
				return consumedQuickChat || hadStripped;
			}

			// ---- PRIORITY 5: Unlocked Online CSS (Choosing Fighter/Costume/Tag) ----
			if (onCss && !locked)
			{
				if (HasActiveLocalCssSubWidget())
				{
					CloseCssMiiSpecialsPickerIfOpen();
					return consumedQuickChat;
				}
				SeedInitialLocalPadSourceIfUnchosen();
				const LocalOnlinePadBinding primaryBinding = LoadLocalOnlinePadBinding();
				const auto primarySrc = primaryBinding.source;
				const uint32_t primaryGcPort = primaryBinding.gcPort;
				const uint32_t primaryPadCh = (primarySrc == LocalPadSource::Kpad)
					? static_cast<uint32_t>(primaryBinding.kpadChannel)
					: static_cast<uint32_t>(primaryBinding.vpadChannel);
				uint32_t cssF = 0;
				uint32_t transF = 0;
				bool hasOptTeams = false;
				BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
				bool inTwosParty = false;
				{
					std::lock_guard lk(g_mtx);
					cssF = g_cssUpdateFrame;
					transF = g_roomSlotTransitionFrame;
					hasOptTeams = g_roomOptHasTeams;
					optTeams = g_roomOptTeamsMode;
					inTwosParty = g_inTwosPartyMode;
				}
				BrawlOnlineCore::RoomSnapshot rm{};
				if (inRoom)
					rm = GetEffectiveRoomSnapshot();
				const BrawlOnlineCore::RoomTeamsMode activeTeamsNow =
					(inRoom && rm.inRoom && !hasOptTeams) ? rm.teamsMode
					: (hasOptTeams ? optTeams : rm.teamsMode);
				const bool hasTeamFlagTopLeft = CssHasTopLeftTeamFlag(
					inRoom, activeTeamsNow, inTwosParty, snap.searchMode);
				const int localSlot = ResolveLocalCssCursorIdx(inRoom, rm.localSlot);
				const bool localSittingOut =
					IsLocalRoomMemberSittingOutOrWatching(inRoom, rm.localSlot, rm.slots);
				// Sit-out room member opt-in shortcut: press Y on Room CSS while peers are in-game
				// to enter in-process RoomWatch cleanly without needing a mouse.
				if (inRoom && localSittingOut && (edgePress & kBtnY) != 0u &&
				    !WindowSystem::GetWindowInfo().chat_typing.load(std::memory_order_acquire))
				{
					if (StartRoomWatch())
					{
						g_pendingCssSfx.store(1u, std::memory_order_release);
						hold = trig = release = 0u;
						lx = ly = rx = ry = 0.0f;
						return true;
					}
				}
				const bool inInitialAutoJoin = (cssF >= 22u && cssF <= 160u);
				const bool inTransitionAutoJoin = (inRoom && transF > 0u && cssF >= transF && cssF <= transF + 120u);
				const bool slotAlreadyJoined =
					(localSlot < 0) ||
					localSittingOut ||
					((ReadU8(kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride + 0x1Eu) == 2u) &&
					 IsLocalCursorActiveForSlot(localSlot));
				if (ShouldInjectCssAutoJoinA(
						src,
						static_cast<uint32_t>(clampedPortOrCh),
						primarySrc,
						primaryGcPort,
						inInitialAutoJoin || inTransitionAutoJoin,
						slotAlreadyJoined,
						hold,
						static_cast<uint32_t>(clampedPortOrCh),
						primaryPadCh))
				{
					const uint32_t baseF = inInitialAutoJoin ? 22u : transF;
					const uint32_t phase = (cssF - baseF) % 16u;
					if (phase < 4u)
					{
						hold = kBtnA;
						trig = (phase == 0u) ? kBtnA : 0u;
						release = 0u;
						return true;
					}
				}

				// ---- Native Card-Bound Mii Specials Picker & Top-Left [Wrench 2122] Badge ----
				// Handled before Room/Solo CSS actions so while open, stick + D-Pad navigate the
				// 4 rows and A/B/START close cleanly with zero leak into Ready-up, coin recall,
				// or costume cycling; while closed, Room All-Fighter Loadout uses Z/ZR or hovering
				// the badge + A (zero D-Pad QuickChat collision), while Mii-only preserves D-Pad + badge A.
				bool consumedMiiDpad = false;
				if (localSlot >= 0 && localSlot < 8)
				{
					const uint32_t miiSlotBase = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
					const uint8_t miiSlotKind = ReadU8(miiSlotBase + 0x1Eu);
					const uint8_t miiLocalFid = ReadU8(miiSlotBase + 0x18u + 0x02u);
					const bool isModdedGame = IsActiveSmash4GameModded();
					bool roomAllowsAllFighterEditor = false;
					{
						std::lock_guard lk(g_mtx);
						roomAllowsAllFighterEditor = inRoom &&
							smash4_online::CssFighterLoadoutOverride::is_editor_visible(
								true, g_roomRules.customFighters, g_roomRules.casual, miiLocalFid, isModdedGame) &&
							(!IsMiiUiFighter(miiLocalFid) || g_roomRules.casual.equipment_mode != 0u);
					}
					const bool eligibleFighter = IsMiiUiFighter(miiLocalFid) || roomAllowsAllFighterEditor;
					const bool miiCoinPlaced = (miiSlotKind == 2u) && eligibleFighter && !IsLocalCoinHeldInHandForSlot(localSlot);
					const bool canHandleMiiSpecials =
						(!consumedQuickChat || roomAllowsAllFighterEditor) &&
						CanProcessCssMiiSpecialsInput(
							onCss,
							snap.cssSceneVisible,
							snap.bootCurtainActive,
							snap.locked,
							localSittingOut,
							miiSlotKind,
							miiCoinPlaced,
							roomAllowsAllFighterEditor ? static_cast<uint8_t>(1u) : miiLocalFid,
							prompt,
							snap.quickChatOpen,
							/*subWidgetOpen=*/false, // already early-returned at Priority 5 entry
							Rollback::IsSessionRunning(),
							Rollback::IsResimulating());
					const bool wasPickerOpen = IsCssMiiSpecialsPickerOpen();
					if (!canHandleMiiSpecials)
					{
						CloseCssMiiSpecialsPickerIfOpen();
					}
					else if (wasPickerOpen)
					{
						if (newFrame)
						{
							uint32_t pickerDirStep = dirStep;
							uint32_t pickerEdgePress = edgePress;
							{
								std::lock_guard lk(g_mtx);
								g_modalCrossSourceDeduper.Filter(srcIdx, frameNow, nowUs, pickerDirStep, pickerEdgePress);
							}
							const auto step = HandleCssMiiSpecialsControllerInput(
								localSlot, miiLocalFid, miiCoinPlaced, true, false, pickerEdgePress, pickerDirStep);
							if (step.armCloseReleaseDrain)
								st.lastFrameConsumedByModal = true;
						}
						zeroAll();
						return true;
					}
					else
					{
						const bool cursorOverBadge = IsLocalCssCursorOverMiiSpecialsBadge(
							localSlot, inRoom, hasTeamFlagTopLeft);
						if (newFrame)
						{
							uint32_t pickerEdgePress = 0u;
							{
								std::lock_guard lk(g_mtx);
								pickerEdgePress = FilterCssMiiSpecialsClosedOpenTrigger(
									g_modalCrossSourceDeduper, srcIdx, frameNow, nowUs,
									cursorOverBadge, edgePress, dirStep, roomAllowsAllFighterEditor);
							}
							const auto step = HandleCssMiiSpecialsControllerInput(
								localSlot, miiLocalFid, miiCoinPlaced, true, cursorOverBadge, pickerEdgePress, 0u);
							if (step.consumedInput)
							{
								zeroAll();
								return true;
							}
						}
						const uint32_t stripMask = ResolveCssLoadoutClosedOpenTriggerMask(
							roomAllowsAllFighterEditor, cursorOverBadge);
						if (((hold | trig | release) & stripMask) != 0u)
						{
							hold &= ~stripMask;
							trig &= ~stripMask;
							release &= ~stripMask;
							consumedMiiDpad = true;
						}
					}
				}
				else
				{
					CloseCssMiiSpecialsPickerIfOpen();
				}

				bool consumedHoldZ = false;
				bool injectedShortZ = false;
				if (inRoom)
				{
					const uint32_t zSrcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
					g_unlockedZState[zSrcIdx].Reset();
					g_pairedUnlockedHoldZ[zSrcIdx].Reset(false);
					st.holdZClock.Reset();
					if (newFrame)
						(void)tickHoldZDisconnect();
					// Smash 4 Wii U Teams allows all 8 costumes freely (#307): never hijack X/Y in Teams rooms.
					(void)hasOptTeams;
					(void)optTeams;

					if (newFrame)
					{
						tickDirectKick();
						if (edgePress & kBtnMinus)
						{
							SetRoomBarFocus(true, 0);
							zeroAll();
							return true;
						}
						const uint8_t roomLocalLiveFid = (localSlot >= 0)
							? ReadU8(kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride + 0x18u + 0x02u)
							: 0xFFu;
						const bool roomLocalCoinPlaced = (localSlot >= 0) &&
							(roomLocalLiveFid != 0xFFu) &&
							!IsLocalCoinHeldInHandForSlot(localSlot);
						// Bug #251 fix: never hijack bare L/R while hovering or placed on a fighter
						// (native Smash 4 L/R costume cycling) and never buzz Guests on L.
						const bool allowRoomShoulderShortcuts = ShouldAllowRoomShoulderShortcuts(
							true, rm.isHost, rm.roomStatus == 0, /*locked=*/false,
							roomLocalCoinPlaced, roomLocalLiveFid);
						if (allowRoomShoulderShortcuts && (edgePress & kBtnL))
						{
							RoomCycleVisibility();
							g_pendingCssSfx.store(1u, std::memory_order_release);
						}
						if (edgePress & kBtnR)
							g_roomShortcutRBlocked = !allowRoomShoulderShortcuts || ((hold & (kBtnL | kBtnA | kBtnPlus)) != 0u);
						else if ((hold & kBtnR) && (!allowRoomShoulderShortcuts || ((hold & (kBtnL | kBtnA | kBtnPlus)) != 0u)))
							g_roomShortcutRBlocked = true;
						if (edgeRelease & kBtnR)
						{
							if (!g_roomShortcutRBlocked && allowRoomShoulderShortcuts)
							{
								RoomCycleTeamsMode();
								g_pendingCssSfx.store(1u, std::memory_order_release);
							}
							g_roomShortcutRBlocked = false;
						}
						if (edgePress & kBtnZL)
						{
							if (rm.teamsMode != BrawlOnlineCore::RoomTeamsMode::Ffa && rm.localSlot >= 0 && rm.localSlot < static_cast<int>(rm.slots.size()))
							{
								const uint8_t teamMod = (rm.teamsMode == BrawlOnlineCore::RoomTeamsMode::Teams ||
								                         rm.teamsMode == BrawlOnlineCore::RoomTeamsMode::RandomTeams)
									? 2u : 3u;
								RoomSetTeamColor(static_cast<uint8_t>((rm.slots[rm.localSlot].team + 1u) % teamMod));
								g_pendingCssSfx.store(1u, std::memory_order_release);
							}
						}
						if (edgePress & kBtnPlus)
							TriggerOnlineCssStart();
					}
				}
				else
				{
					bool pairedNow = false;
					std::string pairedOpp;
					{
						std::lock_guard lk(g_mtx);
						pairedNow = (g_pairedRematchState == PairedRematchState::ActiveOnCss);
						pairedOpp = g_pairedOpponentName;
					}
					const uint32_t zSrcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
					const bool rawZHeld = (hold & kBtnZR) != 0u;
					const bool rawOtherHeld = ((hold & kCssHoldZButtonMask) & ~kBtnZR) != 0u;
					const bool rawZRelEdge = ((edgeRelease | release) & kBtnZR) != 0u;
					const bool zPulseActive =
						(g_unlockedZState[zSrcIdx].shortTapPulseFrames > 0) ||
						g_unlockedZState[zSrcIdx].releasePulsePending;
					const bool holdZStep = (pairedNow || holdZEligible)
						? st.holdZClock.ShouldStep(newFrame, rawZHeld, rawOtherHeld, zPulseActive, nowUs)
						: (st.holdZClock.Reset(), newFrame);
					const bool hasPortColorPatch = (ResolvePatchPortColorTableVa() != 0u);
					const uint32_t shortZBtn = ResolveUnlockedCssShortZInjectButton(hasPortColorPatch);
					const bool allowShortZPulse = (shortZBtn != 0u);
					CssUnlockedZStepResult zRes{};
					if (pairedNow)
					{
						st.holdZ.Reset(false);
						{
							std::lock_guard lk(g_mtx);
							zRes = StepUnlockedCssHoldZ(
								g_pairedUnlockedHoldZ[zSrcIdx], g_unlockedZState[zSrcIdx],
								true, holdZStep, rawZHeld, rawOtherHeld, rawZRelEdge, allowShortZPulse);
							if (holdZStep)
								g_holdZTracker.holdFrames = AggregateMaxHoldZFrames(g_pairedUnlockedHoldZ);
						}
						if (zRes.fireDisconnect)
						{
							const std::string opp = pairedOpp.empty() ? "opponent" : pairedOpp;
							DisconnectPairedRematch(true, "Disconnected from " + opp);
							g_pendingCssSfx.store(2u, std::memory_order_release);
							hold &= ~kBtnZR;
							trig &= ~kBtnZR;
							release &= ~kBtnZR;
							return true;
						}
					}
					else
					{
						{
							std::lock_guard lk(g_mtx);
							g_pairedUnlockedHoldZ[zSrcIdx].Reset(false);
							if (holdZStep)
								g_holdZTracker.Reset();
						}
						zRes = StepUnlockedCssHoldZ(
							st.holdZ, g_unlockedZState[zSrcIdx],
							holdZEligible, holdZStep, rawZHeld, rawOtherHeld, rawZRelEdge, allowShortZPulse);
						if (holdZStep)
						{
							int maxFrames = 0;
							for (const auto& s : g_srcInput)
								maxFrames = std::max(maxFrames, s.holdZ.holdFrames);
							g_cssDisconnectHoldFrames.store(maxFrames, std::memory_order_release);
						}
						if (zRes.fireDisconnect)
						{
							DisconnectPairedPeerStayOnCss(/*remoteInitiated=*/false);
							hold &= ~kBtnZR;
							trig &= ~kBtnZR;
							release &= ~kBtnZR;
							return true;
						}
					}
					if (zRes.stripZr)
					{
						consumedHoldZ = true;
					}
					else if (zRes.injectPressZr)
					{
						if (shortZBtn == 0u)
						{
							consumedHoldZ = true;
						}
						else
						{
							if (shortZBtn != kBtnZR)
								consumedHoldZ = true;
							hold |= shortZBtn;
							if (zRes.injectTrigZr)
								trig |= shortZBtn;
							release &= ~shortZBtn;
							injectedShortZ = true; // mark modified so synthetic short-Z tap writes back
						}
					}
					else if (zRes.injectReleaseZr)
					{
						if (shortZBtn == 0u)
						{
							consumedHoldZ = true;
						}
						else
						{
							if (shortZBtn != kBtnZR)
								consumedHoldZ = true;
							hold &= ~shortZBtn;
							trig &= ~shortZBtn;
							release |= shortZBtn;
							injectedShortZ = true;
						}
					}
					if (newFrame)
					{
						if (st.practiceBlockCssStart)
						{
							if ((hold & kBtnPlus) == 0u)
								st.practiceBlockCssStart = false;
						}
						else if (edgePress & kBtnPlus)
						{
							TriggerOnlineCssStart();
						}
						{
							std::lock_guard lk(g_mtx);
							g_inPlaceLauncherHandoff.TickCssInput(Rollback::GetBootSwapCount(), (hold & kBtnB) != 0u);
						}
					}
				}

				bool modified = consumedQuickChat || injectedShortZ || consumedMiiDpad;
				if (consumedHoldZ)
				{
					hold &= ~kBtnZR;
					trig &= ~kBtnZR;
					release &= ~kBtnZR;
					modified = true;
				}
				if ((hold | trig | release) & kBtnPlus)
				{
					hold &= ~kBtnPlus;
					trig &= ~kBtnPlus;
					release &= ~kBtnPlus;
					modified = true;
				}
				if (modified)
					return true;
			}

			return false;
		}

#if defined(ENABLE_4GLORY_PLUGIN)
		struct OfflineCssMiiPadEdgeState
		{
			uint64_t lastTickFrame = UINT64_MAX;
			uint32_t prevHold = 0u;
			uint32_t prevDir = 0u;
			int dirHoldFrames = 0;
			int64_t dirLastTickUs = 0;
			bool lastFrameConsumedByModal = false;
			int32_t lastPadSlot = -1;
		};
		std::array<OfflineCssMiiPadEdgeState, kMaxOfflineMiiSpecialsSlots> g_offlineMiiPadEdges{};

		// Strictly isolated offline/Training CSS Mii Specials controller router.
		// Runs ONLY when g_offlineCssMiiActive is true on genuine offline pass-through paths,
		// matching each physical controller to its own CSS cursor slot (0..3) with zero online
		// state touch and zero interference with other local controllers.
		bool FilterOfflineCssMiiSpecialsInput(LocalPadSource src, int channelOrGcPort,
		                                      uint32_t& hold, uint32_t& trig, uint32_t& release,
		                                      float& lx, float& ly, float& rx, float& ry) noexcept
		{
			if (!g_offlineCssMiiActive.load(std::memory_order_acquire))
				return false;
			const int32_t padSlot = ResolveOfflineRetailPadSlot(src, channelOrGcPort);
			if (padSlot < 0)
				return false;

			OfflineCssSceneKind sceneKind = OfflineCssSceneKind::None;
			bool hasTeamFlag = false;
			uint8_t slotKind = 0u;
			bool coinPlaced = false;
			uint8_t liveFid = 0xFFu;
			bool subDialogOpen = false;
			bool wasPickerOpen = false;
			float panelCenterNormX = -1.0f;
			const int slotIdx = FindOfflineCssMiiSlotForPad(
				padSlot, sceneKind, hasTeamFlag, slotKind, coinPlaced, liveFid,
				subDialogOpen, wasPickerOpen, panelCenterNormX);
			if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= kMaxOfflineMiiSpecialsSlots)
				return false;

			auto& st = g_offlineMiiPadEdges[static_cast<size_t>(slotIdx)];
			if (st.lastPadSlot != padSlot)
			{
				st = OfflineCssMiiPadEdgeState{};
				st.lastPadSlot = padSlot;
			}

			auto zeroAll = [&]() noexcept {
				hold = 0u;
				trig = 0u;
				release = 0u;
				lx = 0.0f;
				ly = 0.0f;
				rx = 0.0f;
				ry = 0.0f;
			};

			if (ShouldDrainModalCloseReleaseFrame(st.lastFrameConsumedByModal, hold, release))
			{
				zeroAll();
				return true;
			}

			const bool canHandle = CanProcessOfflineCssMiiSpecialsInput(
				sceneKind, slotIdx, /*onlineCssSession=*/false,
				g_inMeleeScene.load(std::memory_order_acquire),
				g_inNativeRuleFlow.load(std::memory_order_acquire),
				g_nativePopupOpen.load(std::memory_order_acquire),
				CodePromptKind::None, slotKind, coinPlaced, liveFid, subDialogOpen,
				Rollback::IsSessionRunning(), Rollback::IsResimulating());
			if (!canHandle)
			{
				if (wasPickerOpen)
					CloseOfflineCssMiiSpecialsPickerForSlot(slotIdx);
				st.lastFrameConsumedByModal = false;
				st.prevHold = 0u;
				st.prevDir = 0u;
				st.dirHoldFrames = 0;
				return false;
			}

			constexpr uint32_t kBtnUp    = kCssMiiPickerBtnUp;
			constexpr uint32_t kBtnDown  = kCssMiiPickerBtnDown;
			constexpr uint32_t kBtnLeft  = kCssMiiPickerBtnLeft;
			constexpr uint32_t kBtnRight = kCssMiiPickerBtnRight;

			const uint64_t frameNow = Rollback::GetBootSwapCount();
			const bool newFrame = (frameNow != st.lastTickFrame);
			const int64_t nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();

			uint32_t dirNow = 0u;
			if ((hold & kBtnUp) || ly >= 0.55f) dirNow |= kBtnUp;
			else if ((hold & kBtnDown) || ly <= -0.55f) dirNow |= kBtnDown;
			if ((hold & kBtnLeft) || lx <= -0.55f) dirNow |= kBtnLeft;
			else if ((hold & kBtnRight) || lx >= 0.55f) dirNow |= kBtnRight;

			uint32_t edgePress = 0u;
			uint32_t dirStep = 0u;
			if (newFrame)
			{
				st.lastTickFrame = frameNow;
				const auto edgeStep = StepCanonicalSourceInputEdgesTimed(
					hold, dirNow, false, nowUs,
					st.prevHold, st.prevDir, st.dirHoldFrames, st.dirLastTickUs);
				edgePress = edgeStep.edgePress;
				dirStep = edgeStep.dirStep;
			}

			if (wasPickerOpen)
			{
				if (newFrame)
				{
					const auto step = HandleOfflineCssMiiSpecialsControllerInput(
						slotIdx, liveFid, coinPlaced, true, false, edgePress, dirStep);
					if (step.armCloseReleaseDrain)
						st.lastFrameConsumedByModal = true;
				}
				zeroAll();
				return true;
			}

			const bool cursorOverBadge = IsOfflineCssCursorOverMiiSpecialsBadge(
				slotIdx, sceneKind, hasTeamFlag, panelCenterNormX);
			if (newFrame)
			{
				const uint32_t openMask = kCssMiiPickerDpadMask | (cursorOverBadge ? kCssMiiPickerBtnA : 0u);
				const uint32_t pickerEdgePress = edgePress & openMask;
				const auto step = HandleOfflineCssMiiSpecialsControllerInput(
					slotIdx, liveFid, coinPlaced, true, cursorOverBadge, pickerEdgePress, 0u);
				if (step.consumedInput)
				{
					zeroAll();
					return true;
				}
			}

			const uint32_t stripMask = ComputeCssMiiSpecialsClosedStripMask(cursorOverBadge);
			if (((hold | trig | release) & stripMask) != 0u)
			{
				hold &= ~stripMask;
				trig &= ~stripMask;
				release &= ~stripMask;
				return true;
			}
			return false;
		}
#endif
	} // namespace

	bool FilterVpadInput(int channel, uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (ShouldSuppressVpadKpadForVirtualGcSelfTest(GetCachedSelfTestPadConfig())) [[unlikely]]
		{
			hold = trig = release = 0u;
			lx = ly = rx = ry = 0.0f;
			return true;
		}
		DualBoundGcPadDecision dualGc{};
		if (channel >= 0 && channel < static_cast<int>(InputManager::kMaxVPADControllers))
		{
			const auto vpadCtrl = InputManager::instance().get_vpad_controller(static_cast<size_t>(channel));
			dualGc = EvaluateEmulatedChannelDualBoundGcPolicy(vpadCtrl.get(), "VPAD", channel);
			if (dualGc.suppressInput)
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
		}
		const State curState = g_state.load(std::memory_order_acquire);
		if (curState == State::InMatchRollback && Smash4Spectate::IsActiveMatchPlayback())
		{
			if (!Smash4Spectate::TryGetActiveVpadInput(channel, hold, trig, release, lx, ly, rx, ry))
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
			}
			return true;
		}
		const MenuFilterSnapshot snap = SnapshotMenuFilterState(curState);
		if (snap.prompt == CodePromptKind::None &&
		    ConsumeModalCloseReleaseDrainAtomic(LocalPadSource::Vpad, channel, hold, release))
		{
			hold = trig = release = 0u;
			lx = ly = rx = ry = 0.0f;
			return true;
		}
		const bool inStageStrike = (curState == State::StageStriking) || g_inOnlineStageStrike.load(std::memory_order_acquire);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool isLaunching = (curState == State::LaunchingMatch);
		const LocalOnlinePadBinding activeB = LoadLocalOnlinePadBinding();
		const uint64_t frameNow = Rollback::GetBootSwapCount();
		const OnlinePadActivitySample padAct = ObserveCanonicalPadActivity(LocalPadSource::Vpad, channel, hold, lx, ly, rx, ry);
		const bool activeInputNow = HasActiveCanonicalInput(hold, lx, ly, rx, ry);
		const bool gcActiveNow = (activeB.source == LocalPadSource::GameCube) &&
		                         ((g_activeDeltaPhysicalGcInputMask.load(std::memory_order_acquire) & (1u << activeB.gcPort)) != 0u);
		const bool canSwitch = !dualGc.suppressSourceSwitch &&
		                       CanSwitchOnlineActivePad(true, gcActiveNow, frameNow,
		                                                g_localOnlinePadState.activePadLastActiveFrame.load(std::memory_order_acquire),
		                                                padAct.digitalRisingEdge);
		const PadChannelOnlineRoute route = EvaluatePadChannelOnlineRoute(
			LocalPadSource::Vpad, channel, activeB,
			snap.onlineCssSession, inStageStrike, inPractice, snap.prompt, isLaunching,
			activeInputNow, canSwitch);
		if (route == PadChannelOnlineRoute::NeutralizeSecondary)
		{
			hold = trig = release = 0u;
			lx = ly = rx = ry = 0.0f;
			return true;
		}
		bool menuModified = false;
		if (route == PadChannelOnlineRoute::RouteToOnlineFilter)
		{
			menuModified = FilterCanonicalMenuInput(
				LocalPadSource::Vpad, channel, hold, trig, release, lx, ly, rx, ry, &snap, !dualGc.suppressSourceSwitch, &padAct);
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (ShouldRunOfflineCssMiiSpecialsInputFilter(
		        route, menuModified, snap.onlineCssSession, snap.prompt,
		        inStageStrike, inPractice, isLaunching,
		        g_offlineCssMiiActive.load(std::memory_order_acquire)))
		{
			menuModified = FilterOfflineCssMiiSpecialsInput(
				LocalPadSource::Vpad, channel, hold, trig, release, lx, ly, rx, ry);
		}
#endif
#if defined(ENABLE_4GLORY_PLUGIN)
		if (curState != State::LaunchingMatch && IsForGloryMode() && ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() > 0)
		{
			if (ForGloryOnline::Extensions::ApplyOfflineVpadDelay(channel, hold, trig, release, lx, ly, rx, ry))
				menuModified = true;
		}
		if (!Rollback::IsResimulating())
			ForGloryOnline::InputDisplayUi::ObserveLocalVpad(channel, hold, lx, ly, rx, ry);
#endif
		return menuModified;
	}

	bool FilterKpadInput(int channel, uint8_t devType,
	                     uint32_t& hold, uint32_t& trig, uint32_t& release,
	                     float& lx, float& ly, float& rx, float& ry)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		if (ShouldSuppressVpadKpadForVirtualGcSelfTest(GetCachedSelfTestPadConfig())) [[unlikely]]
		{
			hold = trig = release = 0u;
			lx = ly = rx = ry = 0.0f;
			return true;
		}
		DualBoundGcPadDecision dualGc{};
		if (channel >= 0 && channel < static_cast<int>(InputManager::kMaxWPADControllers))
		{
			const auto wpadCtrl = InputManager::instance().get_wpad_controller(static_cast<size_t>(channel));
			dualGc = EvaluateEmulatedChannelDualBoundGcPolicy(wpadCtrl.get(), "KPAD", channel);
			if (dualGc.suppressInput)
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
		}
		const State curState = g_state.load(std::memory_order_acquire);
		const bool isWiimote = IsWiimoteCoreOrFreestyleDevType(devType);
		auto toCanonical = [&](uint32_t b) noexcept -> uint32_t {
			return isWiimote ? WiimoteButtonsToCanonical(b, devType) : ProButtonsToCanonical(b);
		};
		auto fromCanonical = [&](uint32_t v) noexcept -> uint32_t {
			return isWiimote ? CanonicalToWiimoteButtons(v, devType) : CanonicalToProButtons(v);
		};
		if (curState == State::InMatchRollback && Smash4Spectate::IsActiveMatchPlayback())
		{
			uint32_t chSp = 0u, ctSp = 0u, crSp = 0u;
			if (Smash4Spectate::TryGetActiveKpadCanonicalInput(channel, chSp, ctSp, crSp, lx, ly, rx, ry))
			{
				hold = fromCanonical(chSp);
				trig = fromCanonical(ctSp);
				release = fromCanonical(crSp);
			}
			else
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
			}
			return true;
		}
		const MenuFilterSnapshot snap = SnapshotMenuFilterState(curState);
		const bool inStageStrike = (curState == State::StageStriking) || g_inOnlineStageStrike.load(std::memory_order_acquire);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool isLaunching = (curState == State::LaunchingMatch);
		const LocalOnlinePadBinding activeB = LoadLocalOnlinePadBinding();
		const uint64_t frameNow = Rollback::GetBootSwapCount();
		uint32_t ch = toCanonical(hold);
		uint32_t ct = toCanonical(trig);
		uint32_t cr = toCanonical(release);
		if (snap.prompt == CodePromptKind::None &&
		    ConsumeModalCloseReleaseDrainAtomic(LocalPadSource::Kpad, channel, ch, cr))
		{
			hold = trig = release = 0u;
			lx = ly = rx = ry = 0.0f;
			return true;
		}
		const OnlinePadActivitySample padAct = ObserveCanonicalPadActivity(LocalPadSource::Kpad, channel, ch, lx, ly, rx, ry);
		const bool activeInputNow = HasActiveCanonicalInput(ch, lx, ly, rx, ry);
		const bool gcActiveNow = (activeB.source == LocalPadSource::GameCube) &&
		                         ((g_activeDeltaPhysicalGcInputMask.load(std::memory_order_acquire) & (1u << activeB.gcPort)) != 0u);
		const bool canSwitch = !dualGc.suppressSourceSwitch &&
		                       CanSwitchOnlineActivePad(true, gcActiveNow, frameNow,
		                                                g_localOnlinePadState.activePadLastActiveFrame.load(std::memory_order_acquire),
		                                                padAct.digitalRisingEdge);
		const PadChannelOnlineRoute route = EvaluatePadChannelOnlineRoute(
			LocalPadSource::Kpad, channel, activeB,
			snap.onlineCssSession, inStageStrike, inPractice, snap.prompt, isLaunching,
			activeInputNow, canSwitch);
		if (route == PadChannelOnlineRoute::NeutralizeSecondary)
		{
			hold = trig = release = 0u;
			lx = ly = rx = ry = 0.0f;
			return true;
		}
		bool modified = false;
		if (route == PadChannelOnlineRoute::RouteToOnlineFilter)
		{
			modified = FilterCanonicalMenuInput(
				LocalPadSource::Kpad, channel, ch, ct, cr, lx, ly, rx, ry, &snap, !dualGc.suppressSourceSwitch, &padAct);
			if (modified)
			{
				hold = fromCanonical(ch);
				trig = fromCanonical(ct);
				release = fromCanonical(cr);
			}
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (ShouldRunOfflineCssMiiSpecialsInputFilter(
		        route, modified, snap.onlineCssSession, snap.prompt,
		        inStageStrike, inPractice, isLaunching,
		        g_offlineCssMiiActive.load(std::memory_order_acquire)))
		{
			modified = FilterOfflineCssMiiSpecialsInput(
				LocalPadSource::Kpad, channel, ch, ct, cr, lx, ly, rx, ry);
			if (modified)
			{
				hold = fromCanonical(ch);
				trig = fromCanonical(ct);
				release = fromCanonical(cr);
			}
		}
#endif
#if defined(ENABLE_4GLORY_PLUGIN)
		if (curState != State::LaunchingMatch && IsForGloryMode() && ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() > 0)
		{
			if (ForGloryOnline::Extensions::ApplyOfflineKpadDelay(channel, hold, trig, release, lx, ly, rx, ry))
				modified = true;
		}
		if (!Rollback::IsResimulating())
			ForGloryOnline::InputDisplayUi::ObserveLocalKpad(channel, devType, hold, lx, ly, rx, ry);
#endif
		return modified;
	}

	bool ShouldBlockSecondaryGcAdapter()
	{
		// Unified 8-port filtering in FilterSingleGcAdapterPort / FilterGCAdapterPortsForAdapter
		// enforces single-active-port isolation across all 8 GC ports (Adapter #1 0..3 and
		// Adapter #2 4..7) during Online CSS / Stage Strike / modals / Practice, while in-match
		// rollback topology independently gates Adapter #2 via EvaluateHpadAdapter1Active.
		return false;
	}

	namespace
	{
		bool HasActiveGcPadInput(const GameCube::PadStatus& pad) noexcept
		{
			return pad.buttons != 0u ||
			       std::abs(static_cast<int>(pad.stickX) - 128) >= 35 ||
			       std::abs(static_cast<int>(pad.stickY) - 128) >= 35 ||
			       std::abs(static_cast<int>(pad.cStickX) - 128) >= 35 ||
			       std::abs(static_cast<int>(pad.cStickY) - 128) >= 35 ||
			       pad.triggerL >= 48u ||
			       pad.triggerR >= 48u;
		}

		void UpdatePerBitGcMasks(uint32_t globalPort, bool connected, bool activeNow, bool activeDeltaNow) noexcept
		{
			if (globalPort >= 8u)
				return;
			const uint8_t bit = static_cast<uint8_t>(1u << globalPort);
			uint8_t nextConnMask = 0u;
			if (connected)
				nextConnMask = static_cast<uint8_t>(g_connectedPhysicalGcPortMask.fetch_or(bit, std::memory_order_acq_rel) | bit);
			else
				nextConnMask = static_cast<uint8_t>(g_connectedPhysicalGcPortMask.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_acq_rel) & static_cast<uint8_t>(~bit));
			const bool mapControllers = GetConfig().emulated_usb_devices.gamecube_adapter_map_controllers.GetValue();
			EmulatedController::SetSuppressedGameCubePortMask(mapControllers ? 0u : nextConnMask);
			if (activeNow)
				g_activePhysicalGcInputMask.fetch_or(bit, std::memory_order_acq_rel);
			else
				g_activePhysicalGcInputMask.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_acq_rel);
			if (activeDeltaNow)
				g_activeDeltaPhysicalGcInputMask.fetch_or(bit, std::memory_order_acq_rel);
			else
				g_activeDeltaPhysicalGcInputMask.fetch_and(static_cast<uint8_t>(~bit), std::memory_order_acq_rel);
		}

		void FilterSingleGcAdapterPortInternal(uint32_t globalPort,
		                                       GameCube::PadStatus& pad,
		                                       uint8_t connectedPortMask,
		                                       const OnlinePadActivitySample* preObservedAct)
		{
			if (!g_enabled.load(std::memory_order_relaxed) || globalPort >= 8u)
				return;
			const bool connected = pad.IsConnected();
			const bool activeNow = connected && HasActiveGcPadInput(pad);
			const OnlinePadActivitySample gcAct = preObservedAct
				? *preObservedAct
				: ObserveGcPadActivity(globalPort, pad);
			const bool activeDeltaNow = connected && gcAct.activeDelta;
			UpdatePerBitGcMasks(globalPort, connected, activeNow, activeDeltaNow);
#if defined(ENABLE_4GLORY_PLUGIN)
			struct ScopedGcInputDisplayObserver
			{
				uint32_t port;
				const GameCube::PadStatus& ref;
				~ScopedGcInputDisplayObserver() noexcept
				{
					if (!Rollback::IsResimulating())
						ForGloryOnline::InputDisplayUi::ObserveLocalGcPad(port, ref);
				}
			} gcInputDisplayObserver{ globalPort, pad };
#endif
			const uint64_t frameNow = Rollback::GetBootSwapCount();
			if (activeDeltaNow)
				g_localOnlinePadState.gcPortLastActiveFrame[globalPort].store(frameNow, std::memory_order_release);

			const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
			const State curState = MatchLifecyclePhaseToState(curPhase);
			if (curPhase == MatchLifecyclePhase::ReturningToCss ||
			    curPhase == MatchLifecyclePhase::MatchEndedPendingExit ||
			    curPhase == MatchLifecyclePhase::ViewingResults)
			{
				return;
			}
			if (curPhase == MatchLifecyclePhase::LaunchingMatch || curState == State::LaunchingMatch)
			{
				if (connected)
				{
					pad.buttons = 0u;
					pad.stickX = 128u;
					pad.stickY = 128u;
					pad.cStickX = 128u;
					pad.cStickY = 128u;
					pad.triggerL = 0u;
					pad.triggerR = 0u;
				}
				const uint8_t activeGcMask = static_cast<uint8_t>(
					g_activeHumanSlotMask.load(std::memory_order_acquire) &
					g_gcSlotMask.load(std::memory_order_acquire));
				if (activeGcMask != 0u)
				{
					if ((activeGcMask & static_cast<uint8_t>(1u << globalPort)) != 0u)
						pad = GameCube::PadStatus::Neutral();
					else
						pad = GameCube::PadStatus{};
				}
				return;
			}
			if (curState == State::InMatchRollback)
			{
				if (Smash4Spectate::IsActiveMatchPlayback())
				{
					GameCube::PadStatus spPad{};
					if (Smash4Spectate::TryGetActiveGcInput(globalPort, spPad))
						pad = spPad;
					else
						pad = GameCube::PadStatus{};
					return;
				}
				// P4: Never hijack active local pad mid-match from another bumped GC port.
				const LocalOnlinePadBinding curB = LoadLocalOnlinePadBinding();
				if (connected && curB.source == LocalPadSource::GameCube && curB.gcPort == globalPort)
				{
					const bool activeInMatchGc =
						pad.buttons != 0u ||
						pad.triggerL >= kGcLrasTriggerThreshold ||
						pad.triggerR >= kGcLrasTriggerThreshold ||
						std::abs(static_cast<int>(pad.stickX) - 128) >= 35 ||
						std::abs(static_cast<int>(pad.stickY) - 128) >= 35;
					g_lastPrimaryHoldCanonical.store(activeInMatchGc ? GcPadToCanonicalInMatch(pad) : 0u, std::memory_order_relaxed);
					if (activeDeltaNow)
						g_localOnlinePadState.activePadLastActiveFrame.store(frameNow, std::memory_order_release);
				}
				return;
			}

			const MenuFilterSnapshot snap = SnapshotMenuFilterState(curState);
			if (snap.prompt == CodePromptKind::None)
			{
				const uint32_t gcDigitalHold = connected ? static_cast<uint32_t>(pad.buttons & 0x0FFFu) : 0u;
				if (ConsumeModalCloseReleaseDrainAtomic(
				        LocalPadSource::GameCube, static_cast<int>(globalPort), gcDigitalHold, 0u))
				{
					if (connected)
						pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
					return;
				}
			}
			const bool inStageStrike = (curState == State::StageStriking) || g_inOnlineStageStrike.load(std::memory_order_acquire);
			const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
			const bool blockOthers = ShouldFilterGcAdapterBlockSecondaryPorts(
				snap.onlineCssSession, snap.prompt != CodePromptKind::None, inStageStrike);

			uint8_t effConnMask = connectedPortMask;
			if (effConnMask == 0u)
				effConnMask = g_connectedPhysicalGcPortMask.load(std::memory_order_acquire);
			if (connected)
				effConnMask |= static_cast<uint8_t>(1u << globalPort);

			LocalOnlinePadBinding curB = LoadLocalOnlinePadBinding();
			bool isActivePort = false;

			if (inStageStrike)
			{
				LocalPadSource lockedSrc = static_cast<LocalPadSource>(g_sssLockedPadSource.load(std::memory_order_acquire));
				uint32_t lockedGc = g_sssLockedGcPort.load(std::memory_order_acquire) & 7u;
				if (lockedSrc != LocalPadSource::GameCube)
				{
					if (ShouldPromoteUnchosenGcOnStageSelect(curB.explicitlyChosen, lockedSrc, connected, static_cast<uint16_t>(gcAct.risingButtons)))
					{
						LocalOnlinePadBinding nextB = curB;
						nextB.source = LocalPadSource::GameCube;
						nextB.gcPort = static_cast<uint8_t>(globalPort);
						nextB.explicitlyChosen = true;
						StoreLocalOnlinePadBinding(nextB, /*allowCssCursorRebind=*/false);
						g_sssLockedPadSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
						g_sssLockedGcPort.store(globalPort, std::memory_order_release);
						g_localOnlinePadState.activePadLastActiveFrame.store(frameNow, std::memory_order_release);
						isActivePort = true;
					}
					else
					{
						if (connected)
							pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
						return;
					}
				}
				else if (globalPort == lockedGc)
				{
					if (connected)
					{
						isActivePort = true;
						if (activeDeltaNow)
							g_localOnlinePadState.activePadLastActiveFrame.store(frameNow, std::memory_order_release);
					}
				}
				else
				{
					// Locked to another GC port: never switch unless the locked port was physically unplugged.
					const bool lockedStillConnected = (effConnMask & static_cast<uint8_t>(1u << lockedGc)) != 0u;
					if (!lockedStillConnected && connected)
					{
						LocalOnlinePadBinding nextB = curB;
						nextB.source = LocalPadSource::GameCube;
						nextB.gcPort = static_cast<uint8_t>(globalPort);
						StoreLocalOnlinePadBinding(nextB, /*allowCssCursorRebind=*/false);
						g_sssLockedGcPort.store(globalPort, std::memory_order_release);
						isActivePort = true;
					}
					else
					{
						if (connected)
							pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
						return;
					}
				}
			}
			else
			{
				isActivePort = (curB.source == LocalPadSource::GameCube && curB.gcPort == globalPort);
				if (connected)
				{
					if (isActivePort)
					{
						if (activeDeltaNow)
						{
							if (!curB.explicitlyChosen)
							{
								curB.explicitlyChosen = true;
								StoreLocalOnlinePadBinding(curB, /*allowCssCursorRebind=*/false);
							}
							g_localOnlinePadState.activePadLastActiveFrame.store(frameNow, std::memory_order_release);
						}
					}
					else
					{
						const bool curGcConnected = (curB.source != LocalPadSource::GameCube) ||
						                            ((effConnMask & static_cast<uint8_t>(1u << curB.gcPort)) != 0u);
						const bool curGcActiveNow = (curB.source == LocalPadSource::GameCube) &&
						                            ((g_activeDeltaPhysicalGcInputMask.load(std::memory_order_acquire) & (1u << curB.gcPort)) != 0u);
						const uint64_t lastActF = g_localOnlinePadState.activePadLastActiveFrame.load(std::memory_order_acquire);
						bool wantSwitch = false;
						bool explicitSwitch = false;
						if (inPractice && (gcAct.risingButtons & GameCube::BTN_START) != 0u && !curGcActiveNow)
						{
							wantSwitch = true;
							explicitSwitch = true;
						}
						else if (blockOthers || inPractice)
						{
							// Online CSS / modals / Practice: ONLY switch on a rising-edge digital button press
							// after the current active pad has been idle for >= kOnlinePadSwitchIdleFrames
							// (or was physically unplugged). Zero stuck-button deadlocks or stick-drift hijacks!
							if (CanSwitchOnlineActivePad(curGcConnected, curGcActiveNow, frameNow, lastActF, gcAct.digitalRisingEdge))
							{
								wantSwitch = true;
								explicitSwitch = true;
							}
							else if (!curGcConnected && curB.source == LocalPadSource::GameCube)
							{
								wantSwitch = true;
								explicitSwitch = curB.explicitlyChosen;
							}
						}
						else
						{
							// Offline menus (Title / Main Menu / Online Menu): allow digital rising-edge or idle-guarded stick motion delta.
							if (CanSwitchOnlineActivePad(curGcConnected, curGcActiveNow, frameNow, lastActF, gcAct.activeDelta))
							{
								wantSwitch = true;
								explicitSwitch = true;
							}
							else if (!curGcConnected && curB.source == LocalPadSource::GameCube)
							{
								wantSwitch = true;
								explicitSwitch = curB.explicitlyChosen;
							}
						}
						if (wantSwitch)
						{
							LocalOnlinePadBinding nextB = curB;
							nextB.source = LocalPadSource::GameCube;
							nextB.gcPort = static_cast<uint8_t>(globalPort);
							nextB.explicitlyChosen = explicitSwitch;
							StoreLocalOnlinePadBinding(nextB, /*allowCssCursorRebind=*/snap.onlineCssSession);
							if (activeDeltaNow)
								g_localOnlinePadState.activePadLastActiveFrame.store(frameNow, std::memory_order_release);
							isActivePort = true;
						}
					}
				}
			}

			// Fast path: outside online CSS/modals/stage-strike/practice, leave all 8 GC ports unblocked
			// and apply optional guest-frame-stepped OfflineInputDelay when active.
			if (!blockOthers && !inPractice)
			{
#if defined(ENABLE_4GLORY_PLUGIN)
				if (connected && !snap.onlineCssSession && snap.prompt == CodePromptKind::None &&
				    curState != State::LaunchingMatch &&
				    g_offlineCssMiiActive.load(std::memory_order_acquire))
				{
					uint32_t ch = GcButtonsToCanonical(pad.buttons);
					uint32_t ct = 0u, cr = 0u;
					float lx = std::clamp((static_cast<float>(pad.stickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
					float ly = std::clamp((static_cast<float>(pad.stickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
					float rx = std::clamp((static_cast<float>(pad.cStickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
					float ry = std::clamp((static_cast<float>(pad.cStickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
					if (FilterOfflineCssMiiSpecialsInput(
					        LocalPadSource::GameCube, static_cast<int>(globalPort), ch, ct, cr, lx, ly, rx, ry))
					{
						if (ch == 0u && lx == 0.0f && ly == 0.0f && rx == 0.0f && ry == 0.0f)
						{
							pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
						}
						else
						{
							pad.buttons = CanonicalToGcButtons(ch);
							pad.stickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + lx * 100.0f)), 0, 255));
							pad.stickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + ly * 100.0f)), 0, 255));
							pad.cStickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + rx * 100.0f)), 0, 255));
							pad.cStickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + ry * 100.0f)), 0, 255));
						}
					}
				}
				if (connected && IsForGloryMode() && ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() > 0)
				{
					ForGloryOnline::OfflineGcPadSample s{};
					s.connected = true;
					s.buttons = pad.buttons;
					s.stickX = pad.stickX;
					s.stickY = pad.stickY;
					s.cStickX = pad.cStickX;
					s.cStickY = pad.cStickY;
					s.triggerL = pad.triggerL;
					s.triggerR = pad.triggerR;
					if (ForGloryOnline::Extensions::ApplyOfflineGcPortSampleDelay(static_cast<int>(globalPort), s))
					{
						pad.buttons = s.buttons;
						pad.stickX = s.stickX;
						pad.stickY = s.stickY;
						pad.cStickX = s.cStickX;
						pad.cStickY = s.cStickY;
						pad.triggerL = s.triggerL;
						pad.triggerR = s.triggerR;
					}
				}
#endif
				return;
			}

			if (!connected)
				return;
			if (!isActivePort)
			{
				if (ShouldNeutralizeInactiveGcPort(blockOthers, inPractice))
					pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
				return;
			}
			uint32_t ch = GcButtonsToCanonical(pad.buttons);
			uint32_t ct = 0u, cr = 0u;
			float lx = std::clamp((static_cast<float>(pad.stickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float ly = std::clamp((static_cast<float>(pad.stickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float rx = std::clamp((static_cast<float>(pad.cStickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float ry = std::clamp((static_cast<float>(pad.cStickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			if (FilterCanonicalMenuInput(LocalPadSource::GameCube, static_cast<int>(globalPort), ch, ct, cr, lx, ly, rx, ry, &snap, true, &gcAct))
			{
				if (ch == 0u && lx == 0.0f && ly == 0.0f && rx == 0.0f && ry == 0.0f)
				{
					pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
				}
				else
				{
					pad.buttons = CanonicalToGcButtons(ch);
					pad.stickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + lx * 100.0f)), 0, 255));
					pad.stickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + ly * 100.0f)), 0, 255));
					pad.cStickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + rx * 100.0f)), 0, 255));
					pad.cStickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround(128.0f + ry * 100.0f)), 0, 255));
				}
			}
		}
	} // namespace

	void FilterSingleGcAdapterPort(uint32_t globalPort,
	                               GameCube::PadStatus& pad,
	                               uint8_t connectedPortMask)
	{
		FilterSingleGcAdapterPortInternal(globalPort, pad, connectedPortMask, nullptr);
	}

	void FilterGCAdapterPortsForAdapter(uint32_t adapterIndex,
	                                    std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports)
	{
		if (!g_enabled.load(std::memory_order_relaxed) || adapterIndex >= 2u)
			return;
		const uint32_t basePort = adapterIndex * static_cast<uint32_t>(GameCube::kNumPorts);
		// Pre-update this adapter's 4 bits in both masks BEFORE evaluating individual ports so
		// an active Port 2..4 in the same packet is visible when Port 1 is checked first.
		// Observe each port's rising-edge / stick-motion-delta tracker ONCE here and pass the
		// sampled delta to FilterSingleGcAdapterPortInternal so edges are never double-consumed.
		uint8_t adapterConnBits = 0u;
		bool anyPreProcessed = false;
		bool anyUnprocessedConnected = false;
		std::array<OnlinePadActivitySample, GameCube::kNumPorts> portAct{};
		for (uint32_t p = 0u; p < static_cast<uint32_t>(GameCube::kNumPorts); ++p)
		{
			const uint32_t globalPort = basePort + p;
			const bool conn = ports[p].IsConnected();
			const bool act = conn && HasActiveGcPadInput(ports[p]);
			portAct[p] = ObserveGcPadActivity(globalPort, ports[p]);
			if (conn)
			{
				adapterConnBits |= static_cast<uint8_t>(1u << globalPort);
				if (ports[p].preProcessed)
					anyPreProcessed = true;
				else
					anyUnprocessedConnected = true;
			}
			UpdatePerBitGcMasks(globalPort, conn, act, conn && portAct[p].activeDelta);
		}
		const uint8_t otherAdapterMask = static_cast<uint8_t>(
			g_connectedPhysicalGcPortMask.load(std::memory_order_acquire) &
			static_cast<uint8_t>(~(0x0Fu << basePort)));
		const uint8_t fullConnMask = static_cast<uint8_t>(otherAdapterMask | adapterConnBits);
		const bool mixedSinglePortCall = anyPreProcessed && anyUnprocessedConnected;
		for (uint32_t p = 0u; p < static_cast<uint32_t>(GameCube::kNumPorts); ++p)
		{
			if (mixedSinglePortCall && ports[p].IsConnected() && !ports[p].preProcessed)
				continue;
			FilterSingleGcAdapterPortInternal(basePort + p, ports[p], fullConnMask, &portAct[p]);
		}
	}

	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports)
	{
		FilterGCAdapterPortsForAdapter(0u, ports);
	}

	bool ApplyOfflineGcSubframePacket(uint32_t port, GameCube::PadStatus* samples,
	                                  size_t& inOutCount, size_t capacity)
	{
#if defined(ENABLE_4GLORY_PLUGIN)
		if (!g_enabled.load(std::memory_order_relaxed) || !IsForGloryMode())
			return false;
		if (!samples || inOutCount == 0u || capacity == 0u || port >= 8u)
			return false;
		if (ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() <= 0)
			return false;

		const size_t n = std::min<size_t>({ inOutCount, capacity, ForGloryOnline::OfflineGcFramePacket::kMaxSamples });
		const GameCube::PadStatus templatePad = samples[n - 1u];

		ForGloryOnline::OfflineGcFramePacket pkt{};
		pkt.connected = templatePad.IsConnected();
		if (pkt.connected)
		{
			pkt.count = static_cast<uint8_t>(n);
			for (size_t i = 0u; i < n; ++i)
			{
				auto& dst = pkt.samples[i];
				dst.connected = samples[i].IsConnected();
				dst.buttons = samples[i].buttons;
				dst.stickX = samples[i].stickX;
				dst.stickY = samples[i].stickY;
				dst.cStickX = samples[i].cStickX;
				dst.cStickY = samples[i].cStickY;
				dst.triggerL = samples[i].triggerL;
				dst.triggerR = samples[i].triggerR;
			}
		}

		if (!ForGloryOnline::Extensions::ApplyOfflineGcSubframePacketDelay(static_cast<int>(port), pkt))
			return false;

		const size_t outN = std::min<size_t>({ static_cast<size_t>(pkt.count), capacity, ForGloryOnline::OfflineGcFramePacket::kMaxSamples });
		if (outN == 0u)
			return false;
		for (size_t i = 0u; i < outN; ++i)
		{
			GameCube::PadStatus outPad = templatePad;
			outPad.buttons = pkt.samples[i].buttons;
			outPad.stickX = pkt.samples[i].stickX;
			outPad.stickY = pkt.samples[i].stickY;
			outPad.cStickX = pkt.samples[i].cStickX;
			outPad.cStickY = pkt.samples[i].cStickY;
			outPad.triggerL = pkt.samples[i].triggerL;
			outPad.triggerR = pkt.samples[i].triggerR;
			samples[i] = outPad;
		}
		inOutCount = outN;
		return true;
#else
		(void)port;
		(void)samples;
		(void)inOutCount;
		(void)capacity;
		return false;
#endif
	}


} // namespace Smash4Online
