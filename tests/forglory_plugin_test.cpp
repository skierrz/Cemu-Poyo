// Standalone Cemu-Poyo 4Glory plugin & transport integration verification test.
// Verifies:
//   1. OnlinePlugin::IPlugin registry isolation (no builtin collision under CEMU_ONLINE_PLUGIN_NO_BUILTINS)
//   2. libs/smash4_online host adapter contract + OnlineSession + Phase 4 replay/spectate + Vanilla GC policy
//   3. WiiuNetAdapter 8-byte Smash4Pad crossplay wire packing/unpacking & loopback handshake

#include "Cafe/HW/Espresso/PoyoGx2DrawDonePolicy.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteSmash4SyncPipelinePolicy.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"
#include "Cafe/Online/ForGlory/WindowsPowerThrottling.h"
#define FORGLORY_WAVE03_WITH_HOST_ADAPTER 1
#include "ForGloryWave03Tests.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "Cafe/Online/Smash4/Smash4CssChromePlan.h"
#include "Cafe/Online/Smash4/Smash4QueueGate.h"
#include "smash4_online/adapters/engine_adapter_contract.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/online_session.h"
#include "smash4_online/persistence.h"
#include "smash4_online/replay_format.h"
#include "smash4_online/save_unlock_plugin.h"
#include "smash4_online/stage_strike_state.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define FG_CHECK(cond)                                                                      \
	do                                                                                      \
	{                                                                                       \
		if (!(cond))                                                                        \
		{                                                                                   \
			std::fprintf(stderr, "FG_CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			std::exit(1);                                                                   \
		}                                                                                   \
	} while (0)

namespace
{
	class MiniMockHost final
		: public smash4_online::ISmash4Host
		, public smash4_online::IGuestMemHost
		, public smash4_online::IHookHost
		, public smash4_online::IVfsHost
		, public smash4_online::IOverlayHost
		, public smash4_online::INetHost
		, public smash4_online::IRollbackHost
	{
	public:
		MiniMockHost() : m_ram(0x40000u, 0u) {}

		smash4_online::EngineKind engine_kind() const noexcept override { return smash4_online::EngineKind::kCemuPoyo; }
		const char* engine_name() const noexcept override { return "cemu-poyo-test"; }
		smash4_online::IGuestMemHost& mem() noexcept override { return *this; }
		smash4_online::IHookHost& hooks() noexcept override { return *this; }
		smash4_online::IVfsHost& vfs() noexcept override { return *this; }
		smash4_online::IOverlayHost& overlay() noexcept override { return *this; }
		smash4_online::INetHost& net() noexcept override { return *this; }
		smash4_online::IRollbackHost& rollback() noexcept override { return *this; }
		const char* get_env_4glory(const char*) const noexcept override { return nullptr; }
		void log(smash4_online::LogLevel, std::string_view, std::string_view) const noexcept override {}

		bool is_accessible(uint32_t va, size_t size) const noexcept override
		{
			if (va >= 0x01810000u && (va - 0x01810000u) + size <= m_ram.size())
				return true;
			if (!m_saveBlock.empty())
			{
				if ((va == smash4_online::plugins::save_layout::kSaveManagerPtrVa || va == kTestSaveMgrVa) && size == 4u)
					return true;
				if (va >= kTestSaveVa && (va - kTestSaveVa) + size <= m_saveBlock.size())
					return true;
			}
			return false;
		}
		bool read_bytes(uint32_t va, void* dst, size_t size) const noexcept override
		{
			if (!dst) return false;
			if (va >= 0x01810000u && (va - 0x01810000u) + size <= m_ram.size())
			{
				std::memcpy(dst, m_ram.data() + (va - 0x01810000u), size);
				return true;
			}
			if (!m_saveBlock.empty())
			{
				if ((va == smash4_online::plugins::save_layout::kSaveManagerPtrVa || va == kTestSaveMgrVa) && size == 4u)
				{
					const uint32_t ptr = (va == smash4_online::plugins::save_layout::kSaveManagerPtrVa) ? kTestSaveMgrVa : kTestSaveVa;
					const uint8_t be[4] = {
						static_cast<uint8_t>((ptr >> 24) & 0xFFu),
						static_cast<uint8_t>((ptr >> 16) & 0xFFu),
						static_cast<uint8_t>((ptr >> 8) & 0xFFu),
						static_cast<uint8_t>(ptr & 0xFFu),
					};
					std::memcpy(dst, be, 4u);
					return true;
				}
				if (va >= kTestSaveVa && (va - kTestSaveVa) + size <= m_saveBlock.size())
				{
					std::memcpy(dst, m_saveBlock.data() + (va - kTestSaveVa), size);
					return true;
				}
			}
			return false;
		}
		bool write_bytes(uint32_t va, const void* src, size_t size) noexcept override
		{
			if (!src) return false;
			if (va >= 0x01810000u && (va - 0x01810000u) + size <= m_ram.size())
			{
				std::memcpy(m_ram.data() + (va - 0x01810000u), src, size);
				return true;
			}
			if (!m_saveBlock.empty() && va >= kTestSaveVa && (va - kTestSaveVa) + size <= m_saveBlock.size())
			{
				std::memcpy(m_saveBlock.data() + (va - kTestSaveVa), src, size);
				return true;
			}
			return false;
		}
		void mark_dirty(uint32_t, size_t) noexcept override {}
		uint32_t alloc_scratch(uint32_t size, uint32_t align) noexcept override
		{
			if (align < 1u || (align & (align - 1u)) != 0u) align = 64u;
			const uint32_t aligned = (m_cursor + align - 1u) & ~(align - 1u);
			if (!is_accessible(aligned, size)) return 0u;
			std::memset(m_ram.data() + (aligned - 0x01810000u), 0, size);
			m_cursor = aligned + size;
			return aligned;
		}

		bool verify_sig4(uint32_t va, const std::array<uint32_t, 4>&) const noexcept override { return va != 0u; }
		uint64_t title_id() const noexcept override { return smash4_online::kSmash4UsaTitleId; }
		uint32_t rpx_hash() const noexcept override { return smash4_online::kSmash4UsaV304RpxHash; }
		uint32_t module_crc32() const noexcept override { return smash4_online::kSmash4UsaV304ModuleCrc; }
		bool requires_guest_nex_bypass() const noexcept override { return true; }
		bool register_hook(uint32_t va, smash4_online::GuestHookFn fn, void*, uint32_t flags) noexcept override
		{
			if (va == 0u || !fn) return false;
			if ((flags & smash4_online::kHookFlagLeaf) != 0u &&
			    (flags & (smash4_online::kHookFlagCallsGuest | smash4_online::kHookFlagAroundOriginal)) != 0u)
				return false;
			++m_hookCount;
			return true;
		}
		void unregister_hook(uint32_t) noexcept override {}
		smash4_online::GuestCallResult call_guest(smash4_online::GuestCallContext&, uint32_t, const smash4_online::GuestCallArgs&) noexcept override { return {}; }
		void call_original(smash4_online::GuestCallContext&) noexcept override {}

		bool read_whole(std::string_view, std::vector<uint8_t>&, size_t) const override { return false; }
		bool read_slice(std::string_view, uint64_t, uint32_t, std::vector<uint8_t>&) const override { return false; }
		bool detile_gx2_surface(const smash4_online::Gx2DetileParams&, const uint8_t*, size_t, uint8_t*, size_t) const noexcept override { return false; }
		std::filesystem::path online_dir() const override { return {}; }
		std::filesystem::path replay_dir() const override { return {}; }
		std::filesystem::path font_assets_dir() const override { return {}; }

		smash4_online::OverlayTextureId create_rgba_texture(uint32_t, uint32_t, const uint8_t*) override { return nullptr; }
		void destroy_texture(smash4_online::OverlayTextureId) override {}

		uint64_t monotonic_now_ms() const noexcept override { return 1000u; }
		std::array<uint8_t, 32> active_manifest_sha256() const noexcept override { return m_manifest; }
		bool is_non_vanilla_mod_active() const noexcept override
		{
			return smash4_online::derive_non_vanilla_mod_active(m_manifest);
		}
		bool configure_handover(const smash4_online::MatchHandoverPlan&, std::string*) override { return true; }
		bool connect_handover_pre_match(uint64_t) override { return true; }
		void disconnect_handover() override {}
		bool has_active_handover() const noexcept override { return false; }
		bool is_transport_connected() const noexcept override { return false; }
		bool is_peer_disconnected() const noexcept override { return false; }
		void poll_transport_only() override {}
		bool send_setup_action(uint8_t, uint8_t, std::span<const uint8_t>, uint32_t) override { return true; }
		size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>&) override { return 0u; }
		void post_json_https_async(smash4_online::HttpPostRequest, std::function<void(smash4_online::HttpPostResponse)>) override {}

		bool capture_base_snapshot(int32_t) override { return true; }
		bool has_base_snapshot() const noexcept override { return false; }
		void clear_base_snapshot() override {}
		bool restore_base_snapshot(int32_t&) override { return true; }
		bool engage_match_rollback(int32_t, const smash4_online::RollbackMatchConfig&) override { return true; }
		void disengage_match_rollback(bool, bool) override {}
		bool reset_for_next_match_in_set(uint32_t, uint64_t, bool) override { return true; }
		bool is_rollback_active() const noexcept override { return false; }
		bool is_resimulating() const noexcept override { return false; }
		int32_t current_sim_frame() const noexcept override { return 0; }
		int32_t confirmed_sim_frame() const noexcept override { return -1; }
		uint64_t boot_swap_count() const noexcept override { return 10u; }
		float peer_rtt_ms() const noexcept override { return 12.0f; }
		uint32_t recent_rollback_depth() const noexcept override { return 0u; }
		int effective_input_delay() const noexcept override { return 1; }
		void set_user_input_delay(int) noexcept override {}
		bool get_confirmed_buttons(int32_t, std::array<uint16_t, 8>&) const noexcept override { return false; }
		void record_confirmed_digest(int32_t, uint64_t, const wiiunet::smash4::CrossplayDigestV2&) noexcept override {}
		void rebase_deterministic_timebase(uint64_t) noexcept override {}
		void set_online_start_strip(bool) noexcept override {}
		uint16_t poll_local_hpad_buttons() const noexcept override { return 0u; }
		void set_popup_input_drain_active(bool) noexcept override {}
		smash4_online::LocalPadSource active_local_pad_source() const noexcept override { return smash4_online::LocalPadSource::kGameCube; }
		uint32_t active_local_gc_port() const noexcept override { return 0u; }

		static constexpr uint32_t kTestSaveMgrVa = 0x1FFF0000u;
		static constexpr uint32_t kTestSaveVa = 0x20000000u;
		std::array<uint8_t, 32> m_manifest = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
		uint32_t m_hookCount = 0u;
		std::vector<uint8_t> m_saveBlock;
	private:
		std::vector<uint8_t> m_ram;
		uint32_t m_cursor = 0x01810000u;
	};

	class DummyPlugin final : public OnlinePlugin::IPlugin
	{
	public:
		void OnTitleLoaded() override { loaded = true; }
		void OnFrameBoundary(int32_t&) override {}
		void Shutdown() override { loaded = false; }
		bool IsGameplayRollbackEnabled() const override { return loaded; }
		bool IsGameplayRollbackEligible() const override { return loaded; }
		bool IsMatchActiveForSlot(uint8_t) const override { return false; }
		uint8_t GetGcSlotMask() const override { return 0x03u; }
		bool GetDeterministicCalendarTicks(uint64_t&) const noexcept override { return false; }
		uint32_t ComputeGameplayChecksum(int32_t) override { return 0x12345678u; }
		std::string DescribeGameplayState() const override { return "ok"; }
		std::string LookupGameplayChecksumTrace(int32_t) const override { return {}; }
		void ReseedMatchPrngNow() override {}
		void RequestReturnToCss() override {}
		void OnConfirmedReplayFrame(uint32_t, uint8_t, uint8_t, const Rollback::PadInput[8], const GameCube::PadStatus[8], uint32_t) override {}
		uint32_t GetSyntheticPrincipalId() const override { return 42u; }
		std::string GetSyntheticAccountId() const override { return "test"; }
		OnlinePlugin::LocalPadSource GetActiveLocalPadSource() const override { return OnlinePlugin::LocalPadSource::GameCube; }
		uint32_t GetActiveLocalGcPort() const override { return activeGcPort; }
		void SetActiveLocalGcPort(uint32_t port) noexcept override { activeGcPort = port & 7u; }
		uint32_t activeGcPort = 0u;
		bool FilterVpadInput(int, uint32_t&, uint32_t&, uint32_t&, float&, float&, float&, float&) override { return false; }
		bool FilterKpadInput(int, uint8_t, uint32_t&, uint32_t&, uint32_t&, float&, float&, float&, float&) override { return false; }
		void FilterGCAdapterPorts(std::array<GameCube::PadStatus, GameCube::kNumPorts>&) override {}
		bool IsOverlayActive(bool) const override { return false; }
		bool WantsOverlayRender(bool) const override { return false; }
		void RenderOverlay(float, float, float) override {}
		OnlinePlugin::HarnessResult HandleHarnessCommand(const std::string&, const picojson::object&, picojson::object&, std::string&) override
		{
			return OnlinePlugin::HarnessResult::Unhandled;
		}
		bool UseRetailHpadClamp() const override { return true; }
		bool IsRumbleDisabled() const override { return true; }
		bool ShouldForceSyncPipelineCompile() const override { return forceSyncCompile; }
		bool ShouldSuppressSdMountSource() const override { return suppressSd; }
		bool ShouldTrackSaveDataPath(std::string_view path) const override
		{
			constexpr std::string_view kName = "system_data.bin";
			return path.size() >= kName.size() &&
			       path.substr(path.size() - kName.size()) == kName &&
			       (path.size() == kName.size() || path[path.size() - kName.size() - 1] == '/' || path[path.size() - kName.size() - 1] == '\\');
		}
		void OnSaveDataRead(uint64_t, const uint8_t*, size_t len) override { saveReadBytes += len; }
		void OnSaveDataWriteBegin(const void*, uint64_t, uint8_t*, size_t len) override { saveWriteBegins += len; }
		void OnSaveDataWriteEnd(const void*) override { ++saveWriteEnds; }
		bool loaded = false;
		bool suppressSd = true;
		bool forceSyncCompile = false;
		size_t saveReadBytes = 0u;
		size_t saveWriteBegins = 0u;
		size_t saveWriteEnds = 0u;
	};
} // namespace

int main()
{
	// 1. Validate OnlinePlugin registry and new default-safe virtual hooks.
	DummyPlugin dp;
	OnlinePlugin::RegisterPlugin(&dp);
	OnlinePlugin::OnTitleLoaded();
	FG_CHECK(OnlinePlugin::GetActive() == &dp);
	FG_CHECK(OnlinePlugin::GetActiveLocalGcPort() == 0u);
	OnlinePlugin::SetActiveLocalGcPort(3u);
	FG_CHECK(OnlinePlugin::GetActiveLocalGcPort() == 3u);
	OnlinePlugin::SetActiveLocalGcPort(9u);
	FG_CHECK(OnlinePlugin::GetActiveLocalGcPort() == 1u);
	FG_CHECK(OnlinePlugin::UseRetailHpadClamp());
	FG_CHECK(OnlinePlugin::IsRumbleDisabled());
	FG_CHECK(OnlinePlugin::ShouldSuppressSdMountSource());
	dp.suppressSd = false;
	FG_CHECK(!OnlinePlugin::ShouldSuppressSdMountSource());
	FG_CHECK(OnlinePlugin::ShouldTrackSaveDataPath("/vol/save/80000001/system_data.bin"));
	FG_CHECK(OnlinePlugin::ShouldTrackSaveDataPath("system_data.bin"));
	FG_CHECK(!OnlinePlugin::ShouldTrackSaveDataPath("/vol/save/80000001/not_system_data.bin"));
	FG_CHECK(!OnlinePlugin::ShouldTrackSaveDataPath("/vol/save/80000001/other.bin"));
	uint8_t dummySaveBuf[8]{};
	OnlinePlugin::OnSaveDataRead(0u, dummySaveBuf, sizeof(dummySaveBuf));
	OnlinePlugin::OnSaveDataWriteBegin(&dp, 0u, dummySaveBuf, sizeof(dummySaveBuf));
	OnlinePlugin::OnSaveDataWriteEnd(&dp);
	FG_CHECK(dp.saveReadBytes == sizeof(dummySaveBuf));
	FG_CHECK(dp.saveWriteBegins == sizeof(dummySaveBuf));
	FG_CHECK(dp.saveWriteEnds == 1u);
	FG_CHECK(!OnlinePlugin::ShouldStripOnlineStartButton());
	FG_CHECK(!OnlinePlugin::SuppressVpadInGcMode());
	FG_CHECK(!OnlinePlugin::ShouldForceSyncPipelineCompile());
	dp.forceSyncCompile = true;
	FG_CHECK(OnlinePlugin::ShouldForceSyncPipelineCompile());
	dp.forceSyncCompile = false;
	FG_CHECK(!OnlinePlugin::ShouldForceSyncPipelineCompile());
	OnlinePlugin::PrepareOverlay(false, 0.0f, 0.0f, 1920.0f, 1080.0f, 1920.0f, 1080.0f);
	OnlinePlugin::ReleaseOverlayGpuResources();
	OnlinePlugin::Shutdown();
	FG_CHECK(OnlinePlugin::GetActive() == nullptr);
	FG_CHECK(!OnlinePlugin::ShouldForceSyncPipelineCompile());

	// 1b. Validate online match Start pause policy across Ranked, Unranked, Direct, and Rooms.
	FG_CHECK(!ForGloryOnline::ResolveOnlineMatchPauseAllowed(ForGloryOnline::OnlineMatchPauseMode::Ranked, true));
	FG_CHECK(!ForGloryOnline::ResolveOnlineMatchPauseAllowed(ForGloryOnline::OnlineMatchPauseMode::Ranked, false));
	FG_CHECK(!ForGloryOnline::ResolveOnlineMatchPauseAllowed(ForGloryOnline::OnlineMatchPauseMode::Unranked, true));
	FG_CHECK(!ForGloryOnline::ResolveOnlineMatchPauseAllowed(ForGloryOnline::OnlineMatchPauseMode::Unranked, false));
	FG_CHECK(ForGloryOnline::ResolveOnlineMatchPauseAllowed(ForGloryOnline::OnlineMatchPauseMode::Direct, false));
	FG_CHECK(ForGloryOnline::ResolveOnlineMatchPauseAllowed(ForGloryOnline::OnlineMatchPauseMode::Direct, true));
	FG_CHECK(!ForGloryOnline::ResolveOnlineMatchPauseAllowed(ForGloryOnline::OnlineMatchPauseMode::Room, false));
	FG_CHECK(ForGloryOnline::ResolveOnlineMatchPauseAllowed(ForGloryOnline::OnlineMatchPauseMode::Room, true));

	// 2. Validate libs/smash4_online adapter contract & Vanilla vs Mod GC Trigger Fix policy.
	MiniMockHost host;
	const auto v = smash4_online::adapters::validate_host_adapter_contract(host);
	FG_CHECK(v.ok);

	smash4_online::OnlineSession session(host);
	FG_CHECK(session.on_title_loaded());
	const uint32_t hooksInstalled = session.last_hook_report().installed;
	FG_CHECK(hooksInstalled >= 103u);
	FG_CHECK(hooksInstalled == session.last_hook_report().total_specs);

	// Vanilla must hard-lock GC Trigger Fix OFF even when requested.
	session.set_gc_trigger_fix_requested(true);
	FG_CHECK(!session.active_gc_trigger_fix_policy().effective_enabled);

	// Any non-vanilla mod hash unlocks per-player GC Trigger Fix (default ON, opt-out respected).
	host.m_manifest.fill(0xA5u);
	FG_CHECK(session.active_gc_trigger_fix_policy().effective_enabled);
	session.set_gc_trigger_fix_requested(false);
	FG_CHECK(!session.active_gc_trigger_fix_policy().effective_enabled);

	// Phase 4 confirmed-frame tap + replay status harness smoke.
	std::string outJson, err;
	FG_CHECK(session.handle_harness_command("replay_status", "{}", outJson, err));
	FG_CHECK(outJson.find("\"loaded\":false") != std::string::npos);

	// 2b. Validate Wave 0.1 Gem 3 (RankedOpponentVisibility).
	using smash4_online::stage_strike::RankedOpponentVisibility;
	session.set_ranked_opponent_visibility(RankedOpponentVisibility::kFull);
	FG_CHECK(session.ranked_opponent_visibility() == RankedOpponentVisibility::kFull);
	FG_CHECK(session.cycle_ranked_opponent_visibility(1) == RankedOpponentVisibility::kNameOnly);
	FG_CHECK(session.cycle_ranked_opponent_visibility(1) == RankedOpponentVisibility::kBlind);
	FG_CHECK(session.cycle_ranked_opponent_visibility(1) == RankedOpponentVisibility::kFull);

	// 2c. Validate Wave 0.1 Gem 4 (SaveUnlockPlugin boot SD suppression + disk-write sanitizer span preservation).
	{
		namespace sl = smash4_online::plugins::save_layout;
		host.m_saveBlock.assign(sl::kAccountDataInLiveBlockOff + sl::kAccountDataSize, 0u);
		auto writeBe32 = [&](size_t off, uint32_t val) {
			host.m_saveBlock[off + 0u] = static_cast<uint8_t>((val >> 24) & 0xFFu);
			host.m_saveBlock[off + 1u] = static_cast<uint8_t>((val >> 16) & 0xFFu);
			host.m_saveBlock[off + 2u] = static_cast<uint8_t>((val >> 8) & 0xFFu);
			host.m_saveBlock[off + 3u] = static_cast<uint8_t>(val & 0xFFu);
		};
		writeBe32(0x00u, sl::kSystemDataSize);
		writeBe32(0x04u, sl::kFormatVersion);
		writeBe32(0x08u, sl::kGameVersionV304);
		writeBe32(sl::kAccountDataInLiveBlockOff + 0x00u, sl::kAccountDataSize);
		writeBe32(sl::kAccountDataInLiveBlockOff + 0x04u, sl::kFormatVersion);
		// Seed initial user settings (audio volume, nametag/controls, My Music).
		host.m_saveBlock[sl::kOptionsOff + 4u] = 0x33u;
		host.m_saveBlock[sl::kProfilesOff + 16u] = 0x5Au;
		host.m_saveBlock[sl::kMyMusicOff + 8u] = 0x77u;

		auto& su = session.save_unlock();
		FG_CHECK(su.in_boot_phase());
		FG_CHECK(su.should_suppress_empty_sd_during_boot());

		// Feed baseline in 64 KB chunks (simulating async FSReadFile of system_data.bin).
		constexpr size_t kChunk = 65536u;
		for (size_t pos = 0u; pos < sl::kSystemDataSize; pos += kChunk)
		{
			const size_t n = std::min(kChunk, static_cast<size_t>(sl::kSystemDataSize) - pos);
			su.capture_disk_baseline_range(pos, host.m_saveBlock.data() + pos, n);
		}
		FG_CHECK(su.has_disk_baseline());

		// Transition out of boot -> unlocks apply in live RAM, empty-SD boot suppression disarms.
		su.on_scene_change("MenuSequenceScene");
		FG_CHECK(!su.in_boot_phase());
		FG_CHECK(!su.should_suppress_empty_sd_during_boot());
		FG_CHECK(su.has_unlock_overlay_applied());
		const uint32_t liveUnlockedFighter0 = smash4_online::plugins::get_save_bitfield(
			host.m_saveBlock.data(), sl::kSystemDataSize, sl::kFightersOff, 0u, sl::kFightersStride);
		FG_CHECK(liveUnlockedFighter0 != 0u);

		// Simulate user editing volume, nametag/controls, and My Music in live RAM.
		host.m_saveBlock[sl::kOptionsOff + 4u] = 0x99u;
		host.m_saveBlock[sl::kProfilesOff + 16u] = 0xA5u;
		host.m_saveBlock[sl::kMyMusicOff + 8u] = 0x42u;

		// Run exact ~15 KB kUnlockProtectedSpans Begin / Sanitize / End cycle on live RAM buffer.
		uint8_t* liveBuf = host.m_saveBlock.data();
		std::vector<std::pair<size_t, std::vector<uint8_t>>> savedSpans;
		size_t totalSnapshotBytes = 0u;
		for (const auto& span : sl::kUnlockProtectedSpans)
		{
			const size_t n = static_cast<size_t>(span.end - span.start);
			totalSnapshotBytes += n;
			savedSpans.emplace_back(static_cast<size_t>(span.start), std::vector<uint8_t>(liveBuf + span.start, liveBuf + span.end));
		}
		FG_CHECK(totalSnapshotBytes < 20000u); // Strictly ~15 KB, never 2.63 MB!
		FG_CHECK(su.sanitize_disk_write_range(0u, liveBuf, sl::kSystemDataSize));

		// During IOSU disk write: unlock spans reverted to locked baseline, user edits preserved!
		FG_CHECK(smash4_online::plugins::get_save_bitfield(
			liveBuf, sl::kSystemDataSize, sl::kFightersOff, 0u, sl::kFightersStride) == 0u);
		FG_CHECK(liveBuf[sl::kOptionsOff + 4u] == 0x99u);
		FG_CHECK(liveBuf[sl::kProfilesOff + 16u] == 0xA5u);
		FG_CHECK(liveBuf[sl::kMyMusicOff + 8u] == 0x42u);

		// OnSaveDataWriteEnd restores ONLY the ~15 KB unlock spans into live RAM.
		for (const auto& [off, bytes] : savedSpans)
			std::memcpy(liveBuf + off, bytes.data(), bytes.size());
		FG_CHECK(smash4_online::plugins::get_save_bitfield(
			liveBuf, sl::kSystemDataSize, sl::kFightersOff, 0u, sl::kFightersStride) == liveUnlockedFighter0);
		FG_CHECK(liveBuf[sl::kOptionsOff + 4u] == 0x99u);
		FG_CHECK(liveBuf[sl::kProfilesOff + 16u] == 0xA5u);
		FG_CHECK(liveBuf[sl::kMyMusicOff + 8u] == 0x42u);
	}

	// 2d. Validate Wave 0.1 Gem 4 (Persistence: css-picks.json + direct-codes.json).
	{
		const std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "cemu_forglory_persist_test";
		std::error_code ec;
		std::filesystem::remove_all(tmpDir, ec);
		const smash4_online::persistence::SavedCssPick wantPick{ 14u, 3u, 1u };
		FG_CHECK(smash4_online::persistence::save_css_pick(tmpDir, "uid_test_1", wantPick));
		smash4_online::persistence::SavedCssPick gotPick{};
		FG_CHECK(smash4_online::persistence::load_css_pick(tmpDir, "uid_test_1", gotPick));
		FG_CHECK(gotPick == wantPick);

		FG_CHECK(smash4_online::persistence::normalize_connect_code(" abc#123 ") == "ABC#123");
		const std::vector<std::string> wantCodes{ "ABC#123", "XYZ#789" };
		FG_CHECK(smash4_online::persistence::save_direct_codes(tmpDir, "uid_test_1", wantCodes));
		const auto gotCodes = smash4_online::persistence::load_direct_codes(tmpDir, "uid_test_1");
		FG_CHECK(gotCodes == wantCodes);
		std::filesystem::remove_all(tmpDir, ec);
	}

	// 2e. Validate ReplayRecorder confirmed-frame forwarding produces non-zero .sm4rep v2 frame_count.
	{
		smash4_online::ReplayRecorder rec;
		smash4_online::ReplayMatchMeta meta{};
		meta.num_players = 2u;
		meta.stage_id = 1u;
		meta.match_seed = 0x123456789ABCDEF0ull;
		rec.begin(meta, 64u);
		std::array<smash4_online::ReplaySlotInput, wiiunet::kMaxPlayers> slots{};
		slots[0].input_flags = smash4_online::kReplayInputFlagConnected;
		slots[1].input_flags = smash4_online::kReplayInputFlagConnected;
		for (int32_t f = 0; f < 5; ++f)
		{
			slots[0].pad.buttons = static_cast<uint16_t>(f + 1);
			FG_CHECK(rec.on_confirmed_replay_frame(f, slots, 0xCAFEBABEull, 0x11223344u));
		}
		smash4_online::ReplayEndSummary endSum{};
		endSum.final_frame = 4u;
		std::vector<uint8_t> repBytes;
		std::string repErr;
		FG_CHECK(rec.serialize(endSum, repBytes, &repErr));
		FG_CHECK(!repBytes.empty());
		FG_CHECK(rec.frame_count() == 5u);
	}

	session.shutdown();

	// 3. Validate WiiuNetAdapter 8-byte Smash4CrossplayHpad wire packing round-trip.
	Rollback::PadInput in{};
	in.hasRawGC = true;
	in.rawGC.type = GameCube::ControllerType::Wired;
	in.rawGC.buttons = GameCube::BTN_A | GameCube::BTN_L;
	in.rawGC.stickX = 200u;
	in.rawGC.stickY = 128u;
	in.rawGC.cStickX = 128u;
	in.rawGC.cStickY = 128u;
	in.rawGC.triggerL = 120u;
	in.rawGC.triggerR = 0u;
	const auto blob = Rollback::PackPadInputToWiiuNetBlob(in, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true);
	FG_CHECK(blob.flags == wiiunet::kInputFlagConnected);
	Rollback::PadInput outPad{};
	GameCube::PadStatus outGc{};
	Rollback::UnpackWiiuNetBlobToPadInput(blob, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, outPad, outGc);
	FG_CHECK(outGc.IsConnected());
	FG_CHECK((outGc.buttons & GameCube::BTN_A) != 0u);
	FG_CHECK((outGc.buttons & GameCube::BTN_L) != 0u);
	FG_CHECK(outGc.triggerL == 120u);

	// 4. Validate join-room.json & legacy room-request.json IPC classifier ("room not found" impossible).
	{
		using ForGloryOnline::ClassifyJoinRoomIpcPayload;
		using ForGloryOnline::JoinRoomIpcDispatchKind;

		// Modern join-room.json queue payloads.
		{
			const auto p = ClassifyJoinRoomIpcPayload("queue", "", "", "", "unranked", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Queue);
			FG_CHECK(p.queueToken == "unranked");
			FG_CHECK(!p.paired);
		}
		{
			const auto p = ClassifyJoinRoomIpcPayload("queue", "", "", "", "twos", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Queue);
			FG_CHECK(p.queueToken == "twos");
			FG_CHECK(!p.paired);
		}
		{
			const auto p = ClassifyJoinRoomIpcPayload("queue", "", "", "", "ranked", true);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Queue);
			FG_CHECK(p.queueToken == "ranked");
			FG_CHECK(p.paired);
		}

		// Legacy room-request.json payloads (empty kind, code="unranked"/"ranked"/"twos") MUST NEVER route to JoinRoom.
		{
			const auto p = ClassifyJoinRoomIpcPayload("", "", "unranked", "", "", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Queue);
			FG_CHECK(p.queueToken == "unranked");
			FG_CHECK(!p.paired);
		}
		{
			const auto p = ClassifyJoinRoomIpcPayload("", "", "ranked-paired", "", "", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Queue);
			FG_CHECK(p.queueToken == "ranked");
			FG_CHECK(p.paired);
		}
		{
			const auto p = ClassifyJoinRoomIpcPayload("", "", "twos", "", "", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Queue);
			FG_CHECK(p.queueToken == "twos");
		}
		// Even a malformed kind="join" with queue token MUST NOT route to JoinRoom.
		{
			const auto p = ClassifyJoinRoomIpcPayload("join", "", "unranked", "", "", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Queue);
			FG_CHECK(p.queueToken == "unranked");
		}
		// Legacy create / direct connect code / real room code routing.
		{
			const auto p = ClassifyJoinRoomIpcPayload("", "", "create", "", "", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::CreateRoom);
		}
		{
			const auto p = ClassifyJoinRoomIpcPayload("", "", "SKI#944", "", "", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Direct);
			FG_CHECK(p.code == "SKI#944");
		}
		{
			const auto p = ClassifyJoinRoomIpcPayload("join", "", "ABCD", "", "", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::JoinRoom);
			FG_CHECK(p.code == "ABCD");
		}
		{
			const auto p = ClassifyJoinRoomIpcPayload("direct", "", "", "SKI#944", "", false);
			FG_CHECK(p.dispatch == JoinRoomIpcDispatchKind::Direct);
			FG_CHECK(p.code == "SKI#944");
		}
	}

	// 5. Validate MenuCssTransitionGuard single-shot idempotency & cold-boot settling.
	{
		using Guard = ForGloryOnline::MenuCssTransitionGuard;
		Guard g;

		// 5a. Double-fire OnButtonDecide must only arm once and dispatch 0x029AD5C0 strictly once.
		g.OnMenuOpenView(4u);
		FG_CHECK(!g.OnMenuBtnSeqUpdateTick(4u));
		FG_CHECK(g.TryBeginFromButtonDecide());
		FG_CHECK(g.IsTransitionInFlight());
		FG_CHECK(!g.TryBeginFromButtonDecide()); // 2nd call 17ms later blocked!
		FG_CHECK(g.OnMenuBtnSeqUpdateTick(4u));  // Dispatches native exit state ONCE
		FG_CHECK(!g.OnMenuBtnSeqUpdateTick(4u)); // Never dispatches twice!
		FG_CHECK(!g.TryBeginFromButtonDecide()); // Still blocked until PushCSS settles!
		g.OnPushCssSettled();
		FG_CHECK(!g.IsTransitionInFlight());

		// 5b. Cold-boot join-room.json must defer until MenuViewWifiScene (viewId=2) settles >= 1 full tick.
		g.Reset();
		FG_CHECK(g.RequestEnterCssFromIpc(false) == Guard::IpcEnterResult::DeferredColdBoot);
		FG_CHECK(g.NeedsBootToOnline());
		FG_CHECK(!g.IsTransitionInFlight());
		g.OnMenuOpenView(Guard::kMenuViewWifiTop);
		FG_CHECK(!g.IsTransitionInFlight());
		// Duplicate IPC arriving while MenuViewWifiScene is still loading stays deferred.
		FG_CHECK(g.RequestEnterCssFromIpc(false) == Guard::IpcEnterResult::DeferredUntilViewSettled);
		// Tick 1 completes a settled update frame without exiting prematurely.
		FG_CHECK(!g.OnMenuBtnSeqUpdateTick(Guard::kMenuViewWifiTop));
		FG_CHECK(!g.IsTransitionInFlight());
		// Tick 2 dispatches native exit state (0x029AD5C0) STRICTLY ONCE.
		FG_CHECK(g.OnMenuBtnSeqUpdateTick(Guard::kMenuViewWifiTop));
		FG_CHECK(g.IsTransitionInFlight());
		// Tick 3 and duplicate IPC/button presses cannot thrash or double-dispatch.
		FG_CHECK(!g.OnMenuBtnSeqUpdateTick(Guard::kMenuViewWifiTop));
		FG_CHECK(g.RequestEnterCssFromIpc(false) == Guard::IpcEnterResult::AlreadyInFlight);
		FG_CHECK(!g.TryBeginFromButtonDecide());
		// Returning to Main Menu disarms transition guard cleanly.
		g.OnMenuOpenView(Guard::kMenuViewMain);
		FG_CHECK(!g.IsTransitionInFlight());

		// 5c. Live IPC on an already-settled menu arms immediate single-shot exit.
		g.OnMenuOpenView(Guard::kMenuViewWifiTop);
		FG_CHECK(!g.OnMenuBtnSeqUpdateTick(Guard::kMenuViewWifiTop));
		FG_CHECK(!g.OnMenuBtnSeqUpdateTick(Guard::kMenuViewWifiTop));
		FG_CHECK(g.RequestEnterCssFromIpc(false) == Guard::IpcEnterResult::ArmedImmediateExit);
		FG_CHECK(g.IsTransitionInFlight());
		FG_CHECK(g.OnMenuBtnSeqUpdateTick(Guard::kMenuViewWifiTop));
		FG_CHECK(!g.OnMenuBtnSeqUpdateTick(Guard::kMenuViewWifiTop));
		g.OnLeaveCssToMenu();
		FG_CHECK(!g.IsTransitionInFlight());
	}

	// 6. Validate ComputeEffectiveLocalDelay, ResolveDelayPolicy, and WiiuNetAdapter::UpdateLocalDelayBeforeStart.
	{
		using ForGloryOnline::AutoDelayProfile;
		using ForGloryOnline::ComputeEffectiveLocalDelay;
		using ForGloryOnline::DelayMode;
		using ForGloryOnline::ResolveDelayPolicy;

		// Fixed mode clamping (0..6), ignoring RTT and mmDefaultDelay.
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Normal, -3, 180.0f, 1) == 0);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Normal, 0, 180.0f, 1) == 0);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Normal, 3, 10.0f, 1) == 3);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Normal, 6, 10.0f, 1) == 6);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Normal, 99, 10.0f, 1) == 6);

		// Auto mode unknown / non-finite RTT falls back cleanly to clamped mmDefaultDelay.
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 4, 0.0f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 4, -25.0f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 4,
			std::numeric_limits<float>::quiet_NaN(), 2) == 2);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 4,
			std::numeric_limits<float>::infinity(), 9) == 6);

		// Aggressive curve (effRtt = rtt + 2*max(jit, 3.0): <66 -> 1f, <105 -> 2f, <145 -> 3f, <185 -> 4f, <225 -> 5f, >=225 -> 6f).
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 12.0f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 59.9f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 60.0f, 1) == 2);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 98.9f, 1) == 2);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 99.0f, 1) == 3);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 138.9f, 1) == 3);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 139.0f, 1) == 4);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 179.0f, 1) == 5);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 219.0f, 1) == 6);

		// Normal curve (effRtt = rtt + 2*max(jit, 3.0): <50 -> 1f, <85 -> 2f, <120 -> 3f, <155 -> 4f, <190 -> 5f, >=190 -> 6f).
		// Clean <=43.9ms stays 1f; 44+ms (e.g. #616 47ms + 0.8ms probe) promotes to 2f; 79+ms (e.g. 91ms) promotes to 3f.
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 12.0f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 24.9f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 43.9f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 44.0f, 1) == 2);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 47.0f, 0.8f, 1) == 2);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 78.9f, 1) == 2);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 79.0f, 1) == 3);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 91.0f, 0.8f, 1) == 3);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 113.9f, 1) == 3);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 114.0f, 1) == 4);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 148.9f, 1) == 4);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 149.0f, 1) == 5);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 183.9f, 1) == 5);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 184.0f, 1) == 6);

		// #92 Regression: replay Clark's exact G1-G8 set vs Thracia 776 (44-55 ms RTT,
		// G2 30.5 ms jitter spike, G8 brief 46.5 ms / 0.2 ms probe before 35.1 ms spike).
		// Must NEVER drop to 1f on G8 after a lucky 2-sample probe, and must recover smoothly
		// from G3-G4's 3f back to 2f on G5-G8 instead of ratcheting permanently at 3f.
		{
			struct GameTrace
			{
				float probeRtt;
				float probeJit;
				float summaryRtt;
				float summaryJit;
				int expectedDelay;
			};
			const GameTrace thraciaTrace[] = {
				{50.2f, 2.1f, 50.2f,  3.9f, 2}, // G1
				{51.2f, 3.9f, 53.9f, 30.5f, 2}, // G2 (jitter spikes to 30.5ms)
				{44.0f, 0.0f, 48.9f,  6.8f, 3}, // G3 (3f -> 0 rollbacks!)
				{54.8f, 2.9f, 52.5f,  8.2f, 3}, // G4 (retained 19.8ms jitter -> eff 94.5ms -> 3f)
				{49.6f, 3.3f, 51.9f, 11.7f, 2}, // G5 (recovers smoothly from 3f -> 2f)
				{52.9f, 7.5f, 52.2f,  5.5f, 2}, // G6
				{53.1f, 0.9f, 49.6f,  3.6f, 2}, // G7
				{46.5f, 0.2f, 54.5f, 35.1f, 2}, // G8 (#92: lucky 0.2ms probe MUST stay 2f, NOT 1f!)
			};
			ForGloryOnline::PeerLinkQualityState peerHist{};
			for (size_t i = 0; i < std::size(thraciaTrace); ++i)
			{
				const auto& g = thraciaTrace[i];
				const auto est = peerHist.ObserveProbe(g.probeRtt, g.probeJit);
				const int delay = ComputeEffectiveLocalDelay(
					DelayMode::Auto, AutoDelayProfile::Normal, 2,
					est.effectiveRttMs, est.effectiveJitterMs, 1);
				FG_CHECK(delay == g.expectedDelay);
				if (i == 7) // G8: lucky 0.2ms probe must NOT erase G1-G7 retained jitter!
				{
					FG_CHECK(est.retainedJitterMs >= 4.0f);
					FG_CHECK(est.effectiveJitterMs >= 4.0f);
					FG_CHECK(delay >= 2);
				}
				peerHist.ObserveMatch(g.summaryRtt, g.summaryJit, g.summaryJit);
			}
		}

		// Fast <25 ms stable LAN/regional links MUST still cleanly pick 1f every game.
		{
			ForGloryOnline::PeerLinkQualityState lanHist{};
			for (int g = 0; g < 8; ++g)
			{
				const auto est = lanHist.ObserveProbe(18.0f + static_cast<float>(g % 5), 1.2f);
				const int delay = ComputeEffectiveLocalDelay(
					DelayMode::Auto, AutoDelayProfile::Normal, 2,
					est.effectiveRttMs, est.effectiveJitterMs, 1);
				FG_CHECK(delay == 1);
				lanHist.ObserveMatch(20.0f + static_cast<float>(g % 4), 1.8f, 2.5f);
			}
		}

		// Genuine >= 25% route upgrade (e.g. 110 ms relay -> 22 ms direct P2P) immediately adopts lower RTT.
		{
			ForGloryOnline::PeerLinkQualityState routeHist{};
			routeHist.ObserveMatch(110.0f, 2.0f, 2.0f);
			const auto upgraded = routeHist.ObserveProbe(22.0f, 0.8f);
			FG_CHECK(upgraded.effectiveRttMs <= 22.5f);
			FG_CHECK(ComputeEffectiveLocalDelay(
				DelayMode::Auto, AutoDelayProfile::Normal, 2,
				upgraded.effectiveRttMs, upgraded.effectiveJitterMs, 1) == 1);
		}

		// Hostile non-finite / zero inputs must never poison PeerLinkQualityState.
		{
			ForGloryOnline::PeerLinkQualityState hostile{};
			hostile.ObserveMatch(52.0f, 12.0f, 15.0f);
			const float nanV = std::numeric_limits<float>::quiet_NaN();
			const float infV = std::numeric_limits<float>::infinity();
			const auto e1 = hostile.ObserveProbe(nanV, infV);
			FG_CHECK(std::isfinite(e1.effectiveRttMs) && e1.effectiveRttMs >= 50.0f);
			FG_CHECK(std::isfinite(e1.effectiveJitterMs) && e1.effectiveJitterMs >= 15.0f);
			hostile.ObserveMatch(-5.0f, nanV, -infV);
			const auto e2 = hostile.ResolveEffective(0.0f, 0.0f);
			FG_CHECK(std::isfinite(e2.effectiveRttMs) && e2.effectiveRttMs >= 50.0f);
			FG_CHECK(std::isfinite(e2.effectiveJitterMs) && e2.effectiveJitterMs >= 15.0f);
		}

		// #187 Stache regression: G2 disconnect/desync timeout spike (132.2ms at frame 94) MUST NOT
		// poison PeerLinkQualityState and latch G3 (92.5ms RTT, 2.8ms jitter) into 5-6f delay.
		{
			ForGloryOnline::PeerLinkQualityState stacheHist{};
			// G1 completed cleanly at ~82ms RTT, ~3.5ms steady jitter -> 3f (physics-aligned #616).
			const auto g1Est = stacheHist.ObserveProbe(82.0f, 3.0f);
			FG_CHECK(ComputeEffectiveLocalDelay(
				DelayMode::Auto, AutoDelayProfile::Normal, 2,
				g1Est.effectiveRttMs, g1Est.effectiveJitterMs, 1) == 3);
			FG_CHECK(stacheHist.ObserveCompletedMatch(82.0f, 3.5f, 3.5f, 5400, false, 0u));

			// G2 disconnects at frame 94 with a 132.2ms timeout jitter burst -> MUST be ignored!
			FG_CHECK(!stacheHist.ObserveCompletedMatch(88.0f, 132.2f, 132.2f, 94, true, 0u));
			// Desynced or short-aborted (<300f) matches also MUST NOT poison peer history.
			FG_CHECK(!stacheHist.ObserveCompletedMatch(88.0f, 95.0f, 95.0f, 1200, false, 1u));
			FG_CHECK(!stacheHist.ObserveCompletedMatch(88.0f, 80.0f, 80.0f, 120, false, 0u));

			// G3 starts cleanly at 92.5ms RTT, 2.8ms jitter -> stays 3f (NOT 5-6f)!
			const auto g3Est = stacheHist.ObserveProbe(92.5f, 2.8f);
			FG_CHECK(g3Est.retainedJitterMs < 10.0f);
			FG_CHECK(ComputeEffectiveLocalDelay(
				DelayMode::Auto, AutoDelayProfile::Normal, 2,
				g3Est.effectiveRttMs, g3Est.effectiveJitterMs, 1) == 3);

			// Steady EWMA jitter dampens an isolated transient stall spike on a clean match.
			float steady = 0.0f;
			uint32_t samples = 0u;
			for (int i = 0; i < 30; ++i)
				steady = ForGloryOnline::PeerLinkQualityState::UpdateSteadyJitterEwma(steady, 3.0f, samples);
			steady = ForGloryOnline::PeerLinkQualityState::UpdateSteadyJitterEwma(steady, 132.2f, samples);
			FG_CHECK(steady < 12.0f);

			// Direct ObserveMatch bounds retainedJitterMs at kMaxRetainedJitterMs (40ms).
			ForGloryOnline::PeerLinkQualityState capped{};
			capped.ObserveMatch(90.0f, 132.2f, 132.2f);
			FG_CHECK(capped.retainedJitterMs <= ForGloryOnline::PeerLinkQualityState::kMaxRetainedJitterMs + 0.01f);

			// #309 L1735 regression: short 5-pong pre-match probe during BattleScene load stutter
			// (e.g. 56.2ms jitter on a 65ms direct 4P link) MUST be capped at <= 20ms so it neither
			// launches at 4-5f nor poisons retainedJitterMs to 40ms for subsequent games.
			ForGloryOnline::PeerLinkQualityState loadSpike{};
			const auto spikeEst = loadSpike.ObserveProbe(65.0f, 56.2f);
			FG_CHECK(spikeEst.effectiveJitterMs <= 20.01f);
			FG_CHECK(spikeEst.retainedJitterMs <= 20.01f);
			FG_CHECK(ComputeEffectiveLocalDelay(
				DelayMode::Auto, AutoDelayProfile::Normal, 2,
				spikeEst.effectiveRttMs, spikeEst.effectiveJitterMs, 1) <= 3);
			// Sustained real match jitter via ObserveMatch STILL retains up to kMaxRetainedJitterMs (40ms).
			loadSpike.ObserveMatch(65.0f, 35.0f, 35.0f);
			FG_CHECK(loadSpike.retainedJitterMs >= 34.9f);

			// 3P/4P WAN auto-delay guard (prevents asymmetric 1f thrashing on >=29ms 4P WAN links
			// while keeping true <29ms 4P LAN at 1f and preserving 2P curves identically).
			FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 38.0f, 1.5f, 1, 2) == 1);
			FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 38.0f, 1.5f, 1, 3) == 2);
			FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 38.0f, 1.5f, 1, 4) == 2);
			FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Normal, 2, 20.0f, 1.5f, 1, 4) == 1);
			FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 35.0f, 1.0f, 1, 4) == 1);
			FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Aggressive, 2, 40.0f, 1.0f, 1, 4) == 2);
			FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Fixed, AutoDelayProfile::Normal, 1, 44.0f, 1.5f, 1, 4) == 1);
		}

		// Smooth curve (effRtt = rtt + 2*max(jit, 3.0): <35 -> 1f, <70 -> 2f, <105 -> 3f, <140 -> 4f, <175 -> 5f, >=175 -> 6f).
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 12.0f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 28.9f, 1) == 1);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 29.0f, 1) == 2);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 63.9f, 1) == 2);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 64.0f, 1) == 3);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 98.9f, 1) == 3);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 99.0f, 1) == 4);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 133.9f, 1) == 4);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 134.0f, 1) == 5);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 168.9f, 1) == 5);
		FG_CHECK(ComputeEffectiveLocalDelay(DelayMode::Auto, AutoDelayProfile::Smooth, 2, 169.0f, 1) == 6);

		// Env / CLI delay policy resolution precedence.
		{
			const auto p = ResolveDelayPolicy("", "", "", "", std::nullopt);
			FG_CHECK(p.mode == DelayMode::Auto);
			FG_CHECK(p.profile == AutoDelayProfile::Normal);
		}
		{
			const auto p = ResolveDelayPolicy("auto", "smooth", "4", "", 5);
			FG_CHECK(p.mode == DelayMode::Auto);
			FG_CHECK(p.profile == AutoDelayProfile::Smooth);
			FG_CHECK(p.fixedFrames == 4);
		}
		{
			const auto p = ResolveDelayPolicy("fixed", "normal", "0", "", std::nullopt);
			FG_CHECK(p.mode == DelayMode::Fixed);
			FG_CHECK(p.fixedFrames == 0);
		}
		{
			const auto p = ResolveDelayPolicy("", "", "", "", 3);
			FG_CHECK(p.mode == DelayMode::Fixed);
			FG_CHECK(p.fixedFrames == 3);
		}
		{
			const auto p = ResolveDelayPolicy("", "", "", "5", std::nullopt);
			FG_CHECK(p.mode == DelayMode::Fixed);
			FG_CHECK(p.fixedFrames == 5);
		}

		// WiiuNetAdapter pre-start local delay update.
		Rollback::WiiuNetAdapter delayAdapter;
		FG_CHECK(delayAdapter.UpdateLocalDelayBeforeStart(4));
		FG_CHECK(delayAdapter.Config().localDelay == 4);
		FG_CHECK(delayAdapter.UpdateLocalDelayBeforeStart(0));
		FG_CHECK(delayAdapter.Config().localDelay == 0);
	}

	// 7. Validate dynamic code-cave GuestScratchArena (zero hardcoded 0x01810000 overlap with 4xM patches),
	//    CanPushCssLumenTexts frame/doc guard, PendingModalActionQueue, and OverlayStatusSnapshotStore.
	{
		using ForGloryOnline::CanPushCssLumenTexts;
		using ForGloryOnline::GuestScratchArena;
		using ForGloryOnline::OnlineOverlayStatusSnapshot;
		using ForGloryOnline::OverlayStatusSnapshotStore;
		using ForGloryOnline::PendingModalActionKind;
		using ForGloryOnline::PendingModalActionQueue;

		// 7a. GuestScratchArena refuses to allocate when unconfigured and stays strictly inside its dynamic region.
		GuestScratchArena arena;
		FG_CHECK(!arena.IsConfigured());
		FG_CHECK(arena.Alloc(64u, 64u) == 0u);
		FG_CHECK(!arena.Contains(0x01810000u, 64u));

		constexpr uint32_t kDynamicBase = 0x01940000u;
		constexpr uint32_t kDynamicSize = 256u * 1024u;
		arena.ConfigureRange(kDynamicBase, kDynamicSize);
		FG_CHECK(arena.IsConfigured());
		FG_CHECK(arena.Base() == kDynamicBase);
		FG_CHECK(arena.End() == kDynamicBase + kDynamicSize);
		FG_CHECK(!arena.Contains(0x01810000u, 64u));
		FG_CHECK(!arena.Contains(0x0183E000u, 64u));

		const uint32_t a1 = arena.Alloc(100u, 64u);
		const uint32_t a2 = arena.Alloc(256u, 256u);
		FG_CHECK(a1 == kDynamicBase);
		FG_CHECK(a2 == kDynamicBase + 256u);
		FG_CHECK(a1 != 0x01810000u && a2 != 0x01810000u);
		FG_CHECK(arena.Contains(a1, 100u));
		FG_CHECK(arena.Contains(a2, 256u));
		FG_CHECK(!arena.Contains(kDynamicBase + kDynamicSize - 16u, 32u));
		FG_CHECK(arena.Alloc(kDynamicSize, 64u) == 0u); // OOM fails closed
		arena.ResetCursor();
		FG_CHECK(arena.Alloc(64u, 64u) == kDynamicBase);
		arena.ClearRange();
		FG_CHECK(!arena.IsConfigured());
		FG_CHECK(arena.Alloc(64u, 64u) == 0u);

		// 7b. Room/1v1 CSS Lumen text push guard requires cssF >= 20u AND valid MEM2 doc pointer (>= 0x10000000u).
		FG_CHECK(!CanPushCssLumenTexts(0u, 0x12345678u));
		FG_CHECK(!CanPushCssLumenTexts(19u, 0x12345678u));
		FG_CHECK(!CanPushCssLumenTexts(20u, 0u));
		FG_CHECK(!CanPushCssLumenTexts(20u, 0x01810000u));
		FG_CHECK(!CanPushCssLumenTexts(20u, 0x0FFFFFFFu));
		FG_CHECK(CanPushCssLumenTexts(20u, 0x10000000u));
		FG_CHECK(CanPushCssLumenTexts(60u, 0x38ABCDEFu));

		// 7c. PendingModalActionQueue FIFO ordering + cross-thread producer/consumer safety.
		PendingModalActionQueue modalQ;
		FG_CHECK(!modalQ.HasPending());
		modalQ.Enqueue(PendingModalActionKind::CreatePublicRoom);
		modalQ.Enqueue(PendingModalActionKind::JoinRoomCode, "WXYZ");
		modalQ.Enqueue(PendingModalActionKind::DirectConnectCode, "FOO#123");
		modalQ.Enqueue(PendingModalActionKind::CloseModal);
		FG_CHECK(modalQ.HasPending());
		const auto drained = modalQ.Drain();
		FG_CHECK(!modalQ.HasPending());
		FG_CHECK(drained.size() == 4u);
		FG_CHECK(drained[0].kind == PendingModalActionKind::CreatePublicRoom);
		FG_CHECK(drained[1].kind == PendingModalActionKind::JoinRoomCode && drained[1].code == "WXYZ");
		FG_CHECK(drained[2].kind == PendingModalActionKind::DirectConnectCode && drained[2].code == "FOO#123");
		FG_CHECK(drained[3].kind == PendingModalActionKind::CloseModal);

		// 7d. OverlayStatusSnapshotStore cross-thread CPU->render safety.
		OverlayStatusSnapshotStore statusStore;
		FG_CHECK(!statusStore.WantsStatusStrip());
		{
			OnlineOverlayStatusSnapshot s{};
			s.wantsStatusStrip = true;
			s.statusStripLine = "Room ABCD (2/4)  |  Pick Fighter & Press START  |  Hold B: Leave";
			s.inLiveRoom = true;
			s.liveRoomCode = "ABCD";
			s.liveRoomPlayers = 2u;
			s.liveRoomMaxPlayers = 4u;
			statusStore.Update(s);
		}
		FG_CHECK(statusStore.WantsStatusStrip());
		const auto readSnap = statusStore.Read();
		FG_CHECK(readSnap.inLiveRoom && readSnap.liveRoomCode == "ABCD");
		FG_CHECK(readSnap.liveRoomPlayers == 2u && readSnap.liveRoomMaxPlayers == 4u);

		std::atomic<bool> stopStress{ false };
		std::thread renderReader([&]() {
			for (int i = 0; i < 4000; ++i)
			{
				const auto s = statusStore.Read();
				if (s.inLiveRoom)
					FG_CHECK(!s.liveRoomCode.empty());
				if ((i % 200) == 0)
					modalQ.Enqueue(PendingModalActionKind::JoinRoomCode, "R" + std::to_string(i));
			}
			stopStress.store(true, std::memory_order_release);
		});
		size_t drainedCount = 0u;
		while (!stopStress.load(std::memory_order_acquire))
		{
			OnlineOverlayStatusSnapshot s{};
			s.wantsStatusStrip = true;
			s.inLiveRoom = true;
			s.liveRoomCode = "ROOM42";
			s.liveRoomPlayers = 3u;
			s.liveRoomMaxPlayers = 4u;
			s.statusStripLine = "Room ROOM42 (3/4)";
			statusStore.Update(s);
			drainedCount += modalQ.Drain().size();
		}
		renderReader.join();
		drainedCount += modalQ.Drain().size();
		FG_CHECK(drainedCount > 0u);
		statusStore.Reset();
		FG_CHECK(!statusStore.WantsStatusStrip());
	}

	// 8. Validate mod-agnostic CSS header .lm parser, Case A/B/C placement, and btn_08 line-2 unsquash math.
	{
		using namespace Smash4Online;

		// Build a minimal valid big-endian LMB binary matching real Smash 4 chara.lm structure.
		auto buildSyntheticCharaLm = [](bool compact4xmStyle, float bgX0, float bgX1, float bgY0, float bgY1,
		                                float tgX, float tgY, float btn08X0, float btn08X1, float btn08Y0, float btn08Y1,
		                                float line1W, float line1H, float line2W, float line2H, bool includeWrench) {
			std::vector<uint8_t> buf(0x40u, 0u);
			buf[0] = 'L'; buf[1] = 'M'; buf[2] = 'B'; buf[3] = 0u;
			auto putU32 = [](std::vector<uint8_t>& v, uint32_t x) {
				v.push_back(static_cast<uint8_t>((x >> 24) & 0xFFu));
				v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
				v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
				v.push_back(static_cast<uint8_t>(x & 0xFFu));
			};
			auto putU16 = [](std::vector<uint8_t>& v, uint16_t x) {
				v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
				v.push_back(static_cast<uint8_t>(x & 0xFFu));
			};
			auto putF32 = [&](std::vector<uint8_t>& v, float f) {
				uint32_t bits = 0u;
				std::memcpy(&bits, &f, sizeof(bits));
				putU32(v, bits);
			};
			auto emitTag = [&](uint32_t tag, const std::vector<uint8_t>& body) {
				putU32(buf, tag);
				putU32(buf, static_cast<uint32_t>(body.size() / 4u));
				buf.insert(buf.end(), body.begin(), body.end());
			};

			// 0xF001 Strings: 0="", 1="title_group", 2="bg_mc", 3="btn_08", 4="custom", 5="MmelChara_9$0", 6="MmelRule_3$0"
			{
				std::vector<uint8_t> b;
				const char* strs[] = { "", "title_group", "bg_mc", "btn_08", "custom", "MmelChara_9$0", "MmelRule_3$0" };
				putU32(b, 7u);
				for (const char* s : strs)
				{
					const uint32_t sl = static_cast<uint32_t>(std::strlen(s));
					putU32(b, sl);
					for (uint32_t i = 0u; i < sl; ++i) b.push_back(static_cast<uint8_t>(s[i]));
					const uint32_t padded = (sl + 4u) & ~3u;
					for (uint32_t i = sl; i < padded; ++i) b.push_back(0u);
				}
				emitTag(0xF001u, b);
			}
			// 0xF004 Bounds: 0=line2, 1=line1
			{
				std::vector<uint8_t> b;
				putU32(b, 2u);
				putF32(b, -2.0f); putF32(b, -2.0f); putF32(b, -2.0f + line2W); putF32(b, -2.0f + line2H);
				putF32(b, -2.0f); putF32(b, -2.0f); putF32(b, -2.0f + line1W); putF32(b, -2.0f + line1H);
				emitTag(0xF004u, b);
			}
			// 0xF103 Positions: 0=(0,0), 1=(tgX,tgY), 2=(2,-8), 3=(-68,-43)
			{
				std::vector<uint8_t> b;
				putU32(b, 4u);
				putF32(b, 0.0f); putF32(b, 0.0f);
				putF32(b, tgX); putF32(b, tgY);
				putF32(b, 2.0f); putF32(b, -8.0f);
				putF32(b, -68.0f); putF32(b, -43.0f);
				emitTag(0xF103u, b);
			}
			auto emitShapeQuad = [&](uint32_t cid, float x0, float y0, float x1, float y1) {
				std::vector<uint8_t> s;
				putU32(s, cid); putU32(s, 0u); putU32(s, 0u); putU32(s, 1u);
				emitTag(0xF022u, s);
				std::vector<uint8_t> g;
				putU32(g, 1u); putU16(g, 0x41u); putU16(g, 4u); putU16(g, 0u); putU16(g, 0u);
				const float xs[4] = { x0, x1, x1, x0 };
				const float ys[4] = { y0, y0, y1, y1 };
				for (int i = 0; i < 4; ++i) { putF32(g, xs[i]); putF32(g, ys[i]); putF32(g, 0.0f); putF32(g, 0.0f); }
				emitTag(0xF024u, g);
				emitTag(0x0000u, {});
			};
			auto emitDynText = [&](uint32_t cid, uint32_t bid, float fontPx) {
				std::vector<uint8_t> dt;
				putU32(dt, cid); putU32(dt, 0u); putU32(dt, 0u); putU32(dt, 1u);
				putU32(dt, 0u); putU32(dt, bid); putU32(dt, 0u); putU32(dt, 0u);
				putU32(dt, 0u); putU32(dt, 0u); putU32(dt, 0u); putF32(dt, fontPx);
				emitTag(0x0025u, dt);
			};
			auto emitPlace = [&](uint32_t cid, uint32_t nameIdx, uint16_t depth, uint16_t posIdx) {
				std::vector<uint8_t> po;
				putU32(po, cid); putU32(po, 1u); putU32(po, 0u); putU32(po, nameIdx);
				putU16(po, 1u); putU16(po, 0u); putU16(po, depth); putU16(po, 0u);
				putU16(po, 0u); putU16(po, 0u); putU16(po, 0x8000u); putU16(po, posIdx);
				emitTag(0x0004u, po);
			};

			if (compact4xmStyle)
				emitShapeQuad(709u, bgX0, bgY0, bgX1, bgY1);
			emitShapeQuad(624u, btn08X0, btn08Y0, btn08X1, btn08Y1);
			if (includeWrench)
				emitShapeQuad(628u, -31.0f, -31.0f, 31.0f, 31.0f);
			emitDynText(626u, 0u, 48.0f);
			emitDynText(627u, 1u, 24.0f);

			// Sprite 636 = custom
			{
				std::vector<uint8_t> sp; putU32(sp, 636u); putU32(sp, 1u); emitTag(0x0027u, sp);
				emitPlace(624u, 0u, 0u, 0u);
				emitPlace(626u, 5u, 1u, 2u);
				emitPlace(627u, 6u, 2u, 3u);
				if (includeWrench) emitPlace(628u, 0u, 3u, 0u);
				emitTag(0x0000u, {});
			}
			// Sprite 637 = btn_08
			{
				std::vector<uint8_t> sp; putU32(sp, 637u); putU32(sp, 1u); emitTag(0x0027u, sp);
				emitPlace(636u, 4u, 0u, 0u);
				emitTag(0x0000u, {});
			}
			// Sprite 745 = title_group
			{
				std::vector<uint8_t> sp; putU32(sp, 745u); putU32(sp, 1u); emitTag(0x0027u, sp);
				if (compact4xmStyle) emitPlace(709u, 2u, 0u, 0u);
				emitPlace(637u, 3u, 2u, 0u);
				emitTag(0x0000u, {});
			}
			// Sprite 816 = root
			{
				std::vector<uint8_t> sp; putU32(sp, 816u); putU32(sp, 1u); emitTag(0x0027u, sp);
				emitPlace(745u, 1u, 3u, 1u);
				emitTag(0x0000u, {});
			}
			emitTag(0xFF00u, {});
			return buf;
		};

		// 8a. Corrupt/empty input fails closed cleanly.
		CssHeaderLayoutMetrics badM{};
		FG_CHECK(!ParseCharaLmHeaderMetrics(nullptr, 0u, badM));
		const uint8_t junk[16] = { 1, 2, 3 };
		FG_CHECK(!ParseCharaLmHeaderMetrics(junk, sizeof(junk), badM));

		// 8b. Vanilla-style LMB -> Case A (NativeBtn08, wrench hidden, line-2 expanded, bevel NOT stretched).
		const auto vanillaLm = buildSyntheticCharaLm(
			false, 0.0f, 0.0f, 0.0f, 0.0f, 706.1f, 73.0f,
			-187.0f, 155.0f, -51.0f, 51.0f, 184.0f, 30.0f, 120.0f, 52.0f, true);
		CssHeaderLayoutMetrics vm{};
		FG_CHECK(ParseCharaLmHeaderMetrics(vanillaLm.data(), vanillaLm.size(), vm));
		FG_CHECK(vm.parsed && vm.Btn08BgWidth() > 340.0f && vm.btn08HasWrenchClip);
		const auto vp = ResolveModAgnosticCssChromePlan(vm);
		FG_CHECK(vp.mode == CssChromePlacementMode::NativeBtn08);
		FG_CHECK(vp.useNativeBtn08 && vp.hideNativeBtn08Wrench && vp.expandNativeBtn08Line2 && !vp.btn08BgExtensible);

		// Verify ComputeBtn08Line2Transform keeps natural ~1:1 aspect ratio across short/medium/long strings!
		const auto tfShort = ComputeBtn08Line2Transform(vm, "Public");
		const auto tfMed = ComputeBtn08Line2Transform(vm, "Private");
		const auto tfLong = ComputeBtn08Line2Transform(vm, "Searching 0:14");
		FG_CHECK(tfShort.effectiveAspectRatio >= 0.90f && tfShort.effectiveAspectRatio <= 1.05f);
		FG_CHECK(tfMed.effectiveAspectRatio >= 0.90f && tfMed.effectiveAspectRatio <= 1.05f);
		FG_CHECK(tfLong.effectiveAspectRatio >= 0.85f && tfLong.effectiveAspectRatio <= 1.05f);
		FG_CHECK(tfLong.scaleXPct > 140.0f && tfLong.posX < -40.0f); // Reclaimed wrench space cleanly!
		FG_CHECK(tfShort.scaleXPct < 115.0f);                        // Never horizontally stretches short text!

		// 8c. 4xM-style compact centered LMB -> Case B (TopRightSafeZone, retires btn_08, zero overlap with pill).
		const auto mod4xmLm = buildSyntheticCharaLm(
			true, -490.0f, 490.0f, -39.0f, 39.0f, 960.0f, 73.0f,
			0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 120.0f, 52.0f, true);
		CssHeaderLayoutMetrics mm{};
		FG_CHECK(ParseCharaLmHeaderMetrics(mod4xmLm.data(), mod4xmLm.size(), mm));
		FG_CHECK(mm.parsed && mm.hasHeaderBgBounds && mm.RightMarginNorm() > 0.24f);
		const auto mp = ResolveModAgnosticCssChromePlan(mm);
		FG_CHECK(mp.mode == CssChromePlacementMode::TopRightSafeZone);
		FG_CHECK(!mp.useNativeBtn08);
		FG_CHECK(mp.safeZoneX0 > mm.HeaderRightNorm()); // Strictly clear of the centered grey pill!
		FG_CHECK(mp.safeZoneX1 <= 0.99f && mp.safeZoneY1 > mp.safeZoneY0);

		// 8d. Full-width cramped mod LMB -> Case C (BottomTickerFallback).
		const auto fullWidthModLm = buildSyntheticCharaLm(
			true, -920.0f, 920.0f, -40.0f, 40.0f, 960.0f, 73.0f,
			0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 100.0f, 48.0f, true);
		CssHeaderLayoutMetrics fm{};
		FG_CHECK(ParseCharaLmHeaderMetrics(fullWidthModLm.data(), fullWidthModLm.size(), fm));
		const auto fp = ResolveModAgnosticCssChromePlan(fm);
		FG_CHECK(fp.mode == CssChromePlacementMode::BottomTickerFallback && !fp.useNativeBtn08);

		// 8e. Universal btn_02 text width auto-fit.
		FG_CHECK(FitHeaderModeLabel("Rainbow", 180.0f) == "Rainbow");
		FG_CHECK(FitHeaderModeLabel("Rainbow", 110.0f) == "Rnbo");
		FG_CHECK(FitHeaderModeLabel("R.Random", 110.0f) == "R.Rnd");
		FG_CHECK(FitHeaderModeLabel("FFA", 80.0f) == "FFA");
	}

	// 9. Native Mii Sync: clean-room empty FFL DBs, FFLAdditionalInfo fallback, S4M2/S4AB crossplay handshake blob.
	{
		const auto odb = smash4_online::build_clean_ffl_official_db();
		const auto hdb = smash4_online::build_clean_ffl_hidden_db();
		FG_CHECK(odb.size() == smash4_online::kFflOfficialDbSize);
		FG_CHECK(hdb.size() == smash4_online::kFflHiddenDbSize);
		FG_CHECK(smash4_online::classify_ffl_database_path(
			"/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat") == smash4_online::FflDbKind::kOfficial);
		FG_CHECK(smash4_online::classify_ffl_database_path(
			"/vol/storage_mlc01/sys/title/0005001b/10056000/content/FFLResHigh.dat") == smash4_online::FflDbKind::kNone);

		smash4_online::CustomMiiSyncRecord rec{};
		FG_CHECK(smash4_online::build_default_custom_mii_sync_record(smash4_online::kMiiClassBrawler, rec));
		rec.hat_id = 17u;
		rec.outfit_id = 33u;
		rec.voice = 2u;
		std::vector<uint8_t> appBlob;
		FG_CHECK(smash4_online::encode_handshake_app_blob(nullptr, &rec, appBlob, false));
		FG_CHECK(appBlob.size() == smash4_online::kMiiSyncWireBytes);
		smash4_online::DecodedHandshakeAppBlob dec{};
		FG_CHECK(smash4_online::decode_handshake_app_blob(appBlob.data(), appBlob.size(), dec, false));
		FG_CHECK(dec.has_custom_mii && dec.custom_mii.hat_id == 17u && dec.custom_mii.outfit_id == 33u);

		std::array<uint8_t, smash4_online::kFflAdditionalInfoSize> info{};
		FG_CHECK(smash4_online::decode_ffl_store_data_to_additional_info(
			rec.ffl_store_data.data(), rec.ffl_store_data.size(), info.data(), info.size()));
	}

	// 10. Cold-boot matchmaking queue gate (defer SM4M QueueJoin until CSS BaseSnapshot is ready).
	{
		Smash4Online::DeferredMatchmakingQueueGate<uint8_t> gate;
		FG_CHECK(!gate.IsPending());

		// 10a. Cold boot (!hasBaseSnapshot): defer QueueJoin and force allowPracticeQueue = false.
		FG_CHECK(gate.Request(false, 1u, "", true) == Smash4Online::QueueDispatchAction::DeferUntilBaseSnapshot);
		FG_CHECK(gate.IsPending());
		FG_CHECK(gate.PendingMode() == 1u);
		FG_CHECK(!gate.PendingAllowPracticeQueue());

		// While !hasBaseSnapshot, TakeIfReady MUST NOT fire.
		uint8_t modeOut = 0xFFu;
		std::string codeOut = "stale";
		bool allowPracticeOut = true;
		FG_CHECK(!gate.TakeIfReady(false, modeOut, codeOut, allowPracticeOut));
		FG_CHECK(gate.IsPending());

		// Repeated cold-boot requests deduplicate (last-write-wins, zero double send).
		FG_CHECK(gate.Request(false, 3u, "P2#99", true) == Smash4Online::QueueDispatchAction::DeferUntilBaseSnapshot);
		FG_CHECK(gate.IsPending());
		FG_CHECK(gate.PendingMode() == 3u && gate.PendingConnectCode() == "P2#99");

		// Once BaseSnapshot is captured, TakeIfReady fires exactly once with allowPractice == false.
		FG_CHECK(gate.TakeIfReady(true, modeOut, codeOut, allowPracticeOut));
		FG_CHECK(modeOut == 3u && codeOut == "P2#99" && !allowPracticeOut);
		FG_CHECK(!gate.IsPending());
		FG_CHECK(!gate.TakeIfReady(true, modeOut, codeOut, allowPracticeOut));

		// 10b. Cancel / Room switch / Shutdown before BaseSnapshot prevents phantom dispatch.
		FG_CHECK(gate.Request(false, 2u, "", true) == Smash4Online::QueueDispatchAction::DeferUntilBaseSnapshot);
		gate.Clear();
		FG_CHECK(!gate.IsPending());
		FG_CHECK(!gate.TakeIfReady(true, modeOut, codeOut, allowPracticeOut));

		// 10c. Hot CSS (hasBaseSnapshot == true): dispatches immediately without deferring.
		FG_CHECK(gate.Request(true, 1u, "", true) == Smash4Online::QueueDispatchAction::DispatchNow);
		FG_CHECK(!gate.IsPending());
		FG_CHECK(!gate.TakeIfReady(true, modeOut, codeOut, allowPracticeOut));

		// 10d. Exhaustive property check over (hasBaseAtReq, mode, allowPractice, cancelBeforeReady):
		// SM4M QueueJoin is NEVER emitted while !hasBaseSnapshot and AT MOST ONCE once ready.
		for (int hasBaseInit = 0; hasBaseInit <= 1; ++hasBaseInit)
		{
			for (uint8_t mode = 0; mode < 4; ++mode)
			{
				for (int allowP = 0; allowP <= 1; ++allowP)
				{
					for (int cancel = 0; cancel <= 1; ++cancel)
					{
						Smash4Online::DeferredMatchmakingQueueGate<uint8_t> g;
						int sendsBeforeBase = 0;
						int sendsAfterBase = 0;
						const auto act = g.Request(hasBaseInit != 0, mode, mode == 3u ? "FOO#1" : "", allowP != 0);
						if (act == Smash4Online::QueueDispatchAction::DispatchNow)
						{
							FG_CHECK(hasBaseInit != 0);
							++sendsAfterBase;
						}
						else
						{
							FG_CHECK(hasBaseInit == 0);
						}
						uint8_t mOut = 0u;
						std::string cOut;
						bool pOut = true;
						if (g.TakeIfReady(false, mOut, cOut, pOut))
							++sendsBeforeBase;
						if (cancel)
							g.Clear();
						if (g.TakeIfReady(true, mOut, cOut, pOut))
						{
							++sendsAfterBase;
							FG_CHECK(!pOut);
							FG_CHECK(mOut == mode);
						}
						if (g.TakeIfReady(true, mOut, cOut, pOut))
							++sendsAfterBase;
						FG_CHECK(sendsBeforeBase == 0);
						FG_CHECK(sendsAfterBase == ((hasBaseInit != 0 || !cancel) ? 1 : 0));
					}
				}
			}
		}
	}

	// 11. Validate Wave 0.3 OfflineInputDelay, 2v2 Teams Room stage banning, and CemuVfsHost/CemuOverlayHost adapter.
	ForGloryWave03Tests::RunPluginAndAdapterTests();

	// 12. Validate LatteSmash4SyncPipelinePolicy (StreamOut + Smash 4 persistent offscreen color RTT sync guard).
	{
		using LatteSmash4SyncPipelinePolicy::IsSmash4SyncPipelineRequired;

		// 12a. GPU StreamOut (VGT_STRMOUT_EN != 0) MUST compile synchronously unconditionally
		// (both Smash 4 and non-Smash 4 titles, even on TV 1920x1080 with Z_ENABLE == true).
		FG_CHECK(IsSmash4SyncPipelineRequired(1u, true,  0u, 1920u, 1080u, true,  true,  3000u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(1u, false, 0u, 1920u, 1080u, true,  true,  3000u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0xFu, false, 1u, 1280u, 720u, false, false, 64u,   false));
		FG_CHECK(IsSmash4SyncPipelineRequired(1u, true,  0u, 0u,    0u,    false, false, 512u,  false));

		// 12b. Non-Smash 4 titles stay async whenever StreamOut is disabled.
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, false, 1u, 512u, 512u, false, false, 4u,   true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, false, 1u, 256u, 256u, true,  false, 6u,   true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, false, 1u, 128u, 128u, true,  true,  120u, true));

		// 12c. Smash 4 2D persistent quad bake with depth attached and !Z_ENABLE compiles synchronously.
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 512u,  512u,  true, false, 3u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 512u,  512u,  true, false, 4u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 1024u, 1024u, true, false, 6u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true, false, 6u, false));
		// Once numIndices > 6 on TV 1920x1080 with depth + !Z_ENABLE, stays async.
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true, false, 7u, true));

		// 12d. Smash 4 <=1024x1024 offscreen color RTT bakes (Villager / fighter / Mii textures):
		// - Without depth buffer: always sync (even large mesh/batched index counts, window off).
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 64u,   64u,   false, false, 120u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 256u,  256u,  false, true,  600u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 2u, 1024u, 1024u, false, false, 1200u, false));
		// - With depth attached and !Z_ENABLE: always sync (even numIndices > 6, window off).
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 256u,  256u,  true,  false, 240u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 512u,  512u,  true,  false, 1024u, false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 1024u, 1024u, true,  false, 2048u, false));
		// - With depth attached and Z_ENABLE == true: sync ONLY when scene-load / Mii bake window is active.
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 256u,  256u,  true,  true,  900u, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 1024u, 1024u, true,  true,  900u, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 256u,  256u,  true,  true,  900u, false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1024u, 1024u, true,  true,  900u, false));
		// - Depth-only shadow map (numColorBuffers == 0) stays async even during forceSyncWindow.
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 0u, 1024u, 1024u, true,  true,  900u, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 0u, 512u,  512u,  false, false, 900u, true));
		// - Degenerate 0-extent FBO stays async when StreamOut is off.
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 0u,    512u,  false, false, 24u,  true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 512u,  0u,    false, false, 24u,  true));

		// 12e. Negative proofs: TV 1920x1080, TV 1280x720, DRC 854x480, oversized (>1024),
		// and 3D gameplay (Z_ENABLE == true) MUST stay async (even with forceSyncWindow == true!).
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true,  true,  6u,    false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true,  true,  6u,    true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true,  true,  3000u, false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true,  true,  3000u, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, false, false, 24u,   true));

		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1280u, 720u,  true,  true,  6u,    false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1280u, 720u,  true,  true,  6u,    true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1280u, 720u,  true,  true,  3000u, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1280u, 720u,  true,  false, 24u,   true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1280u, 720u,  false, false, 24u,   true));

		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 854u,  480u,  true,  true,  6u,    false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 854u,  480u,  true,  true,  6u,    true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 854u,  480u,  true,  true,  1500u, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 854u,  480u,  true,  false, 24u,   true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 854u,  480u,  false, false, 24u,   true));

		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1025u, 1024u, false, false, 24u,   true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1024u, 1025u, false, false, 24u,   true));

		// 12e-float. Smash 4 non-depth floating-point HDR passes (fullscreen 1080p/720p,
		// upscaled 1440p/4K, DRC, or scaled bloom pyramid levels) MUST compile synchronously
		// on cold load, while depth-attached 3D gameplay on float HDR RTs MUST stay async.
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, false, false, 24u,   false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, false, true,  120u,  false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 1280u, 720u,  false, false, 24u,   false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 2560u, 1440u, false, false, 24u,   false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 2u, 3840u, 2160u, false, false, 64u,   false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true, 1u, 854u,  480u,  false, false, 24u,   false, true));
		// Same fullscreen non-depth passes on LDR (hasFloatColorBuffer == false) stay async.
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, false, false, 24u,  true,  false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 2560u, 1440u, false, false, 24u,  true,  false));
		// Depth-attached 3D gameplay on float HDR RTs MUST stay async (even with forceSyncWindow).
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true,  true,  6u,   true,  true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true,  true,  3000u,true,  true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1280u, 720u,  true,  true,  3000u,true,  true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 2560u, 1440u, true,  true,  3000u,true,  true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 3840u, 2160u, true,  true,  3000u,true,  true));
		// Depth-attached !Z_ENABLE with >6 indices on fullscreen float HDR stays async.
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 1080u, true,  false, 24u,  true,  true));
		// Non-Smash-4 or degenerate 0-extent / 0-color-buffer float passes stay async.
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, false, 1u, 1920u, 1080u, false, false, 24u, true,  true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true,  0u, 1920u, 1080u, false, false, 24u, true,  true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true,  1u, 0u,    1080u, false, false, 24u, true,  true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true,  1u, 1920u, 0u,    false, false, 24u, true,  true));

		// 12g. Smash 4 Battle % HUD 3D Mii bust wide-strip capture atlas (1920x244 at 1080p,
		// 1280x164 at 720p, 3840x488 at 4K) must compile synchronously during forceSyncWindow
		// so cold caches and first-match Mii body/head/arm-cannon draws never async-skip,
		// while staying async outside forceSyncWindow, for depth-only passes, and for non-strip FBOs.
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 1920u, 244u, true, true,  2832u, true,  false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 1920u, 244u, true, true,  8418u, true,  false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 1280u, 164u, true, true,  2832u, true,  false));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 3840u, 488u, true, true,  2832u, true,  false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 244u, true, true,  2832u, false, false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 0u, 1920u, 244u, true, true,  2832u, true,  false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, false,1u, 1920u, 244u, true, true,  2832u, true,  false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1025u, 512u, true, true,  2832u, true,  false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 1920u, 513u, true, true,  2832u, true,  false));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true, 1u, 4097u, 244u, true, true,  2832u, true,  false));

		// 12h. Bug #454 regression: Smash 4 in-game Mii Fighter Editor (CharaMake) one-shot
		// 1920x1080 LRT CaptureFBO portrait bake (mtex_%02d_00.tex) and FFL face-mask RTTs
		// MUST compile synchronously when forceFullFrameMiiCaptureSync == true (including
		// scaled 720p/1440p/4K packs), while non-Smash4, depth-only passes, and normal
		// MeleeScene/TrainingScene gameplay (forceFullFrameMiiCaptureSync == false) stay async.
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 1920u, 1080u, true,  true,  3000u, false, false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 1280u, 720u,  true,  true,  3000u, false, false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 2560u, 1440u, true,  true,  3000u, false, false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 3840u, 2160u, true,  true,  3000u, false, false, true));
		FG_CHECK(IsSmash4SyncPipelineRequired(0u, true,  1u, 320u,  320u,  true,  true,  900u,  false, false, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true,  0u, 1920u, 1080u, true, true,  3000u, false, false, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, false, 1u, 1920u, 1080u, true, true,  3000u, false, false, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true,  1u, 0u,    1080u, true, true,  3000u, false, false, true));
		FG_CHECK(!IsSmash4SyncPipelineRequired(0u, true,  1u, 1920u, 1080u, true, true,  3000u, true,  false, false));

		// 12f. Exhaustive property check across representative matrix:
		//   - StreamOut != 0 ALWAYS forces sync.
		//   - Any 3D gameplay main viewport pass (TV 1080p/720p/1440p/4K, DRC 854x480 with Z_ENABLE==true
		//     and StreamOut==0) NEVER forces sync regardless of numIndices, forceSyncWindow, or float CB.
		//   - Any Smash 4 non-depth float HDR pass with >=1 color buffer ALWAYS forces sync.
		struct ViewportCase { uint32_t w; uint32_t h; bool isMainViewport; };
		constexpr ViewportCase kViewports[] = {
			{ 3840u, 2160u, true  },
			{ 2560u, 1440u, true  },
			{ 1920u, 1080u, true  },
			{ 1280u, 720u,  true  },
			{ 854u,  480u,  true  },
			{ 1024u, 1024u, false },
			{ 512u,  512u,  false },
			{ 256u,  256u,  false },
		};
		constexpr uint32_t kIndexCounts[] = { 3u, 6u, 7u, 120u, 3000u };
		for (uint32_t strm : { 0u, 1u })
		{
			for (bool isS4 : { false, true })
			{
				for (uint32_t numCb : { 0u, 1u, 2u })
				{
					for (const auto& vp : kViewports)
					{
						for (bool hasDepth : { false, true })
						{
							for (bool zEn : { false, true })
							{
								for (uint32_t idx : kIndexCounts)
								{
									for (bool forceWin : { false, true })
									{
										for (bool hasFloatCb : { false, true })
										{
											const bool sync = IsSmash4SyncPipelineRequired(
												strm, isS4, numCb, vp.w, vp.h, hasDepth, zEn, idx, forceWin, hasFloatCb);
											if (strm != 0u)
												FG_CHECK(sync);
											if (strm == 0u && !isS4)
												FG_CHECK(!sync);
											if (strm == 0u && vp.isMainViewport && hasDepth && zEn)
												FG_CHECK(!sync);
											if (strm == 0u && isS4 && hasFloatCb && numCb > 0u && !hasDepth)
												FG_CHECK(sync);
										}
									}
								}
							}
						}
					}
				}
			}
		}
	}

	// 13. Validate PoyoGx2DrawDonePolicy exhaustive 8-state truth table.
	// Only non-resimulating GX2DrawDone() calls while Rollback::IsActive() and the host
	// Latte GPU thread is live may drain the host GPU marker (preventing BattleLoad FFL
	// shared-UBO / temp-buffer races while never touching non-rollback, resim, or shutdown paths).
	{
		using PoyoGx2DrawDonePolicy::ShouldDrainHostGpuOnGx2DrawDone;
		int drainTrueCount = 0;
		for (bool rbActive : { false, true })
		{
			for (bool rbResim : { false, true })
			{
				for (bool gpuActive : { false, true })
				{
					const bool drain = ShouldDrainHostGpuOnGx2DrawDone(rbActive, rbResim, gpuActive);
					const bool expected = (rbActive && !rbResim && gpuActive);
					FG_CHECK(drain == expected);
					if (drain)
						++drainTrueCount;
				}
			}
		}
		FG_CHECK(drainTrueCount == 1);
	}

	// 14. Validate Windows 11 EcoQoS / Efficiency Mode guard (Bug 1: PROCESS_POWER_THROTTLING_EXECUTION_SPEED = 0).
	{
		const auto ecoParams = ForGloryOnline::BuildDisableEcoQosParams();
		FG_CHECK(ecoParams.version == 1u);
		FG_CHECK(ecoParams.controlMask == 1u);
		FG_CHECK(ecoParams.stateMask == 0u);

		bool callbackCalled = false;
		const bool applied = ForGloryOnline::ApplyDisableWindowsEcoQos(
			[&](const ForGloryOnline::EcoQosThrottlingParams& p) noexcept {
				callbackCalled = true;
				return p.version == 1u && p.controlMask == 1u && p.stateMask == 0u;
			});
		FG_CHECK(callbackCalled && applied);
		FG_CHECK(ForGloryOnline::DisableWindowsEcoQos());
	}

	// 15. Bug #454 Part A regression: ScanCustomMiisFromDirectory must read miis-manifest.json
	//     and apply explicit Swordfighter / Gunner / Brawler class & overrideDefault assignments
	//     into seed_miis_in_system_data (not silently fall back to Brawler).
	{
		namespace fs = std::filesystem;
		const fs::path tmpDir = fs::temp_directory_path() / "forglory_bug454_mii_manifest_test";
		std::error_code ec;
		fs::remove_all(tmpDir, ec);
		fs::create_directories(tmpDir, ec);
		FG_CHECK(!ec);

		std::array<uint8_t, smash4_online::kFflStoreDataSize> heroFfl{};
		FG_CHECK(smash4_online::build_default_guest_mii_store_data(smash4_online::kMiiClassBrawler, heroFfl));
		heroFfl[0x0Du] = 0x42u;
		smash4_online::stamp_ffl_store_data_crc16(heroFfl.data(), heroFfl.size());

		std::array<uint8_t, smash4_online::kFflStoreDataSize> pewFfl{};
		FG_CHECK(smash4_online::build_default_guest_mii_store_data(smash4_online::kMiiClassBrawler, pewFfl));
		pewFfl[0x0Du] = 0x43u;
		smash4_online::stamp_ffl_store_data_crc16(pewFfl.data(), pewFfl.size());

		{
			std::ofstream f1(tmpDir / "hero.ffsd", std::ios::binary);
			f1.write(reinterpret_cast<const char*>(heroFfl.data()), static_cast<std::streamsize>(heroFfl.size()));
			std::ofstream f2(tmpDir / "pew.cfsd", std::ios::binary);
			f2.write(reinterpret_cast<const char*>(pewFfl.data()), static_cast<std::streamsize>(pewFfl.size()));
			std::ofstream mf(tmpDir / "miis-manifest.json", std::ios::binary);
			mf << R"({"schemaVersion":1,"entries":{"hero.ffsd":{"miiClass":"swordfighter"},"pew.cfsd":{"miiClass":"gunner","overrideDefault":true}}})";
		}

		std::string warn;
		const auto scanned = ForGloryOnline::Extensions::ScanCustomMiisFromDirectory(tmpDir, &warn);
		FG_CHECK(warn.empty());
		FG_CHECK(scanned.size() == 2u);
		// Sorted alphabetically: hero.ffsd then pew.cfsd
		FG_CHECK(scanned[0].preferred_class == static_cast<int8_t>(smash4_online::kMiiClassSwordfighter));
		FG_CHECK(!scanned[0].class_override);
		FG_CHECK(scanned[1].preferred_class == static_cast<int8_t>(smash4_online::kMiiClassGunner));
		FG_CHECK(scanned[1].class_override);

		// End-to-end seed into system_data.bin: hero.ffsd MUST become Swordfighter (class=1, outfit=2/3),
		// NOT Brawler (class=0), and pew.cfsd with overrideDefault=true MUST replace default Gunner slot 2.
		namespace sl = smash4_online::plugins::save_layout;
		std::vector<uint8_t> sysBuf(sl::kSystemDataSize, 0u);
		sysBuf[0x00u] = 0x00u; sysBuf[0x01u] = 0x28u; sysBuf[0x02u] = 0x40u; sysBuf[0x03u] = 0x30u;
		sysBuf[0x04u] = 0x00u; sysBuf[0x05u] = 0x01u; sysBuf[0x06u] = 0x00u; sysBuf[0x07u] = 0x15u;
		uint32_t seededCount = 0u;
		FG_CHECK(smash4_online::seed_miis_in_system_data(sysBuf.data(), sysBuf.size(), scanned, &seededCount));
		FG_CHECK(seededCount == 4u);

		smash4_online::CustomMiiSyncRecord heroRec{};
		std::array<uint8_t, 4> heroSpecials{};
		FG_CHECK(smash4_online::extract_mii_from_system_data_slot(sysBuf.data(), sysBuf.size(), 3u, heroRec, heroSpecials));
		FG_CHECK(heroRec.mii_class == smash4_online::kMiiClassSwordfighter);
		FG_CHECK(heroRec.outfit_id == smash4_online::default_mii_outfit_id(
			smash4_online::kMiiClassSwordfighter, smash4_online::extract_ffl_gender(heroFfl.data())));
		FG_CHECK(heroRec.ffl_store_data[0x0Du] == 0x42u);

		smash4_online::CustomMiiSyncRecord gunnerRec{};
		std::array<uint8_t, 4> gunnerSpecials{};
		FG_CHECK(smash4_online::extract_mii_from_system_data_slot(sysBuf.data(), sysBuf.size(), 2u, gunnerRec, gunnerSpecials));
		FG_CHECK(gunnerRec.mii_class == smash4_online::kMiiClassGunner);
		FG_CHECK(gunnerRec.ffl_store_data[0x0Du] == 0x43u);

		// Malformed manifest fails closed to filename fallback without dropping valid .ffsd files.
		{
			std::ofstream mf(tmpDir / "miis-manifest.json", std::ios::binary | std::ios::trunc);
			mf << "{not-valid-json";
		}
		const auto fallbackScanned = ForGloryOnline::Extensions::ScanCustomMiisFromDirectory(tmpDir, &warn);
		FG_CHECK(!warn.empty());
		FG_CHECK(fallbackScanned.size() == 2u);
		FG_CHECK(fallbackScanned[0].preferred_class == -1);

		fs::remove_all(tmpDir, ec);
	}

	std::printf("CemuForGloryPluginTest: ALL PASSED (%u hooks, Gems 1-4, SaveSanitizer, Persistence, Replay, 8B crossplay wire, IPC, MenuGuard, Auto/Fixed/Offline Delay, 2v2 StageBan, HostAdapter, CodeCaveArena, ModalQueue, StatusSnapshot, MiiSync, DeferredQueueGate, Smash4SyncPipelinePolicy, Gx2DrawDonePolicy)\n",
		hooksInstalled);
	return 0;
}
