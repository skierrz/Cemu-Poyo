#include "Cafe/Online/Smash4/Smash4Internal.h"
#include "Cafe/Online/Smash4/Smash4ClipboardSanitizer.h"
#include "Cafe/Online/Smash4/Smash4OverlayUi.h"
#include "Cafe/OS/libs/nsyshid/GameCubeAdapter.h"
#include "Cafe/OS/libs/padscore/padscore.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "config/CemuConfig.h"
#include "input/InputManager.h"
#include "input/api/Controller.h"
#include "input/emulated/VPADController.h"
#include "input/emulated/WPADController.h"
#if defined(ENABLE_4GLORY_PLUGIN)
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#endif

namespace Rollback
{
	void SetActiveLocalKpadChannel(uint32_t channel) noexcept;
}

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
			if (!ec)
				return {};
			uint8_t gcPortMask = 0u;
			bool hasNonGc = false;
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
				else
				{
					hasNonGc = true;
				}
			}
			if (gcPortMask == 0u)
				return {};
			const bool mapControllers = GetConfig().emulated_usb_devices.gamecube_adapter_map_controllers.GetValue();
			const uint8_t connPhysMask = GetLiveConnectedPhysicalGcPortMask();
			const uint8_t activePhysMask = g_activePhysicalGcInputMask.load(std::memory_order_acquire);
			const DualBoundGcPadDecision d = EvaluateDualBoundGameCubeEmulatedPadPolicy(
				mapControllers, connPhysMask, activePhysMask, gcPortMask, hasNonGc);
			if (d.suppressInput && !g_loggedDualBoundGcSuppress.exchange(true, std::memory_order_acq_rel))
			{
				cemuLog_log(LogType::Force,
					"[Smash4Input] Suppressing duplicate <api>GameCube</api> {} ch={} (gcMask=0x{:02x}) while physical WUP-028 (mask=0x{:02x}) is active with GameCubeAdapterMapControllers=false",
					kindTag, channel, static_cast<unsigned>(gcPortMask), static_cast<unsigned>(connPhysMask));
			}
			return d;
		}

		struct MenuFilterSnapshot
		{
			bool onlineCssSession = false;
			bool onCssLive = false;
			bool inRoom = false;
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
			MenuFilterSnapshot snap{};
			{
				std::lock_guard lk(g_mtx);
				snap.onlineCssSession = g_onlineCssSession;
				snap.onCssLive = g_onCssLive;
				snap.inRoom = g_inRoomSessionMode;
				snap.locked = g_onlineCssLock || (curState == State::Searching) || g_roomLocalReady || g_pairedCssLocalReady;
				snap.barFocused = g_roomBarFocused;
				snap.prompt = g_codePrompt;
				snap.searchMode = g_activeSearchMode;
				snap.pairedPeerConnected = g_pairedCssPeerActive || g_directPeerConnected;
				snap.directCodeLatched = !g_activeConnectCode.empty();
				snap.isSearchingUnpaired = (curState == State::Searching) && !snap.pairedPeerConnected;
			}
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
			g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
			g_activeLocalGcPort.store(stPad.gcPort & 7u, std::memory_order_release);
			g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
			return;
		}
		if (stPad.mode == SelfTestPadMode::MappedKpad)
		{
			g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::Kpad), std::memory_order_release);
			g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
			return;
		}
		if (g_localSourceExplicitlyChosen.load(std::memory_order_acquire))
			return;
		uint32 physGcPort = 0u;
		const bool hasPhysGc = nsyshid::GameCubeAdapterDevice::TryDetectFirstConnectedPhysicalPort(physGcPort);
		const auto& im = InputManager::instance();
		const bool hasVpad0 = HasAnyMappedControl(im.get_vpad_controller(0).get());
		bool hasKpad0 = false;
		for (int ch = 0; ch < 4; ++ch)
		{
			if (HasAnyMappedControl(im.get_wpad_controller(ch).get()))
			{
				hasKpad0 = true;
				break;
			}
		}
		const auto curSrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
		const uint32_t curGcPort = g_activeLocalGcPort.load(std::memory_order_acquire);
		const auto resolved = ResolveInitialLocalPadSource(
			false, curSrc, curGcPort, hasPhysGc, physGcPort, hasVpad0, hasKpad0);
		g_activeLocalSource.store(static_cast<uint8_t>(resolved.source), std::memory_order_release);
		if (resolved.source == LocalPadSource::GameCube)
			g_activeLocalGcPort.store(hasPhysGc ? (physGcPort & 7u) : resolved.gcPort, std::memory_order_release);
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
			g_codePrompt = CodePromptKind::None;
			g_codePromptError.clear();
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
			g_btn08Widget.store(0u, std::memory_order_release);
			{
				std::lock_guard lk(g_mtx);
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_onlineCssSession = true;
				g_onCssLive = false;
				g_cssAutoJoinedThisEntry = false;
				g_cssUpdateFrame = 0;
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
				g_cssLastRoomLockSig = 0u;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_inRoomSessionMode = true;
				g_returningFromRoomMatch = false;
				g_inTwosPartyMode = false;
				g_lastRoomLocalSlot = -1;
				g_roomSlotTransitionFrame = 0;
				g_panelP1McForced = false;
				g_rulesSigInitialized = false;
				g_lastSyncedRulesSig.clear();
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
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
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
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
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
				g_codePrompt = CodePromptKind::None;
				g_codePromptError.clear();
				g_activeSearchMode = BrawlOnlineCore::SearchMode::Teams;
				g_roomLocalReady = false;
				g_onlineCssLock = false;
				g_roomBarFocused = false;
				g_inRoomSessionMode = true;
				g_returningFromRoomMatch = false;
				g_onlineCssSession = true;
				g_rulesSigInitialized = false;
				g_lastSyncedRulesSig.clear();
				g_filterSnapEpoch.fetch_add(1u, std::memory_order_release);
				if (needRebuild)
				{
					g_btn08Widget.store(0u, std::memory_order_release);
					g_onCssLive = false;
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
					g_cssLastRoomLockSig = 0u;
					g_cssAutoJoinedThisEntry = false;
					g_cssUpdateFrame = 0;
					g_lastRoomLocalSlot = -1;
					g_roomSlotTransitionFrame = 0;
					g_panelP1McForced = false;
					g_lastCommittedPanel.fill({});
					g_cssBoundLumenTexts.clear();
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

		bool FilterCanonicalMenuInput(LocalPadSource src, int gcPort,
		                              uint32_t& hold, uint32_t& trig, uint32_t& release,
		                              float& lx, float& ly, float& rx, float& ry,
		                              const MenuFilterSnapshot* preSnap = nullptr,
		                              bool allowSourceSwitch = true)
		{
			if (!g_enabled.load(std::memory_order_relaxed))
				return false;
			const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
			const State curState = MatchLifecyclePhaseToState(curPhase);
			if (curPhase == MatchLifecyclePhase::LaunchingMatch)
			{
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
			    ShouldBlockCanonicalInputForMeleeScene(
			        curPhase,
			        g_inMeleeScene.load(std::memory_order_acquire),
			        g_inPracticeQueue.load(std::memory_order_acquire)))
			{
				if (curPhase == MatchLifecyclePhase::ReturningToCss)
					Rollback::ResetActiveMappedShoulderRouting();
		Rollback::SetLastLocalMappedVpadHold(0u);
				// Hard-guard ReturningToCss, MatchEndedPendingExit, and MeleeScene: NEVER mutate
				// g_activeLocalSource or route CSS/menu inputs (such as START/LRAS held at match end)
				// into TriggerOnlineCssStart / StartMatchmaking!
				return false;
			}
			const bool inStageStrike = (curPhase == MatchLifecyclePhase::StageStriking) || g_inOnlineStageStrike.load(std::memory_order_acquire);
			if (allowSourceSwitch && !inStageStrike && HasActiveCanonicalInput(hold, lx, ly, rx, ry))
			{
				g_activeLocalSource.store(static_cast<uint8_t>(src), std::memory_order_release);
				if (src == LocalPadSource::GameCube && gcPort >= 0 && gcPort < 8)
					g_activeLocalGcPort.store(static_cast<uint32_t>(gcPort), std::memory_order_release);
				g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
			}
			if (curPhase == MatchLifecyclePhase::InMatchActive)
			{
				if (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == src &&
				    (src != LocalPadSource::GameCube || static_cast<uint32_t>(gcPort) == g_activeLocalGcPort.load(std::memory_order_acquire)))
				{
					g_lastInMatchVpadHold.store(hold, std::memory_order_relaxed);
					g_lastPrimaryHoldCanonical.store(hold, std::memory_order_relaxed);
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
				const LocalPadSource lockedSrc = static_cast<LocalPadSource>(g_sssLockedPadSource.load(std::memory_order_acquire));
				const uint32_t lockedGc = g_sssLockedGcPort.load(std::memory_order_acquire);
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
				const int chOrPort = (src == LocalPadSource::GameCube) ? gcPort : 0;
				const bool sssLive = (g_sssLifecycle.load(std::memory_order_acquire) == SssSceneLifecycle::Live);
				const uint32_t sssFrames = g_sssUpdateFrames.load(std::memory_order_acquire);
				StageSelectInputFilterResult res{};
				{
					std::lock_guard lk(g_mtx);
					const bool sssInteractiveReady = IsSssInteractiveReady(sssLive, g_sssIconGridPtr, sssFrames);
					res = EvaluateStageSelectControllerFilter(
						src, chOrPort, lockedSrc, lockedGc, anyonePicks,
						(hold & kBtnPlus) != 0u, g_sssStartNeedRelease, g_sssPrevPlusHeld,
						allowYOmegaToggle, sssInteractiveReady, allowBCloseDrawer, stripPageTurnLR);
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

			if (!onCss && prompt == CodePromptKind::None)
				return false;

			// Per-source edge/repeat tracking so idle VPAD polling never swallows KPAD/GC rising edges!
			const uint32_t srcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
			auto& st = g_srcInput[srcIdx];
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
								nextTab = (g_roomRulesTab + ((edgePress & kBtnR) ? 1 : 5)) % 6;
							}
							SetRoomRulesTab(nextTab);
						}
						const auto rm = GetEffectiveRoomSnapshot();
						int tab = 0;
						{
							std::lock_guard lk(g_mtx);
							tab = g_roomRulesTab;
						}
						if (tab == 3) // STAGE SWITCH: 7-column 2D D-pad cursor + A toggle + Y Loser-Picks-From-List
						{
							const auto& cat = GetStageCatalog();
							const int count = static_cast<int>(cat.size());
							if (count > 0)
							{
								constexpr int kCols = 7;
								const int rows = (count + kCols - 1) / kCols;
								int idx = 0;
								{
									std::lock_guard lk(g_mtx);
									idx = std::clamp(g_roomStageSwitchCursor, 0, count - 1);
									int r = idx / kCols;
									int c = idx % kCols;
									if (dirStep & kBtnLeft) c = (c + kCols - 1) % kCols;
									else if (dirStep & kBtnRight) c = (c + 1) % kCols;
									if (dirStep & kBtnUp) r = (r + rows - 1) % rows;
									else if (dirStep & kBtnDown) r = (r + 1) % rows;
									idx = std::clamp(r * kCols + c, 0, count - 1);
									g_roomStageSwitchCursor = idx;
								}
								if (edgePress & kBtnA)
									ToggleStageSwitchEntry(cat[idx].stageId);
							}
							if (edgePress & kBtnY)
							{
								if (rm.inRoom && !rm.isHost)
								{
									g_pendingCssSfx.store(3u, std::memory_order_release);
								}
								else
								{
									RoomRulesConfig cfgCopy{};
									{
										std::lock_guard lk(g_mtx);
										g_roomRules.stageChoice = (g_roomRules.stageChoice == 2u) ? 0u : 2u;
										cfgCopy = g_roomRules;
									}
									g_pendingCssSfx.store(1u, std::memory_order_release);
									PushRoomRulesToWire(cfgCopy, true, true);
								}
							}
						}
						else
						{
							if (tab == 0 && (edgePress & kBtnX))
							{
								OpenCodePrompt(CodePromptKind::RulesetCode);
							}
							else
							{
								int maxRows = 1;
								switch (tab)
								{
								case 0: maxRows = rm.set.active ? 7 : 6; break; // RULES
								case 1: maxRows = 5; break;                     // MORE RULES
								case 2: maxRows = 6; break;                     // MATCH SETUP
								case 4: maxRows = 2; break;                     // ITEMS
								case 5: maxRows = 1; break;                     // LOCAL
								default: maxRows = 1; break;
								}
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
							}
						}
						if (edgePress & (kBtnB | kBtnPlus))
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

			if (st.lastFrameConsumedByModal)
			{
				if (hold == 0u) st.lastFrameConsumedByModal = false;
				else { zeroAll(); return true; }
			}

			if (g_nativePopupOpen.load(std::memory_order_acquire))
				return false;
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
			if (g_inNativeRuleFlow.load(std::memory_order_acquire))
				return false;

			// ---- PRIORITY 2: Visible Room Bar & Slot Focus Mode on 4-Panel Room CSS ----
			if (onCss && inRoom && barFocused)
			{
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
										RoomSetSlot(slotIdx, false);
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
			if (onCss && newFrame && BrawlOnlineCore::IsAvailable() && g_coreInited)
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
					RoomSetSlot(kickSlot, false);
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

			// ---- PRIORITY 4: Locked / Searching State on Online CSS ----
			if (onCss && locked)
			{
				const bool inActiveTransition = IsCssVisualRefreshSuppressedDuringTransition() ||
				                                curState == State::LaunchingMatch ||
				                                curState == State::StageStriking;
				if (inActiveTransition)
				{
					// Fail completely closed during LaunchingMatch / StageStriking / Ready-To-Fight
					// CSS exit so neither A clicks nor B/ZR unready packets leak mid-transition.
					st.bHoldFramesWhileLocked = 0;
					zeroAll();
					return true;
				}

				const bool subWidgetOpen = HasActiveLocalCssSubWidget();
				bool pairedRematchLocked = false;
				bool charPickActiveCopy = false;
				bool charPickMyLockedCopy = false;
				bool pairedCssLocalReadyCopy = false;
				std::string pairedOppLocked;
				std::chrono::steady_clock::time_point searchStartCopy{};
				{
					std::lock_guard lk(g_mtx);
					pairedRematchLocked = !inRoom && curState != State::Searching &&
					                      (g_pairedRematchState == PairedRematchState::ActiveOnCss);
					charPickActiveCopy = g_charPickActive;
					charPickMyLockedCopy = g_charPickMyLocked;
					pairedCssLocalReadyCopy = g_pairedCssLocalReady;
					pairedOppLocked = g_pairedOpponentName;
					searchStartCopy = g_searchStartedAt;
				}
				const bool canBackOut = CanBackOutFromOnlineCss(
					curState, snap.searchMode, inRoom, pairedRematchLocked, charPickActiveCopy);
				const bool canUnready =
					(ResolveCssUnselectFighterAction(
						true, true, curState, snap.searchMode, inRoom,
						pairedRematchLocked, charPickMyLockedCopy) ==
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
					return consumedQuickChat;
				SeedInitialLocalPadSourceIfUnchosen();
				const auto primarySrc = static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire));
				const uint32_t primaryGcPort = g_activeLocalGcPort.load(std::memory_order_acquire);
				uint32_t cssF = 0;
				uint32_t transF = 0;
				bool hasOptTeams = false;
				BrawlOnlineCore::RoomTeamsMode optTeams = BrawlOnlineCore::RoomTeamsMode::Ffa;
				{
					std::lock_guard lk(g_mtx);
					cssF = g_cssUpdateFrame;
					transF = g_roomSlotTransitionFrame;
					hasOptTeams = g_roomOptHasTeams;
					optTeams = g_roomOptTeamsMode;
				}
				BrawlOnlineCore::RoomSnapshot rm{};
				if (inRoom)
					rm = GetEffectiveRoomSnapshot();
				const int localSlot = ResolveLocalCssCursorIdx(inRoom, rm.localSlot);
				const bool localSittingOut =
					(inRoom && localSlot >= 0 && localSlot < static_cast<int>(rm.slots.size()) &&
					 (rm.slots[localSlot].sittingOut || rm.slots[localSlot].watching));
				const bool inInitialAutoJoin = (cssF >= 22u && cssF <= 160u);
				const bool inTransitionAutoJoin = (inRoom && transF > 0u && cssF >= transF && cssF <= transF + 120u);
				const bool slotAlreadyJoined =
					(localSlot < 0) ||
					localSittingOut ||
					((ReadU8(kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride + 0x1Eu) == 2u) &&
					 IsLocalCursorActiveForSlot(localSlot));
				if (ShouldInjectCssAutoJoinA(
						src,
						static_cast<uint32_t>(std::max(gcPort, 0)),
						primarySrc,
						primaryGcPort,
						inInitialAutoJoin || inTransitionAutoJoin,
						slotAlreadyJoined,
						hold))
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

				bool consumedXY = false;
				bool consumedHoldZ = false;
				if (inRoom)
				{
					const uint32_t zSrcIdx = std::min<uint32_t>(static_cast<uint32_t>(src), 2u);
					g_unlockedZState[zSrcIdx].Reset();
					g_pairedUnlockedHoldZ[zSrcIdx].Reset(false);
					st.holdZClock.Reset();
					if (newFrame)
						(void)tickHoldZDisconnect();
					const auto activeTeams = (rm.inRoom && !hasOptTeams) ? rm.teamsMode : (hasOptTeams ? optTeams : rm.teamsMode);
					const bool enforceTeamColors = (activeTeams == BrawlOnlineCore::RoomTeamsMode::Teams ||
					                                activeTeams == BrawlOnlineCore::RoomTeamsMode::RandomTeams);
					if (enforceTeamColors && ((hold | trig | release) & (kBtnX | kBtnY)))
						consumedXY = true;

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
						if (enforceTeamColors && localSlot >= 0 && (edgePress & (kBtnX | kBtnY)))
						{
							const uint32_t sb = kVaCssSelectionBlock + static_cast<uint32_t>(localSlot) * kCssSlotStride;
							const uint8_t fid = ReadU8(sb + 0x18u + 0x02u);
							if (fid != 0xFFu)
							{
								const uint8_t maxC = ResolveFighterCostumeCount(fid);
								const uint8_t curCid = ReadU8(sb + 0x18u + 0x04u);
								const uint8_t team = (localSlot < static_cast<int>(rm.slots.size())) ? rm.slots[localSlot].team : 0u;
								std::vector<uint8_t> shades;
								for (uint8_t c = 0; c < maxC; ++c)
								{
									const uint8_t sc = PickTeamColorCostume(team, c, maxC);
									if (std::find(shades.begin(), shades.end(), sc) == shades.end())
										shades.push_back(sc);
								}
								if (!shades.empty())
								{
									const int delta = (edgePress & kBtnX) ? 1 : -1;
									int curIdx = 0;
									for (int i = 0; i < static_cast<int>(shades.size()); ++i)
										if (shades[i] == curCid) { curIdx = i; break; }
									const uint8_t nextCid = shades[(curIdx + delta + static_cast<int>(shades.size())) % static_cast<int>(shades.size())];
									WriteU8(sb + 0x18u + 0x04u, nextCid);
									WriteU8(sb + 0x18u + 0x08u, nextCid);
									{
										std::lock_guard lk(g_mtx);
										g_localLiveCostumeId = nextCid;
										g_rememberedCostumeId = nextCid;
										g_pendingLocalCommit = true;
										g_pendingLocalCommitSlot = localSlot;
										g_pendingLocalCommitFid = fid;
										g_pendingLocalCommitCid = nextCid;
										g_pendingLocalCommitTeam = team;
									}
									g_pendingCssSfx.store(1u, std::memory_order_release);
								}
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
							consumedQuickChat = true; // mark modified so synthetic short-Z tap writes back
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
							consumedQuickChat = true;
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

				bool modified = consumedQuickChat;
				if (consumedHoldZ)
				{
					hold &= ~kBtnZR;
					trig &= ~kBtnZR;
					release &= ~kBtnZR;
					modified = true;
				}
				if (consumedXY)
				{
					hold &= ~(kBtnX | kBtnY);
					trig &= ~(kBtnX | kBtnY);
					release &= ~(kBtnX | kBtnY);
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
		if (channel != 0)
		{
			const MenuFilterSnapshot snap = SnapshotMenuFilterState(curState);
			const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
			if (ShouldRouteSecondaryPadChannelToOnlineFilter(channel, inPractice, snap.prompt))
			{
				return FilterCanonicalMenuInput(LocalPadSource::Vpad, -1, hold, trig, release, lx, ly, rx, ry, &snap, !dualGc.suppressSourceSwitch);
			}
			const bool block = snap.onlineCssSession || snap.prompt != CodePromptKind::None;
			if (block || curState == State::StageStriking || curState == State::LaunchingMatch ||
			    g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode() && ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() > 0)
				return ForGloryOnline::Extensions::ApplyOfflineVpadDelay(channel, hold, trig, release, lx, ly, rx, ry);
#endif
			return false;
		}
		const bool menuModified = FilterCanonicalMenuInput(LocalPadSource::Vpad, -1, hold, trig, release, lx, ly, rx, ry, nullptr, !dualGc.suppressSourceSwitch);
#if defined(ENABLE_4GLORY_PLUGIN)
		if (curState != State::LaunchingMatch && IsForGloryMode() && ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() > 0)
		{
			if (ForGloryOnline::Extensions::ApplyOfflineVpadDelay(channel, hold, trig, release, lx, ly, rx, ry))
				return true;
		}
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
		auto noteActiveKpadChannelIfMenuActive = [&](uint32_t canonHold) noexcept {
			if (dualGc.suppressSourceSwitch)
				return;
			if (channel < 0 || channel >= static_cast<int>(InputManager::kMaxWPADControllers))
				return;
			const MatchLifecyclePhase phaseNow = GetMatchLifecyclePhase();
			if (phaseNow == MatchLifecyclePhase::LaunchingMatch ||
			    phaseNow == MatchLifecyclePhase::ReturningToCss ||
			    phaseNow == MatchLifecyclePhase::MatchEndedPendingExit ||
			    phaseNow == MatchLifecyclePhase::InMatchActive ||
			    phaseNow == MatchLifecyclePhase::StageStriking ||
			    g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				return;
			}
			if (HasActiveCanonicalInput(canonHold, lx, ly, rx, ry))
				Rollback::SetActiveLocalKpadChannel(static_cast<uint32_t>(channel));
		};
		if (channel != 0)
		{
			const MenuFilterSnapshot snap = SnapshotMenuFilterState(curState);
			const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
			if (ShouldRouteSecondaryPadChannelToOnlineFilter(channel, inPractice, snap.prompt))
			{
				uint32_t ch = toCanonical(hold);
				uint32_t ct = toCanonical(trig);
				uint32_t cr = toCanonical(release);
				noteActiveKpadChannelIfMenuActive(ch);
				if (FilterCanonicalMenuInput(LocalPadSource::Kpad, -1, ch, ct, cr, lx, ly, rx, ry, &snap, !dualGc.suppressSourceSwitch))
				{
					hold = fromCanonical(ch);
					trig = fromCanonical(ct);
					release = fromCanonical(cr);
					return true;
				}
				return false;
			}
			const bool block = snap.onlineCssSession || snap.prompt != CodePromptKind::None;
			if (block || curState == State::StageStriking || curState == State::LaunchingMatch ||
			    g_inOnlineStageStrike.load(std::memory_order_acquire))
			{
				hold = trig = release = 0u;
				lx = ly = rx = ry = 0.0f;
				return true;
			}
			noteActiveKpadChannelIfMenuActive(toCanonical(hold));
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode() && ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() > 0)
				return ForGloryOnline::Extensions::ApplyOfflineKpadDelay(channel, hold, trig, release, lx, ly, rx, ry);
#endif
			return false;
		}
		uint32_t ch = toCanonical(hold);
		uint32_t ct = toCanonical(trig);
		uint32_t cr = toCanonical(release);
		noteActiveKpadChannelIfMenuActive(ch);
		bool modified = FilterCanonicalMenuInput(LocalPadSource::Kpad, -1, ch, ct, cr, lx, ly, rx, ry, nullptr, !dualGc.suppressSourceSwitch);
		if (modified)
		{
			hold = fromCanonical(ch);
			trig = fromCanonical(ct);
			release = fromCanonical(cr);
		}
#if defined(ENABLE_4GLORY_PLUGIN)
		if (curState != State::LaunchingMatch && IsForGloryMode() && ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() > 0)
		{
			if (ForGloryOnline::Extensions::ApplyOfflineKpadDelay(channel, hold, trig, release, lx, ly, rx, ry))
				modified = true;
		}
#endif
		return modified;
	}

	bool ShouldBlockSecondaryGcAdapter()
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return false;
		const SelfTestPadConfig stPad = GetCachedSelfTestPadConfig();
		if (stPad.mode == SelfTestPadMode::GcPort && stPad.gcPort >= 4u) [[unlikely]]
			return false;
		const State curState = GetState();
		const MenuFilterSnapshot snap = SnapshotMenuFilterState(curState);
		const bool inStageStrike = (curState == State::StageStriking) ||
		                           g_inOnlineStageStrike.load(std::memory_order_acquire);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		return ShouldFilterGcAdapterBlockSecondaryPorts(
		           snap.onlineCssSession, snap.prompt != CodePromptKind::None, inStageStrike) ||
		       inPractice;
	}

	void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>& ports)
	{
		if (!g_enabled.load(std::memory_order_relaxed))
			return;
		// Track connected & actively-driven physical WUP-028 ports so FilterKpadInput/FilterVpadInput
		// never let a duplicate <api>GameCube</api> emulated profile race g_activeLocalSource (#292/#293).
		{
			uint8_t connMask = 0u;
			uint8_t actMask = 0u;
			for (int p = 0; p < static_cast<int>(GameCube::kNumPorts) && p < 8; ++p)
			{
				if (!ports[p].IsConnected())
					continue;
				connMask |= static_cast<uint8_t>(1u << p);
				if (ports[p].buttons != 0u ||
				    std::abs(static_cast<int>(ports[p].stickX) - 128) >= 35 ||
				    std::abs(static_cast<int>(ports[p].stickY) - 128) >= 35 ||
				    std::abs(static_cast<int>(ports[p].cStickX) - 128) >= 35 ||
				    std::abs(static_cast<int>(ports[p].cStickY) - 128) >= 35 ||
				    ports[p].triggerL >= 48u ||
				    ports[p].triggerR >= 48u)
				{
					actMask |= static_cast<uint8_t>(1u << p);
				}
			}
			g_connectedPhysicalGcPortMask.store(connMask, std::memory_order_release);
			g_activePhysicalGcInputMask.store(actMask, std::memory_order_release);
		}
		const MatchLifecyclePhase curPhase = GetMatchLifecyclePhase();
		const State curState = MatchLifecyclePhaseToState(curPhase);
		if (curPhase == MatchLifecyclePhase::ReturningToCss ||
		    curPhase == MatchLifecyclePhase::MatchEndedPendingExit)
		{
			return;
		}
		if (curPhase == MatchLifecyclePhase::LaunchingMatch || curState == State::LaunchingMatch)
		{
			// Neutralize all live GC inputs during pre-Frame-0 launch WITHOUT mutating g_activeLocalSource.
			for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
			{
				if (!ports[p].IsConnected())
					continue;
				ports[p].buttons = 0u;
				ports[p].stickX = 128u;
				ports[p].stickY = 128u;
				ports[p].cStickX = 128u;
				ports[p].cStickY = 128u;
				ports[p].triggerL = 0u;
				ports[p].triggerR = 0u;
			}
			// Present identical connected-neutral HPAD port topology across all PCs during
			// pre-Frame-0 MeleeScene load (State 0x60..0x63 -> State_Unpaused tick=1..12) so
			// 1-controller vs 2-controller / VPAD PCs never diverge via ports[1] hot-plug at Frame 0.
			const uint8_t activeGcMask = static_cast<uint8_t>(
				g_activeHumanSlotMask.load(std::memory_order_acquire) &
				g_gcSlotMask.load(std::memory_order_acquire));
			if (activeGcMask != 0u)
			{
				for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
				{
					if (p < 8 && (activeGcMask & (1u << p)) != 0u)
						ports[p] = GameCube::PadStatus::Neutral();
					else
						ports[p] = GameCube::PadStatus{};
				}
			}
			return;
		}
		if (curState == State::InMatchRollback)
		{
			for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
			{
				if (!ports[p].IsConnected())
					continue;
				const bool activeInMatchGc =
					ports[p].buttons != 0u ||
					ports[p].triggerL >= kGcLrasTriggerThreshold ||
					ports[p].triggerR >= kGcLrasTriggerThreshold ||
					std::abs(static_cast<int>(ports[p].stickX) - 128) >= 35 ||
					std::abs(static_cast<int>(ports[p].stickY) - 128) >= 35;
				if (activeInMatchGc)
				{
					g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
					g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
					g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
					g_lastPrimaryHoldCanonical.store(GcPadToCanonicalInMatch(ports[p]), std::memory_order_relaxed);
				}
				else if (static_cast<LocalPadSource>(g_activeLocalSource.load(std::memory_order_acquire)) == LocalPadSource::GameCube &&
				         static_cast<uint32_t>(p) == g_activeLocalGcPort.load(std::memory_order_acquire))
				{
					g_lastPrimaryHoldCanonical.store(0u, std::memory_order_relaxed);
				}
			}
			return;
		}

		const MenuFilterSnapshot snap = SnapshotMenuFilterState(curState);
		const bool inStageStrike = (curState == State::StageStriking) || g_inOnlineStageStrike.load(std::memory_order_acquire);
		const bool inPractice = g_inPracticeQueue.load(std::memory_order_acquire);
		const bool blockOthers = ShouldFilterGcAdapterBlockSecondaryPorts(
			snap.onlineCssSession, snap.prompt != CodePromptKind::None, inStageStrike);

		const auto hasActiveGcInput = [](const GameCube::PadStatus& pad) noexcept -> bool {
			return pad.buttons != 0u ||
			       std::abs(static_cast<int>(pad.stickX) - 128) >= 35 ||
			       std::abs(static_cast<int>(pad.stickY) - 128) >= 35 ||
			       std::abs(static_cast<int>(pad.cStickX) - 128) >= 35 ||
			       std::abs(static_cast<int>(pad.cStickY) - 128) >= 35 ||
			       pad.triggerL >= 48u ||
			       pad.triggerR >= 48u;
		};

		int activePort = static_cast<int>(inStageStrike
			? g_sssLockedGcPort.load(std::memory_order_acquire)
			: g_activeLocalGcPort.load(std::memory_order_acquire));
		if (inStageStrike)
		{
			LocalPadSource lockedSrc = static_cast<LocalPadSource>(g_sssLockedPadSource.load(std::memory_order_acquire));
			if (lockedSrc != LocalPadSource::GameCube)
			{
				const bool explicitlyChosen = g_localSourceExplicitlyChosen.load(std::memory_order_acquire);
				int promotedPort = -1;
				if (!explicitlyChosen)
				{
					for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
					{
						if (ShouldPromoteUnchosenGcOnStageSelect(
								explicitlyChosen, lockedSrc, ports[p].IsConnected(), ports[p].buttons))
						{
							promotedPort = p;
							break;
						}
					}
				}
				if (promotedPort >= 0)
				{
					g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
					g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
					g_activeLocalGcPort.store(static_cast<uint32_t>(promotedPort), std::memory_order_release);
					g_sssLockedPadSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
					g_sssLockedGcPort.store(static_cast<uint32_t>(promotedPort), std::memory_order_release);
					activePort = promotedPort;
					lockedSrc = LocalPadSource::GameCube;
				}
				else
				{
					// Locked to VPAD or KPAD during StageSelectScene: neutralize ALL GC ports so zero
					// GC stick drift or secondary plugs can fight over the local cursor.
					for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
					{
						if (ports[p].IsConnected())
							ports[p] = GameCube::PadStatus::Neutral(ports[p].type, ports[p].rumblePower);
					}
					return;
				}
			}
			// Locked to GameCube: NEVER switch activePort unless the locked port was physically unplugged.
			if (activePort < 0 || activePort >= static_cast<int>(GameCube::kNumPorts) || !ports[activePort].IsConnected())
			{
				int fallbackPort = -1;
				for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
				{
					if (ports[p].IsConnected())
					{
						fallbackPort = p;
						break;
					}
				}
				if (fallbackPort >= 0)
				{
					activePort = fallbackPort;
					g_sssLockedGcPort.store(static_cast<uint32_t>(activePort), std::memory_order_release);
					g_activeLocalGcPort.store(static_cast<uint32_t>(activePort), std::memory_order_release);
				}
				else
				{
					g_sssLockedPadSource.store(static_cast<uint8_t>(LocalPadSource::Vpad), std::memory_order_release);
					return;
				}
			}
		}
		else if (activePort < 0 || activePort >= static_cast<int>(GameCube::kNumPorts) || !ports[activePort].IsConnected())
		{
			for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
			{
				if (ports[p].IsConnected())
				{
					activePort = p;
					g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
					break;
				}
			}
		}
		else
		{
			bool switchedToPracticeStart = false;
			if (inPractice && (ports[activePort].buttons & GameCube::BTN_START) == 0u)
			{
				for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
				{
					if (p != activePort && ports[p].IsConnected() && (ports[p].buttons & GameCube::BTN_START) != 0u)
					{
						activePort = p;
						g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
						g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
						g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
						switchedToPracticeStart = true;
						break;
					}
				}
			}
			if (!switchedToPracticeStart && !hasActiveGcInput(ports[activePort]))
			{
				for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
				{
					if (p != activePort && ports[p].IsConnected() && hasActiveGcInput(ports[p]))
					{
						activePort = p;
						g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
						g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
						g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
						break;
					}
				}
			}
		}

		// Fast path: when outside online CSS/modals/stage-strike/practice, only track active local pad source
		// (and apply optional local OfflineInputDelay strictly when GetEffectiveOfflineInputDelayFrames() > 0).
		if (!blockOthers && !inPractice)
		{
			if (activePort >= 0 && activePort < static_cast<int>(GameCube::kNumPorts) && ports[activePort].IsConnected())
			{
				if (hasActiveGcInput(ports[activePort]))
				{
					g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
					g_activeLocalGcPort.store(static_cast<uint32_t>(activePort), std::memory_order_release);
					g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
				}
			}
#if defined(ENABLE_4GLORY_PLUGIN)
			if (IsForGloryMode() && ForGloryOnline::Extensions::GetEffectiveOfflineInputDelayFrames() > 0)
			{
				bool anyPreProcessed = false;
				bool anyUnprocessedConnected = false;
				for (size_t p = 0u; p < GameCube::kNumPorts && p < 4u; ++p)
				{
					if (!ports[p].IsConnected())
						continue;
					if (ports[p].preProcessed)
						anyPreProcessed = true;
					else
						anyUnprocessedConnected = true;
				}
				if (anyPreProcessed && anyUnprocessedConnected)
				{
					// Single-port USB subframe ring call from nn_hpad: delay ONLY the real preProcessed
					// port(s) without disturbing other ports' rings via synthetic Neutral placeholders.
					for (size_t p = 0u; p < GameCube::kNumPorts && p < 4u; ++p)
					{
						if (!ports[p].IsConnected() || !ports[p].preProcessed)
							continue;
						ForGloryOnline::OfflineGcPadSample s{};
						s.connected = true;
						s.buttons = ports[p].buttons;
						s.stickX = ports[p].stickX;
						s.stickY = ports[p].stickY;
						s.cStickX = ports[p].cStickX;
						s.cStickY = ports[p].cStickY;
						s.triggerL = ports[p].triggerL;
						s.triggerR = ports[p].triggerR;
						if (ForGloryOnline::Extensions::ApplyOfflineGcPortSampleDelay(static_cast<int>(p), s))
						{
							ports[p].buttons = s.buttons;
							ports[p].stickX = s.stickX;
							ports[p].stickY = s.stickY;
							ports[p].cStickX = s.cStickX;
							ports[p].cStickY = s.cStickY;
							ports[p].triggerL = s.triggerL;
							ports[p].triggerR = s.triggerR;
						}
					}
				}
				else
				{
					std::array<ForGloryOnline::OfflineGcPadSample, 4> samples{};
					for (size_t p = 0u; p < GameCube::kNumPorts && p < 4u; ++p)
					{
						if (!ports[p].IsConnected())
							continue;
						samples[p].connected = true;
						samples[p].buttons = ports[p].buttons;
						samples[p].stickX = ports[p].stickX;
						samples[p].stickY = ports[p].stickY;
						samples[p].cStickX = ports[p].cStickX;
						samples[p].cStickY = ports[p].cStickY;
						samples[p].triggerL = ports[p].triggerL;
						samples[p].triggerR = ports[p].triggerR;
					}
					ForGloryOnline::Extensions::ApplyOfflineGcPadSamplesDelay(samples);
					for (size_t p = 0u; p < GameCube::kNumPorts && p < 4u; ++p)
					{
						if (!ports[p].IsConnected() || !samples[p].connected)
							continue;
						ports[p].buttons = samples[p].buttons;
						ports[p].stickX = samples[p].stickX;
						ports[p].stickY = samples[p].stickY;
						ports[p].cStickX = samples[p].cStickX;
						ports[p].cStickY = samples[p].cStickY;
						ports[p].triggerL = samples[p].triggerL;
						ports[p].triggerR = samples[p].triggerR;
					}
				}
			}
#endif
			return;
		}

		// Detect single-port USB subframe ring calls from nn_hpad (where the active drained port
		// has preProcessed==true while other connected ports are synthetic Neutral placeholders with
		// preProcessed==false) so draining another port never feeds a fake Neutral() into
		// FilterCanonicalMenuInput and resets active hold/cancel counters (practiceCancelHoldFrames, holdZ).
		bool anyPreProcessedPort = false;
		for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
		{
			if (ports[p].IsConnected() && ports[p].preProcessed)
			{
				anyPreProcessedPort = true;
				break;
			}
		}

		for (int p = 0; p < static_cast<int>(GameCube::kNumPorts); ++p)
		{
			auto& pad = ports[p];
			if (!pad.IsConnected())
				continue;
			if (p != activePort)
			{
				if (blockOthers)
					pad = GameCube::PadStatus::Neutral(pad.type, pad.rumblePower);
				continue;
			}
			if (anyPreProcessedPort && !pad.preProcessed)
				continue;
			if (!inStageStrike && hasActiveGcInput(pad))
			{
				g_activeLocalSource.store(static_cast<uint8_t>(LocalPadSource::GameCube), std::memory_order_release);
				g_activeLocalGcPort.store(static_cast<uint32_t>(p), std::memory_order_release);
				g_localSourceExplicitlyChosen.store(true, std::memory_order_release);
			}
			uint32_t ch = GcButtonsToCanonical(pad.buttons);
			uint32_t ct = 0u, cr = 0u;
			float lx = std::clamp((static_cast<float>(pad.stickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float ly = std::clamp((static_cast<float>(pad.stickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float rx = std::clamp((static_cast<float>(pad.cStickX) - 128.0f) / 100.0f, -1.0f, 1.0f);
			float ry = std::clamp((static_cast<float>(pad.cStickY) - 128.0f) / 100.0f, -1.0f, 1.0f);
			if (FilterCanonicalMenuInput(LocalPadSource::GameCube, p, ch, ct, cr, lx, ly, rx, ry, &snap))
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
	}


} // namespace Smash4Online
