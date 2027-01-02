#pragma once

// Modular 4Glory extensions mounted into Bella's Smash4Online plugin when --4glory is active:
//   1. Pure Online Network Menus ticker & header MSBT override resolution
//      (delegating to smash4_online::default_online_menu_msbt_override + format_online_menu_header)
//   2. Pure in-place Ranked & dead-tile click gating
//      (delegating to smash4_online::evaluate_wave1_queue_gate + online_menu_coming_soon_popup)
//   3. SaveUnlockPlugin (non-destructive 100% unlock + disk-write sanitizer covering both
//      kUnlockProtectedSpans AND {kModRulesetProtectedSpan.start, kOptionsNoticeFlagsOff + 4u})
//   4. ModRulesetPlugin (Option 2 4xM 4-stock / 8-min + legal random stage mask)
//   5. RankedSssPlugin (16:9 Hero-Preview Ranked SSS + RankedOpponentVisibility)

#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4HostAdapter.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"

#include "smash4_online/guest_layout.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/plugins/online_menu_plugin.h"
#include "smash4_online/stage_strike_state.h"
#include "smash4_online/wave1_policy.h"
#include "smash4_online/wiiunet_compat.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace PoyoBridge
{
	struct GuestHookContext;
	enum class GuestHookAction : uint8_t;
}

namespace ForGloryOnline::Extensions
{
	// Verified USA v304 MenuView vtable constants.
	inline constexpr uint32_t kVtblMenuViewWifiScene = 0x1010F20Cu;
	inline constexpr uint32_t kVtblMenuViewWifiFriendSubScene = 0x1010EFE0u;
	inline constexpr uint32_t kVtblMenuViewWifiOtherScene = 0x1010F05Cu;

	enum class OnlineMenuClickOutcome : uint8_t
	{
		PassThrough = 0,
		BlockedWithPopup = 1,
	};

	inline uint32_t ResolveOnlineMenuViewIdx(uint32_t activeViewVtbl, int32_t activeMenuViewId) noexcept
	{
		if (activeViewVtbl == kVtblMenuViewWifiScene)
			return smash4_online::guest_layout::kMenuViewWifiTop;
		if (activeViewVtbl == kVtblMenuViewWifiFriendSubScene)
			return smash4_online::guest_layout::kMenuViewWifiFriends;
		if (activeViewVtbl == kVtblMenuViewWifiOtherScene)
			return smash4_online::guest_layout::kMenuViewWifiAnyone;
		if (activeMenuViewId >= 0)
			return static_cast<uint32_t>(activeMenuViewId);
		return smash4_online::guest_layout::kMenuViewUnknown;
	}

	// Resolves 4Glory MSBT overrides for Online Network Menus (header + tile labels + tickers).
	// Returns std::nullopt if label is not an Online Network Menu label handled by 4Glory.
	inline std::optional<std::string> ResolveOnlineMenuOverrideText(
		std::string_view label,
		uint32_t activeViewIdx,
		std::string_view displayName,
		std::string_view connectCode,
		const smash4_online::Wave1QueueGatePolicy& policy)
	{
		if (label == smash4_online::plugins::online_menu_v304::kMsbtWifiHeaderTitle)
		{
			return smash4_online::plugins::format_online_menu_header(displayName, connectCode);
		}
		if (label == smash4_online::plugins::online_menu_v304::kMsbtWifiOtherHeaderTitle)
		{
			return std::string("Matchmaking");
		}
		if (label == smash4_online::plugins::online_menu_v304::kMsbtConnectingPopup)
		{
			return std::string("Connecting to 4Glory...");
		}
		const std::string_view ov = smash4_online::default_online_menu_msbt_override(label, activeViewIdx, policy);
		if (!ov.empty())
			return std::string(ov);
		return std::nullopt;
	}

	// Evaluates whether clicking a tile on MenuViewWifiScene / MenuViewWifiOtherScene
	// should be blocked in-place (keeping menu active with zero softlock) and show a notice popup.
	inline OnlineMenuClickOutcome EvaluateOnlineMenuButtonClick(
		uint32_t vtable,
		uint32_t globalButtonId,
		const smash4_online::Wave1QueueGatePolicy& policy,
		std::string& outNotice)
	{
		outNotice.clear();
		if (vtable == kVtblMenuViewWifiScene)
		{
			// Verified USA v304 MenuViewWifiScene::registerButtons (0x02C8CDB4..0x02C8CE40):
			//   13=With Friends (3), 14=With Anyone (4), 15=Conquest/Events (5),
			//   16=Tourney (6), 17=Spectate (7), 18/19=Internet Options (8), 20=Share (9).
			uint32_t actionId = 0u;
			switch (globalButtonId)
			{
			case 15u: actionId = smash4_online::kWifiTopActionEvents; break;
			case 16u: actionId = smash4_online::kWifiTopActionTourney; break;
			case 17u: actionId = smash4_online::kWifiTopActionSpectate; break;
			case 18u: actionId = smash4_online::kWifiTopActionOptions; break;
			case 19u: actionId = smash4_online::kWifiTopActionOptions; break;
			case 20u: actionId = smash4_online::kWifiTopActionShare; break;
			default: break;
			}
			if (actionId != 0u)
			{
				const std::string_view pop = smash4_online::online_menu_coming_soon_popup(
					smash4_online::guest_layout::kMenuViewWifiTop, actionId);
				outNotice = !pop.empty() ? std::string(pop) : std::string("Coming soon in a future 4Glory update!");
				return OnlineMenuClickOutcome::BlockedWithPopup;
			}
		}
		if (vtable == kVtblMenuViewWifiOtherScene)
		{
			if (globalButtonId == 23u)
			{
				if (!smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kForGlory1v1, policy, outNotice))
					return OnlineMenuClickOutcome::BlockedWithPopup;
			}
			else if (globalButtonId == 24u)
			{
				if (!smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kRanked1v1, policy, outNotice))
					return OnlineMenuClickOutcome::BlockedWithPopup;
			}
		}
		return OnlineMenuClickOutcome::PassThrough;
	}

	// Evaluates any Ranked queue entry (Ranked 1v1 or Ranked 2v2 across Vanilla, 4xM 1.8.2,
	// and any Ranked-enabled mod) under the resolved Wave1QueueGatePolicy so missing Smash 4
	// USA DLC always triggers the native Smash 4 PopupManager notice and never queues Ranked.
	inline OnlineMenuClickOutcome EvaluateRankedQueueClick(
		bool /*isRanked2v2*/,
		const smash4_online::Wave1QueueGatePolicy& policy,
		std::string& outNotice)
	{
		outNotice.clear();
		if (!smash4_online::evaluate_ranked_dlc_gate(true, policy.has_full_ranked_dlc, outNotice))
			return OnlineMenuClickOutcome::BlockedWithPopup;
		if (!smash4_online::evaluate_wave1_queue_gate(smash4_online::MatchQueueMode::kRanked1v1, policy, outNotice))
			return OnlineMenuClickOutcome::BlockedWithPopup;
		return OnlineMenuClickOutcome::PassThrough;
	}

	// Scans validated 96-byte regular non-symlink .ffsd/.cfsd custom Miis in `dir`,
	// resolving per-file class preferences from optional `<dir>/miis-manifest.json`
	// (fail-closed on symlinks, oversized files, or malformed JSON, falling back cleanly
	// to filename classification).
	inline std::vector<smash4_online::ImportedMiiFile> ScanCustomMiisFromDirectory(
		const std::filesystem::path& dir,
		std::string* outManifestWarning = nullptr)
	{
		if (outManifestWarning)
			outManifestWarning->clear();
		std::vector<smash4_online::ImportedMiiFile> out;
		std::error_code ec;
		if (dir.empty() || !std::filesystem::is_directory(dir, ec) || ec)
			return out;

		auto asciiLower = [](std::string s) {
			for (char& ch : s)
			{
				if (ch >= 'A' && ch <= 'Z')
					ch = static_cast<char>(ch - 'A' + 'a');
			}
			return s;
		};

		// Load optional miis-manifest.json written by the launcher Custom Mii Manager.
		smash4_online::MiiManifest manifest{};
		bool hasManifest = false;
		{
			const std::filesystem::path manifestPath = dir / std::string(smash4_online::kMiiManifestFilename);
			std::error_code mec;
			const auto mst = std::filesystem::symlink_status(manifestPath, mec);
			if (!mec && std::filesystem::exists(mst))
			{
				if (std::filesystem::is_symlink(mst) || !std::filesystem::is_regular_file(mst))
				{
					if (outManifestWarning)
						*outManifestWarning = "miis-manifest.json is a symlink or non-regular file";
				}
				else
				{
					const auto msz = std::filesystem::file_size(manifestPath, mec);
					if (mec || msz > smash4_online::kMaxMiiManifestJsonBytes)
					{
						if (outManifestWarning)
							*outManifestWarning = "miis-manifest.json exceeds size limit";
					}
					else
					{
						std::ifstream min(manifestPath, std::ios::binary);
						std::string raw(static_cast<size_t>(msz), '\0');
						if (min && (msz == 0u || (min.read(raw.data(), static_cast<std::streamsize>(msz)) &&
						                          min.gcount() == static_cast<std::streamsize>(msz))))
						{
							std::string parseErr;
							if (smash4_online::parse_mii_manifest_json(raw, manifest, &parseErr))
							{
								hasManifest = true;
							}
							else if (outManifestWarning)
							{
								*outManifestWarning = parseErr.empty() ? "malformed miis-manifest.json" : parseErr;
							}
						}
						else if (outManifestWarning)
						{
							*outManifestWarning = "failed to read miis-manifest.json";
						}
					}
				}
			}
		}

		struct Entry
		{
			std::string sortKey;
			std::string filename;
			std::string stemLower;
			std::filesystem::path path;
		};
		std::vector<Entry> files;
		for (const auto& de : std::filesystem::directory_iterator(
		         dir, std::filesystem::directory_options::skip_permission_denied, ec))
		{
			if (ec)
				break;
			const auto p = de.path();
			std::error_code sec;
			const auto st = std::filesystem::symlink_status(p, sec);
			if (sec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st))
				continue;
			const std::string extLower = asciiLower(p.extension().string());
			if (extLower != ".ffsd" && extLower != ".cfsd")
				continue;
			const auto fsz = std::filesystem::file_size(p, sec);
			if (sec || fsz != smash4_online::kFflStoreDataSize)
				continue;
			const std::string fname = p.filename().string();
			files.push_back(Entry{
				asciiLower(fname),
				fname,
				asciiLower(p.stem().string()),
				p,
			});
		}
		if (files.empty())
			return out;
		std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) {
			return a.sortKey < b.sortKey;
		});
		for (const auto& f : files)
		{
			if (out.size() >= smash4_online::kMiiFighterSlotCount)
				break;
			std::ifstream in(f.path, std::ios::binary);
			if (!in)
				continue;
			smash4_online::ImportedMiiFile item{};
			in.read(reinterpret_cast<char*>(item.store_data.data()),
			        static_cast<std::streamsize>(item.store_data.size()));
			if (in.gcount() != static_cast<std::streamsize>(item.store_data.size()))
				continue;
			if (!smash4_online::validate_ffl_store_data(item.store_data.data(), item.store_data.size()))
				continue;
			smash4_online::resolve_imported_mii_class(
				hasManifest ? &manifest : nullptr,
				f.filename,
				f.stemLower,
				item.preferred_class,
				item.class_override,
				item.account_only);
			out.push_back(item);
		}
		return out;
	}

	// ---- Runtime lifecycle (wired by Smash4Online when --4glory is active) ----
	void OnTitleLoaded(const std::filesystem::path& onlineDir);
	void Shutdown();
	bool IsArmed() noexcept;
	bool IsSkipNotificationsEnabled() noexcept;

	void OnSceneChange(std::string_view sceneName) noexcept;

	// Resolves active manifest SHA-256 from FORGLORY_MANIFEST_SHA256 / SM4SHNET_MANIFEST_SHA256
	// and FORGLORY_MANIFEST / SM4SHNET_MANIFEST aliases, defaulting to canonical USA v304 Vanilla +DLC.
	inline std::array<uint8_t, 32> ResolveManifestSha256FromEnv() noexcept
	{
		auto parseHex = [](const char* hex, std::array<uint8_t, 32>& out) noexcept -> bool {
			if (!hex)
				return false;
			size_t n = 0;
			while (hex[n] != '\0' && n < 65u)
				++n;
			if (n != 64u)
				return false;
			auto nib = [](char c) noexcept -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
				if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
				return -1;
			};
			for (size_t i = 0; i < 32u; ++i)
			{
				const int hi = nib(hex[i * 2u]);
				const int lo = nib(hex[i * 2u + 1u]);
				if (hi < 0 || lo < 0)
					return false;
				out[i] = static_cast<uint8_t>((hi << 4) | lo);
			}
			return true;
		};
		static constexpr const char* kKeys[] = {
			"FORGLORY_MANIFEST_SHA256",
			"SM4SHNET_MANIFEST_SHA256",
			"FORGLORY_MANIFEST",
			"SM4SHNET_MANIFEST",
		};
		std::array<uint8_t, 32> digest{};
		for (const char* k : kKeys)
		{
			if (const char* v = std::getenv(k); v && v[0] && parseHex(v, digest))
				return digest;
		}
		return smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
	}

	// Current resolved policies.
	smash4_online::Wave1QueueGatePolicy GetWave1QueueGatePolicy() noexcept;
	smash4_online::GcTriggerFixPolicy GetGcTriggerFixPolicy() noexcept;
	ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode GetGcTriggerFixRuntimeMode() noexcept;
	// Re-scans USA v304 guest trigger hook sites after graphic packs apply (e.g. Sm4shGccTriggers_v304)
	// and updates local host trigger-fix mode (GuestAutoYield vs StockEmulation) cleanly.
	void RefreshGcTriggerFixAutoYield() noexcept;
	bool IsModRulesetOverlayActive() noexcept;
	// True only when a non-staged mod-shipped/built-in/explicit ruleset overlay should drive
	// deterministic non-Room online queues (Ranked/Unranked/Direct/2v2).
	bool IsModRulesetOverlayActiveForOnlineDefault() noexcept;
	std::string GetModRulesetResolvedSourceForLog() noexcept;
	void GetDefaultOnlineRules(uint8_t& outStocks, uint8_t& outTimeMinutes,
	                           bool& outTeamAttack, bool& outPauseAllowed) noexcept;
	void GetDefaultOnlineHandicapPolicy(uint8_t& outHandicapMode, uint16_t& outMaxHandicapPct) noexcept;
	void GetDefaultOnlineRoomHandicapPolicy(uint8_t& outHandicapMode, uint16_t& outMaxHandicapPct) noexcept;
	std::vector<std::vector<uint8_t>> GetActiveModRulesetLinkedStages() noexcept;
	std::vector<uint8_t> GetActiveModRulesetOmegaStages() noexcept;
	void SetModRulesetSuspendedForOnlineRoom(bool suspended) noexcept;
	std::array<uint8_t, 32> ResolveActiveManifestSha256() noexcept;

	// SaveUnlockPlugin + ModRulesetPlugin disk-write sanitization hooks.
	void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len);
	void OnSaveDataWriteBegin(const void* token, uint64_t filePos, uint8_t* data, size_t len);
	void OnSaveDataWriteEnd(const void* token);

	// SoundSettingsPlugin (Options -> Sound BaseSnapshot sync + Launcher Mute Music).
	void OnBaseSnapshotRestored() noexcept;
	void OnRollbackRestore(int32_t targetSimFrame) noexcept;
	void SetMuteMusicEnabled(bool enabled) noexcept;
	bool IsMuteMusicEnabled() noexcept;
	void DrainPendingSoundSettingsSync(PoyoBridge::GuestHookContext& ctx) noexcept;

	// RankedSssPlugin lifecycle & two-phase Vulkan-safe overlay contract.
	HostAdapter::CemuVfsHost& GetVfsHost() noexcept;
	HostAdapter::CemuOverlayHost& GetOverlayHost() noexcept;

	struct RankedSssSetParams
	{
		uint64_t sessionSeed = 0u;
		uint8_t localSide = 0u;
		bool isRankedSet = true;
		bool allowOmegaFdAlias = false; // Ignored (forced false) when isRankedSet == true
		bool showOwnRanking = true;
		smash4_online::stage_strike::RankedOpponentVisibility visibility =
			smash4_online::stage_strike::RankedOpponentVisibility::kFull;
		smash4_online::stage_strike::RankedSssPlayerCardInput p1{};
		smash4_online::stage_strike::RankedSssPlayerCardInput p2{};
		std::optional<smash4_online::stage_strike::RankedStageRulesetConfig> customRuleset;
	};

	using RankedSssStageDecidedFn = void (*)(uint16_t stageId, uint8_t stageForm);
	using RankedSssLocalActionFn = void (*)(uint8_t actorSlot, uint16_t stageId, bool isOmega);

	bool IsRankedSssActive() noexcept;
	bool IsRankedSssSceneReadyForOverlay() noexcept;
	bool IsRankedSssWaitingPeerTimedOut() noexcept;
	bool HasRankedSssSetState() noexcept;
	void SetRankedSssEngaged(bool engaged) noexcept;
	void SetRankedSssStageDecidedCallback(RankedSssStageDecidedFn cb) noexcept;
	void SetRankedSssLocalActionCallback(RankedSssLocalActionFn cb) noexcept;
	bool BeginRankedSssSet(uint64_t sessionSeed, uint8_t localSide,
	                       const std::string& p1Name, const std::string& p1Code, uint8_t p1Fighter, uint8_t p1Costume,
	                       const std::string& p2Name, const std::string& p2Code, uint8_t p2Fighter, uint8_t p2Costume);
	bool BeginRankedSssSetEx(const RankedSssSetParams& params);
	bool UpdateRankedSssSetCards(const smash4_online::stage_strike::RankedSssPlayerCardInput& p1,
	                             const smash4_online::stage_strike::RankedSssPlayerCardInput& p2,
	                             smash4_online::stage_strike::RankedOpponentVisibility vis);
	bool BeginRankedSssSet2v2(uint64_t sessionSeed,
	                          uint8_t localSlot,
	                          const Teams2v2StageStrikePlan& plan,
	                          const std::array<smash4_online::stage_strike::RankedSssPlayerCardInput, 4>& players,
	                          const smash4_online::stage_strike::RankedStageRulesetConfig* customCfg = nullptr,
	                          bool allowOmegaFdAlias = false,
	                          bool isRankedSet = false);
	bool UpdateRankedSss2v2Cards(const Teams2v2StageStrikePlan& plan,
	                             const std::array<smash4_online::stage_strike::RankedSssPlayerCardInput, 4>& players);
	bool AdvanceRankedSssNextGame(uint8_t prevWinnerSide, uint16_t prevStageId, uint8_t prevStageForm);
	bool ApplyRemoteRankedSss1v1Action(uint8_t actorSlot, uint16_t stageId, bool isOmega = false);
	bool ApplyRemoteRankedSss2v2Action(uint8_t actorSlot, uint16_t stageId, bool isOmega = false);
	bool IsStageInRankedSssPool(uint16_t uiStageId) noexcept;
	bool IsRankedSssOmegaTogglePermittedNow() noexcept;
	bool IsRankedSssDrawerOpenNow() noexcept;
	smash4_online::stage_strike::RankedOpponentVisibility ResolveRankedOpponentVisibilityFromEnv() noexcept;
	bool IsRankedSss2v2TeamsActive() noexcept;
	Teams2v2StageStrikePlan GetActiveTeams2v2Plan() noexcept;
	bool CanLocalSlotActOnRankedSss() noexcept;
	int GetRankedSssActiveTurnSlot() noexcept;
	int GetRankedSssLocalSlot() noexcept;
	bool GetRankedSssHoveredStage(uint16_t& outStageId, bool& outIsOmega) noexcept;
	bool SyncRankedSssRemoteHoverPreview(PoyoBridge::GuestHookContext& ctx,
	                                     uint32_t sssThis,
	                                     uint16_t stageId,
	                                     bool isOmega) noexcept;
	bool SyncRankedSssDecidedStagePreview(PoyoBridge::GuestHookContext& ctx,
	                                      uint32_t sssThis,
	                                      uint16_t stageId,
	                                      bool isOmega) noexcept;
	std::string FormatRankedSss2v2StatusLine() noexcept;
	bool SubmitLocalRankedSss2v2Action(uint16_t stageId, bool isPick, bool isOmega = false);
	bool ApplyRemoteRankedSss2v2Sync(const Teams2v2StageSyncPacket& pkt);
	size_t PumpTeams2v2StageSync();
	void ClearRankedSssSet() noexcept;
	void ConfigureTwoPageFreePickSss(bool enabled, const std::vector<uint16_t>& legalStages = {}) noexcept;
	void PrepareOverlay(float presentX, float presentY, float presentW, float presentH,
	                    float windowW, float windowH);
	void RenderOverlay(float windowW, float windowH);
	void ReleaseOverlayGpuResources();

	// ---- Rolling 60-Frame Live Rollback Depth Window (Advanced Telemetry HUD) ----
	struct RollingRollbackWindow60f
	{
		static constexpr size_t kWindowFrames = 60u;
		std::array<uint8_t, kWindowFrames> ring{};
		uint64_t lastSimFrame = 0u;
		uint64_t lastRollbacksTriggered = 0u;
		uint64_t lastRollbackFramesTotal = 0u;
		uint64_t lastMaxRollbackDepth = 0u;
		size_t cursor = 0u;
		bool initialized = false;
		uint8_t currentRecentMax = 0u;

		void Reset() noexcept
		{
			ring.fill(0u);
			lastSimFrame = 0u;
			lastRollbacksTriggered = 0u;
			lastRollbackFramesTotal = 0u;
			lastMaxRollbackDepth = 0u;
			cursor = 0u;
			initialized = false;
			currentRecentMax = 0u;
		}

		uint8_t Observe(uint64_t simFrame,
		                uint64_t rollbacksTriggered,
		                uint64_t rollbackFramesTotal,
		                uint64_t maxRollbackDepth) noexcept
		{
			if (!initialized || simFrame < lastSimFrame ||
			    rollbacksTriggered < lastRollbacksTriggered ||
			    rollbackFramesTotal < lastRollbackFramesTotal)
			{
				Reset();
				initialized = true;
				lastSimFrame = simFrame;
				lastRollbacksTriggered = rollbacksTriggered;
				lastRollbackFramesTotal = rollbackFramesTotal;
				lastMaxRollbackDepth = maxRollbackDepth;
				if (rollbacksTriggered > 0u && maxRollbackDepth > 0u)
				{
					const uint8_t d = static_cast<uint8_t>(std::min<uint64_t>(maxRollbackDepth, 255u));
					ring[cursor] = d;
					currentRecentMax = d;
				}
				return currentRecentMax;
			}

			const uint64_t deltaSim = simFrame - lastSimFrame;
			const uint64_t dTrigs = rollbacksTriggered - lastRollbacksTriggered;
			const uint64_t dFrames = rollbackFramesTotal - lastRollbackFramesTotal;
			uint8_t eventDepth = 0u;
			if (dTrigs > 0u)
			{
				uint64_t est = (dFrames > 0u)
					? ((dFrames + dTrigs - 1u) / dTrigs)
					: 1u;
				if (maxRollbackDepth > lastMaxRollbackDepth)
					est = std::max(est, maxRollbackDepth);
				if (maxRollbackDepth > 0u)
					est = std::min(est, maxRollbackDepth);
				eventDepth = static_cast<uint8_t>(std::min<uint64_t>(est, 255u));
			}

			if (deltaSim >= kWindowFrames)
			{
				ring.fill(0u);
				cursor = 0u;
				ring[0] = eventDepth;
			}
			else if (deltaSim > 0u)
			{
				for (uint64_t step = 0u; step < deltaSim; ++step)
				{
					cursor = (cursor + 1u) % kWindowFrames;
					ring[cursor] = (step + 1u == deltaSim) ? eventDepth : 0u;
				}
			}
			else if (eventDepth > ring[cursor])
			{
				ring[cursor] = eventDepth;
			}

			lastSimFrame = simFrame;
			lastRollbacksTriggered = rollbacksTriggered;
			lastRollbackFramesTotal = rollbackFramesTotal;
			lastMaxRollbackDepth = maxRollbackDepth;

			uint8_t mx = 0u;
			for (uint8_t v : ring)
			{
				if (v > mx)
					mx = v;
			}
			currentRecentMax = mx;
			return mx;
		}
	};

	int ObserveAndGetRecentRollbackDepth60f(uint64_t simFrame,
	                                        uint64_t rollbacksTriggered,
	                                        uint64_t rollbackFramesTotal,
	                                        uint64_t maxRollbackDepth) noexcept;
	int ObserveLiveRollbackDepth60f() noexcept;
	int GetRecentRollbackDepth60f() noexcept;
	void ResetRecentRollbackDepth60f() noexcept;

	// ---- Local / Offline Input Delay (Auto profile usual fallback + guest-frame-stepped ring) ----
	inline OfflineDelayPolicyConfig ResolveOfflineDelayPolicyFixed(
		std::string_view offlineDelayEnv,
		std::string_view matchOnlineEnv,
		std::optional<int> configOfflineFrames = std::nullopt,
		std::optional<bool> configMatchOnline = std::nullopt) noexcept
	{
		OfflineDelayPolicyConfig cfg = ResolveOfflineDelayPolicy(
			std::string_view{}, matchOnlineEnv, configOfflineFrames, configMatchOnline);

		bool explicitMatchEnvTrue = false;
		bool matchFlag = false;
		if (detail::ParseOptionalBoolToken(matchOnlineEnv, matchFlag) && matchFlag)
			explicitMatchEnvTrue = true;

		const std::string raw = detail::TrimLowerAscii(offlineDelayEnv);
		if (!raw.empty())
		{
			int parsedFrames = 0;
			if (ParseClampedDelayFrames(raw, parsedFrames))
			{
				// Only an explicit non-zero frame override (1..6) supersedes MATCH_OFFLINE_DELAY=1;
				// a default "0" alongside MATCH_OFFLINE_DELAY=1 preserves matchOnlineDelay=true.
				if (parsedFrames > 0 || !explicitMatchEnvTrue)
				{
					cfg.explicitFrames = parsedFrames;
					cfg.matchOnlineDelay = false;
					cfg.enabled = (parsedFrames > 0);
				}
			}
			else if (raw == "match" || raw == "match_online" || raw == "match-online" ||
			         raw == "matchoffline" || raw == "auto" || raw == "true" || raw == "on" || raw == "yes")
			{
				cfg.enabled = true;
				cfg.matchOnlineDelay = true;
				cfg.explicitFrames = 0;
			}
			else if (raw == "off" || raw == "false" || raw == "no" || raw == "none" || raw == "disabled")
			{
				cfg.enabled = false;
				cfg.matchOnlineDelay = false;
				cfg.explicitFrames = 0;
			}
		}
		return cfg;
	}

	inline int ComputeMatchedOnlineDelayFrames3f(
		const DelayPolicyConfig& onlinePolicy,
		std::optional<int> lastOnlineDelayFrames = std::nullopt) noexcept
	{
		return ComputeMatchedOnlineDelayFrames(onlinePolicy, lastOnlineDelayFrames);
	}

	inline int ComputeEffectiveOfflineDelayFrames3f(
		const OfflineDelayPolicyConfig& offlinePolicy,
		const DelayPolicyConfig& onlinePolicy,
		std::optional<int> lastOnlineDelayFrames,
		const OfflineDelayRuntimeState& runtime) noexcept
	{
		return ComputeEffectiveOfflineDelayFrames(
			offlinePolicy, onlinePolicy, lastOnlineDelayFrames, runtime);
	}

	void SetOfflineInputDelayPolicy(const OfflineDelayPolicyConfig& policy) noexcept;
	OfflineDelayPolicyConfig GetOfflineInputDelayPolicy() noexcept;
	void SetOfflineInputDelayFrames(int frames) noexcept;
	void NotifyLastOnlineInputDelay(int frames) noexcept;
	void SetOfflineDelayOnlineSuppressed(bool suppressed) noexcept;
	void SetOfflineDelayMatchActive(bool inOfflineMatch) noexcept;
	void SetOfflineDelayGuestFrame(uint64_t guestFrame) noexcept;
	uint64_t GetOfflineDelayGuestFrame() noexcept;
	int GetEffectiveOfflineInputDelayFrames() noexcept;
	void ResetOfflineInputDelayBuffers() noexcept;

	// Zero-overhead fast-path guest-frame-stepped offline input delay filters
	// (returns false immediately when effective delay == 0 or outside active offline matches).
	bool ApplyOfflineVpadDelay(int channel,
	                           uint32_t& hold,
	                           uint32_t& trig,
	                           uint32_t& release,
	                           float& lx,
	                           float& ly,
	                           float& rx,
	                           float& ry,
	                           std::optional<uint64_t> guestFrameOverride = std::nullopt) noexcept;
	bool ApplyOfflineKpadDelay(int channel,
	                           uint32_t& hold,
	                           uint32_t& trig,
	                           uint32_t& release,
	                           float& lx,
	                           float& ly,
	                           float& rx,
	                           float& ry,
	                           std::optional<uint64_t> guestFrameOverride = std::nullopt) noexcept;
	void ApplyOfflineGcPortsDelay(std::array<wiiunet::smash4::Smash4Pad, 4>& ports,
	                              std::optional<uint64_t> guestFrameOverride = std::nullopt) noexcept;
	void ApplyOfflineGcPadSamplesDelay(std::array<OfflineGcPadSample, 4>& ports,
	                                   std::optional<uint64_t> guestFrameOverride = std::nullopt) noexcept;
	bool ApplyOfflineGcPortSampleDelay(int port,
	                                   OfflineGcPadSample& sample,
	                                   std::optional<uint64_t> guestFrameOverride = std::nullopt) noexcept;
	bool ApplyOfflineGcSubframePacketDelay(int port,
	                                       OfflineGcFramePacket& packet,
	                                       std::optional<uint64_t> guestFrameOverride = std::nullopt) noexcept;

	using SaveDataProfilesWrittenFn = void (*)() noexcept;
	void SetSaveDataProfilesWrittenCallback(SaveDataProfilesWrittenFn cb) noexcept;

	// Delegates shared StageSelectScene VAs (0x02244A44, 0x02244CE0, 0x02245840, 0x02245B18, 0x02246218)
	// and MSBT labels to RankedSssPlugin when Ranked SSS is active.
	bool TryHandleRankedSssHook(uint32_t va, PoyoBridge::GuestHookContext& ctx,
	                            PoyoBridge::GuestHookAction& outAction) noexcept;
	bool TryHandleRankedSssMsbt(PoyoBridge::GuestHookContext& ctx) noexcept;

	// Pure atomic-sync predicate used by ExtHookTrampoline on StagePreviewController::ShowStage
	// (0x0298BDE4) so Hero Preview and BLASTZONES update on the exact same frame (0-frame lag).
	inline constexpr bool ShouldSyncHoveredStageOnPreviewShowStage(
		smash4_online::HookAction act,
		uint16_t shownStageId,
		uint32_t shownOmegaReg,
		uint16_t& outStageId,
		bool& outIsOmega) noexcept
	{
		if (act != smash4_online::HookAction::kRunOriginal ||
		    shownStageId == 0u ||
		    shownStageId == smash4_online::stage_strike::kInvalidStageId)
			return false;
		outStageId = shownStageId;
		outIsOmega = (shownOmegaReg != 0u);
		return true;
	}

	// ---- Mii Fighter runtime helpers (clean-room FFL DBs, BYOF FFLGetAdditionalInfo fallback, GuestMiiManager) ----
	bool HasNativeFflResources() noexcept;
	bool ShouldForceDefaultMiiAppearance() noexcept;
	bool IsMiiMovesetNamesEnabled() noexcept;
	bool GetDefaultOnlineCustomMiiSize() noexcept;

	// Bounded one-shot Mii offscreen GPU bake window (2.5s after FFLInitCharModelCPUStep /
	// FFLInitCharModelGPUStep / MiiHudBust 0x029C7188 / GuestMiiManager injection) so Vulkan
	// compiles tiny <=1024x1024 color RTT pipelines synchronously without stalling main gameplay.
	inline constexpr uint64_t kMiiOffscreenBakeWindowMs = 2500u;

	inline constexpr bool IsMiiOffscreenBakeWindowActiveAt(uint64_t nowMs, uint64_t untilMs) noexcept
	{
		return untilMs != 0u && nowMs <= untilMs;
	}

	inline constexpr bool IsMiiOffscreenBakeTarget(uint32_t width,
	                                               uint32_t height,
	                                               uint32_t colorBufferCount) noexcept
	{
		if (colorBufferCount == 0u || width == 0u || height == 0u)
			return false;
		if (width > 1024u || height > 1024u)
			return false;
		if (width == 854u && height == 480u)
			return false;
		return true;
	}

	void NotifyMiiOffscreenBakeActivity() noexcept;
	bool IsMiiOffscreenBakeWindowActive() noexcept;

	// Pure testable resolver: extracts and sanitizes (64/64 default size + ALL-CAPS name scrub)
	// a custom Mii Fighter from SaveData using live CSS slot with remembered-slot fallback
	// (e.g. after PracticeScene or BaseSnapshot restore wipes CSS RAM), falling back cleanly to
	// build_default_custom_mii_sync_record() when defaultMiisOnly is true or extraction fails.
	// When cssSpecialsAuthoritative is true, clamped cssSpecials ALWAYS wins (including 1111 / {0,0,0,0}).
	inline bool ResolveLocalMiiRecordFromSystemData(const uint8_t* sysBuf,
	                                                size_t sysLen,
	                                                uint8_t fighterId,
	                                                uint32_t liveCssMiiSlot,
	                                                uint32_t rememberedMiiSlot,
	                                                const std::array<uint8_t, 4>& cssSpecials,
	                                                bool allowCustomSize,
	                                                bool defaultMiisOnly,
	                                                smash4_online::CustomMiiSyncRecord& outRecord,
	                                                std::array<uint8_t, 4>& outSpecials,
	                                                bool cssSpecialsAuthoritative = false,
	                                                bool userSelectedMiiThisVisit = false) noexcept
	{
		outRecord = smash4_online::CustomMiiSyncRecord{};
		outSpecials = { 0u, 0u, 0u, 0u };
		if (fighterId < 1u || fighterId > 3u)
			return false;
		const uint8_t expectedClass = static_cast<uint8_t>(fighterId - 1u);
		const std::array<uint8_t, 4> clampedCssSpecials = smash4_online::clamp_mii_specials(cssSpecials);
		if (defaultMiisOnly)
		{
			if (cssSpecialsAuthoritative)
				outSpecials = clampedCssSpecials;
			return smash4_online::build_default_custom_mii_sync_record(expectedClass, outRecord);
		}

		outSpecials = clampedCssSpecials;

		if (sysBuf != nullptr && sysLen > 0u)
		{
			auto tryExtract = [&](uint32_t slot, bool preferEntrySpecials) noexcept -> bool {
				if (slot >= smash4_online::kMiiFighterSlotCount)
					return false;
				std::array<uint8_t, 4> entrySpecials{ 0u, 0u, 0u, 0u };
				smash4_online::CustomMiiSyncRecord rec{};
				if (smash4_online::extract_mii_from_system_data_slot(
				        sysBuf, sysLen, slot, rec, entrySpecials) &&
				    rec.mii_class == expectedClass &&
				    smash4_online::scrub_custom_mii_sync_record_name(rec) &&
				    smash4_online::sanitize_custom_mii_sync_record(rec, allowCustomSize))
				{
					outRecord = rec;
					if (cssSpecialsAuthoritative)
					{
						outSpecials = clampedCssSpecials;
					}
					else
					{
						const bool cssHasNonZero =
							(outSpecials[0] | outSpecials[1] | outSpecials[2] | outSpecials[3]) != 0u;
						if (preferEntrySpecials || !cssHasNonZero)
							outSpecials = entrySpecials;
					}
					return true;
				}
				return false;
			};
			// Seeded default guest Mii slots (0=Brawler, 1=Swordfighter, 2=Gunner) are always
			// valid in SaveData; when guest CSS RAM still holds the seeded default class slot
			// while a custom rememberedMiiSlot of the same class is active, prefer the custom slot.
			const uint32_t defaultClassSlot = static_cast<uint32_t>(expectedClass);
			const bool preferRememberedOverSeededDefault =
				!userSelectedMiiThisVisit &&
				(liveCssMiiSlot == defaultClassSlot) &&
				(rememberedMiiSlot < smash4_online::kMiiFighterSlotCount) &&
				(rememberedMiiSlot != defaultClassSlot);
			if (preferRememberedOverSeededDefault && tryExtract(rememberedMiiSlot, true))
				return true;
			if (tryExtract(liveCssMiiSlot, false))
				return true;
			if (rememberedMiiSlot != liveCssMiiSlot && tryExtract(rememberedMiiSlot, true))
				return true;
		}

		// Fall back cleanly to the canonical promotional 1/1/1/1 Guest Mii for this class.
		return smash4_online::build_default_custom_mii_sync_record(expectedClass, outRecord);
	}

	bool ReadLocalCssMii(uint32_t cssSlot,
	                     uint8_t fighterId,
	                     bool allowCustomSize,
	                     smash4_online::CustomMiiSyncRecord& outRecord,
	                     std::array<uint8_t, 4>& outSpecials,
	                     uint32_t fallbackMiiSlot = 0xFFFFFFFFu,
	                     const smash4_online::CssMiiSpecialsOverride* cssSpecialsOverride = nullptr,
	                     bool userSelectedMiiThisVisit = false) noexcept;

	// Reads baseline SaveData specials (0..2) and canonical 20-char lowercase FFL CreateID hex
	// for (fighterId, miiSlot), falling back cleanly to the promotional Guest Mii CreateID.
	bool ReadSystemDataMiiBaseline(uint8_t fighterId,
	                               uint32_t miiSlot,
	                               std::array<uint8_t, 4>& outBaselineSpecials,
	                               std::string& outCreateIdHex) noexcept;

	bool InjectGuestMiiManagerSlots(const std::array<bool, 8>& active,
	                                const std::array<uint8_t, 8>& fighterIds,
	                                const std::array<bool, 8>& hasMii,
	                                const std::array<smash4_online::CustomMiiSyncRecord, 8>& miis,
	                                bool allowCustomSize) noexcept;

	// Checks whether SaveData Mii slot `miiSlot` is active and matches `expectedClass` (0..2).
	bool IsSystemDataMiiSlotMatchingClass(uint32_t miiSlot, uint8_t expectedClass) noexcept;

	// Extracts all retail 0x0290A66C CSS Mii selection fields (specials, outfit, hat, favColor,
	// UTF-16BE Mii name, playerSlotId, miiSaveSlot, FFLStoreData) from live SaveData RAM into
	// a 92-byte CSS selection entry (entry92 / LocalCssBlock[slot]+0x18). Returns the resolved
	// SaveData Mii slot (<99) on success, or kInvalidMiiSaveSlot if fighterId is not a Mii.
	// When cssSpecialsOverride is authoritative for (fighterId, resolvedSlot), its specials win.
	uint32_t PopulateEntry92MiiFieldsFromSystemData(uint8_t* entry92,
	                                                uint32_t cssSlotIdx,
	                                                uint8_t fighterId,
	                                                uint32_t preferredMiiSlot,
	                                                uint32_t fallbackLiveMiiSlot,
	                                                bool allowCustomSize,
	                                                bool injectGuestMiiManager,
	                                                const smash4_online::CssMiiSpecialsOverride* cssSpecialsOverride = nullptr) noexcept;

	// Restores a custom Mii Fighter's complete LocalCssBlock[slot]+0x18 state + GuestMiiManager
	// FFLStoreData slot from live SaveData on post-match CSS return or rematch settle so custom
	// Miis (e.g. BRAWLER1232) and live CSS Specials Pill overrides never revert on Vanilla or 4xM.
	uint32_t RestoreCustomMiiToGuestCssSlot(uint32_t cssSlotIdx,
	                                        uint8_t fighterId,
	                                        uint32_t rememberedMiiSlot,
	                                        bool allowCustomSize,
	                                        bool injectGuestMiiManager,
	                                        const smash4_online::CssMiiSpecialsOverride* cssSpecialsOverride = nullptr) noexcept;
} // namespace ForGloryOnline::Extensions
