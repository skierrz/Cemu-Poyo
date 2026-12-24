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

#include "smash4_online/guest_layout.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/plugins/online_menu_plugin.h"
#include "smash4_online/stage_strike_state.h"
#include "smash4_online/wave1_policy.h"
#include "smash4_online/wiiunet_compat.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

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

	// ---- Runtime lifecycle (wired by Smash4Online when --4glory is active) ----
	void OnTitleLoaded(const std::filesystem::path& onlineDir);
	void Shutdown();
	bool IsArmed() noexcept;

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

	// Verified USA v304 cross_f.rpx trigger hook sites scanned for mod auto-yield
	// (verified directly from Update v304 cross_f.rpx; covers 4xM dev patch_4XM.asm,
	// Project 4 patch_p4.asm, and Sm4shGccTriggers_v304 / poc-4xm-triggers).
	struct VanillaTriggerHookSite
	{
		uint32_t va = 0u;
		uint32_t vanillaWord = 0u;
	};
	inline constexpr std::array<VanillaTriggerHookSite, 11> kVanillaTriggerHookSites = {{
		{ 0x03458640u, 0x7C0802A6u }, // Project 4 PadGc::update entry (mflr r0)
		{ 0x03458680u, 0x2C030000u }, // 4xM dev _hpaClickHook
		{ 0x03458C34u, 0x915F0000u }, // Sm4shGccTriggers_v304 PadGc::update store #1 (stw r10, 0(r31))
		{ 0x03458C8Cu, 0x915F0000u }, // Sm4shGccTriggers_v304 PadGc::update store #2 (stw r10, 0(r31))
		{ 0x03458CE0u, 0x915F0000u }, // Sm4shGccTriggers_v304 PadGc::update store #3 (stw r10, 0(r31))
		{ 0x030B8F08u, 0x9421FFB8u }, // 4xM dev _hpaPadHook / Project 4 sub_030B8F08 entry
		{ 0x030B8F60u, 0x8183007Cu }, // Sm4shGccTriggers_v304 sub_030B8F08 mapper check (lwz r12, 124(r3))
		{ 0x030B76E8u, 0x9421FFD0u }, // Project 4 sub_030B76E8 entry (stwu r1, -0x30(r1))
		{ 0x030B7724u, 0x811A0000u }, // Sm4shGccTriggers_v304 sub_030B76E8 gc map enter (lwz r8, 0(r26))
		{ 0x030B7A5Cu, 0xBB210014u }, // Sm4shGccTriggers_v304 sub_030B76E8 gc map exit (lmw r25, 20(r1))
		{ 0x02E71774u, 0x9421FF90u }, // 4xM dev _hpaCmdHook / Project 4 update_command
	}};

	template<typename ReadWordFn>
	inline bool DetectGuestTriggerPatchWithReader(ReadWordFn&& tryReadU32,
	                                              uint32_t& outVa,
	                                              uint32_t& outLiveWord,
	                                              uint32_t& outVanillaWord) noexcept
	{
		for (const auto& site : kVanillaTriggerHookSites)
		{
			uint32_t liveWord = 0u;
			if (tryReadU32(site.va, liveWord) && liveWord != site.vanillaWord)
			{
				outVa = site.va;
				outLiveWord = liveWord;
				outVanillaWord = site.vanillaWord;
				return true;
			}
		}
		return false;
	}

	const std::array<VanillaTriggerHookSite, 11>& GetVanillaTriggerHookSites() noexcept;

	// Current resolved policies.
	smash4_online::Wave1QueueGatePolicy GetWave1QueueGatePolicy() noexcept;
	smash4_online::GcTriggerFixPolicy GetGcTriggerFixPolicy() noexcept;
	bool GetDefaultRoomGcTriggerFixEnabled() noexcept;
	void SyncEffectiveGcTriggerFixPolicy(bool inRoom, std::optional<bool> roomUserToggle = std::nullopt) noexcept;
	// Re-scans USA v304 guest trigger hook sites after graphic packs apply (e.g. Sm4shGccTriggers_v304,
	// Project 4, 4xM dev) and auto-yields BOTH full gcTriggerFix and digital-click pass-through.
	void RefreshGcTriggerFixAutoYield() noexcept;
	bool IsModRulesetOverlayActive() noexcept;
	void GetDefaultOnlineRules(uint8_t& outStocks, uint8_t& outTimeMinutes,
	                           bool& outTeamAttack, bool& outPauseAllowed) noexcept;
	void GetDefaultOnlineHandicapPolicy(uint8_t& outHandicapMode, uint16_t& outMaxHandicapPct) noexcept;
	bool GetDefaultOnlineCustomMiiSize() noexcept;
	void SetModRulesetSuspendedForOnlineRoom(bool suspended) noexcept;
	std::array<uint8_t, 32> ResolveActiveManifestSha256() noexcept;

	// SaveUnlockPlugin + ModRulesetPlugin disk-write sanitization hooks.
	void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len);
	void OnSaveDataWriteBegin(const void* token, uint64_t filePos, uint8_t* data, size_t len);
	void OnSaveDataWriteEnd(const void* token);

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
	bool IsStageInRankedSssPool(uint16_t uiStageId) noexcept;
	bool IsRankedSssOmegaTogglePermittedNow() noexcept;
	smash4_online::stage_strike::RankedOpponentVisibility ResolveRankedOpponentVisibilityFromEnv() noexcept;
	bool IsRankedSss2v2TeamsActive() noexcept;
	Teams2v2StageStrikePlan GetActiveTeams2v2Plan() noexcept;
	bool CanLocalSlotActOnRankedSss() noexcept;
	int GetRankedSssLocalSlot() noexcept;
	int GetRankedSssActiveTurnSlot() noexcept;
	std::string FormatRankedSss2v2StatusLine() noexcept;
	bool SubmitLocalRankedSss2v2Action(uint16_t stageId, bool isPick, bool isOmega = false);
	bool ApplyRemoteRankedSss2v2Action(uint8_t actorSlot, uint16_t stageId, bool isOmega = false);
	bool ApplyRemoteRankedSss2v2Sync(const Teams2v2StageSyncPacket& pkt);
	size_t PumpTeams2v2StageSync();
	void ClearRankedSssSet() noexcept;
	void PrepareOverlay(float presentX, float presentY, float presentW, float presentH,
	                    float windowW, float windowH);
	void RenderOverlay(float windowW, float windowH);
	void ReleaseOverlayGpuResources();

	// ---- Local / Offline Input Delay ("Match Online Delay", 0..6f, 0f default) ----
	void SetOfflineInputDelayPolicy(const OfflineDelayPolicyConfig& policy) noexcept;
	OfflineDelayPolicyConfig GetOfflineInputDelayPolicy() noexcept;
	void SetOfflineInputDelayFrames(int frames) noexcept;
	void NotifyLastOnlineInputDelay(int frames) noexcept;
	void SetOfflineDelayOnlineSuppressed(bool suppressed) noexcept;
	int GetEffectiveOfflineInputDelayFrames() noexcept;
	void ResetOfflineInputDelayBuffers() noexcept;

	// Zero-overhead fast-path offline input delay filters (returns false immediately when effective delay == 0).
	bool ApplyOfflineVpadDelay(int channel,
	                           uint32_t& hold,
	                           uint32_t& trig,
	                           uint32_t& release,
	                           float& lx,
	                           float& ly,
	                           float& rx,
	                           float& ry,
	                           uint64_t nowUs = 0u) noexcept;
	bool ApplyOfflineKpadDelay(int channel,
	                           uint32_t& hold,
	                           uint32_t& trig,
	                           uint32_t& release,
	                           float& lx,
	                           float& ly,
	                           float& rx,
	                           float& ry,
	                           uint64_t nowUs = 0u) noexcept;
	void ApplyOfflineGcPortsDelay(std::array<wiiunet::smash4::Smash4Pad, 4>& ports,
	                              uint64_t nowUs = 0u) noexcept;
	void ApplyOfflineGcPadSamplesDelay(std::array<OfflineGcPadSample, 4>& ports,
	                                   uint64_t nowUs = 0u) noexcept;
	bool ApplyOfflineGcPortSampleDelay(int port,
	                                   OfflineGcPadSample& sample,
	                                   uint64_t nowUs = 0u) noexcept;

	// Delegates shared StageSelectScene VAs (0x02244A44, 0x02244CE0, 0x02245840, 0x02245B18, 0x02246218)
	// and MSBT labels to RankedSssPlugin when Ranked SSS is active.
	bool TryHandleRankedSssHook(uint32_t va, PoyoBridge::GuestHookContext& ctx,
	                            PoyoBridge::GuestHookAction& outAction) noexcept;
	bool TryHandleRankedSssMsbt(PoyoBridge::GuestHookContext& ctx) noexcept;

	// ---- Mii Fighter runtime helpers (clean-room FFL DBs, BYOF FFLGetAdditionalInfo fallback, GuestMiiManager) ----
	bool HasNativeFflResources() noexcept;
	bool ShouldForceDefaultMiiAppearance() noexcept;
	bool IsMiiMovesetNamesEnabled() noexcept;

	// Bounded one-shot Mii offscreen GPU bake window (2.5s after FFLInitCharModelCPUStep /
	// FFLInitCharModelGPUStep / MiiHudBust 0x029C7188) so Vulkan compiles tiny <=1024x1024
	// color RTT pipelines synchronously without ever stalling CSS or main-viewport gameplay.
	inline constexpr uint64_t kMiiOffscreenBakeWindowMs = 2500u;

	inline constexpr bool IsMiiOffscreenBakeWindowActiveAt(uint64_t nowMs, uint64_t untilMs) noexcept
	{
		return untilMs != 0u && nowMs <= untilMs;
	}

	void NotifyMiiOffscreenBakeActivity() noexcept;
	bool IsMiiOffscreenBakeWindowActive() noexcept;

	// Pure testable resolver: extracts and sanitizes (64/64 default size + ALL-CAPS name scrub)
	// a custom Mii Fighter from SaveData using live CSS slot with remembered-slot fallback
	// (e.g. after PracticeScene or BaseSnapshot restore wipes CSS RAM), falling back cleanly to
	// build_default_custom_mii_sync_record() when defaultMiisOnly is true or extraction fails.
	inline bool ResolveLocalMiiRecordFromSystemData(const uint8_t* sysBuf,
	                                                size_t sysLen,
	                                                uint8_t fighterId,
	                                                uint32_t liveCssMiiSlot,
	                                                uint32_t rememberedMiiSlot,
	                                                const std::array<uint8_t, 4>& cssSpecials,
	                                                bool allowCustomSize,
	                                                bool defaultMiisOnly,
	                                                smash4_online::CustomMiiSyncRecord& outRecord,
	                                                std::array<uint8_t, 4>& outSpecials) noexcept
	{
		outRecord = smash4_online::CustomMiiSyncRecord{};
		outSpecials = { 0u, 0u, 0u, 0u };
		if (fighterId < 1u || fighterId > 3u)
			return false;
		const uint8_t expectedClass = static_cast<uint8_t>(fighterId - 1u);
		if (defaultMiisOnly)
			return smash4_online::build_default_custom_mii_sync_record(expectedClass, outRecord);

		for (size_t i = 0u; i < 4u; ++i)
			outSpecials[i] = (cssSpecials[i] <= smash4_online::kMaxMiiSpecialIdx) ? cssSpecials[i] : 0u;

		const uint32_t effectiveSlot = (liveCssMiiSlot < smash4_online::kMiiFighterSlotCount)
			? liveCssMiiSlot
			: ((rememberedMiiSlot < smash4_online::kMiiFighterSlotCount) ? rememberedMiiSlot : 0xFFFFFFFFu);

		if (effectiveSlot < smash4_online::kMiiFighterSlotCount && sysBuf != nullptr && sysLen > 0u)
		{
			std::array<uint8_t, 4> entrySpecials{ 0u, 0u, 0u, 0u };
			smash4_online::CustomMiiSyncRecord rec{};
			if (smash4_online::extract_mii_from_system_data_slot(
			        sysBuf, sysLen, effectiveSlot, rec, entrySpecials) &&
			    rec.mii_class == expectedClass &&
			    smash4_online::scrub_custom_mii_sync_record_name(rec) &&
			    smash4_online::sanitize_custom_mii_sync_record(rec, allowCustomSize))
			{
				outRecord = rec;
				const bool cssHasNonZero =
					(outSpecials[0] | outSpecials[1] | outSpecials[2] | outSpecials[3]) != 0u;
				if (!cssHasNonZero)
					outSpecials = entrySpecials;
				return true;
			}
		}

		// Fall back cleanly to the canonical promotional 1/1/1/1 Guest Mii for this class.
		return smash4_online::build_default_custom_mii_sync_record(expectedClass, outRecord);
	}

	bool ReadLocalCssMii(uint32_t cssSlot,
	                     uint8_t fighterId,
	                     bool allowCustomSize,
	                     smash4_online::CustomMiiSyncRecord& outRecord,
	                     std::array<uint8_t, 4>& outSpecials,
	                     uint32_t fallbackMiiSlot = 0xFFFFFFFFu) noexcept;

	bool InjectGuestMiiManagerSlots(const std::array<bool, 8>& active,
	                                const std::array<uint8_t, 8>& fighterIds,
	                                const std::array<bool, 8>& hasMii,
	                                const std::array<smash4_online::CustomMiiSyncRecord, 8>& miis,
	                                bool allowCustomSize) noexcept;
} // namespace ForGloryOnline::Extensions
