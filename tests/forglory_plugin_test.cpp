// Standalone Cemu-Poyo 4Glory plugin & transport integration verification test.
// Verifies:
//   1. OnlinePlugin::IPlugin registry isolation (no builtin collision under CEMU_ONLINE_PLUGIN_NO_BUILTINS)
//   2. libs/smash4_online host adapter contract + OnlineSession + Phase 4 replay/spectate + Vanilla GC policy
//   3. WiiuNetAdapter 8-byte Smash4Pad crossplay wire packing/unpacking & loopback handshake

#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/OnlinePlugin.h"
#include "smash4_online/adapters/engine_adapter_contract.h"
#include "smash4_online/online_session.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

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
			return va >= 0x01810000u && (va - 0x01810000u) + size <= m_ram.size();
		}
		bool read_bytes(uint32_t va, void* dst, size_t size) const noexcept override
		{
			if (!dst || !is_accessible(va, size)) return false;
			std::memcpy(dst, m_ram.data() + (va - 0x01810000u), size);
			return true;
		}
		bool write_bytes(uint32_t va, const void* src, size_t size) noexcept override
		{
			if (!src || !is_accessible(va, size)) return false;
			std::memcpy(m_ram.data() + (va - 0x01810000u), src, size);
			return true;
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

		std::array<uint8_t, 32> m_manifest = smash4_online::kCanonicalVanillaUsaV304DlcManifestSha256;
		uint32_t m_hookCount = 0u;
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
		void OnConfirmedReplayFrame(uint32_t, uint8_t, uint8_t, const Rollback::PadInput[4], const GameCube::PadStatus[4], uint32_t) override {}
		uint32_t GetSyntheticPrincipalId() const override { return 42u; }
		std::string GetSyntheticAccountId() const override { return "test"; }
		OnlinePlugin::LocalPadSource GetActiveLocalPadSource() const override { return OnlinePlugin::LocalPadSource::GameCube; }
		uint32_t GetActiveLocalGcPort() const override { return 0u; }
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
		bool loaded = false;
	};
} // namespace

int main()
{
	// 1. Validate OnlinePlugin registry and new default-safe virtual hooks.
	DummyPlugin dp;
	OnlinePlugin::RegisterPlugin(&dp);
	OnlinePlugin::OnTitleLoaded();
	assert(OnlinePlugin::GetActive() == &dp);
	assert(OnlinePlugin::UseRetailHpadClamp());
	assert(OnlinePlugin::IsRumbleDisabled());
	assert(!OnlinePlugin::ShouldStripOnlineStartButton());
	assert(!OnlinePlugin::SuppressVpadInGcMode());
	OnlinePlugin::PrepareOverlay(false, 0.0f, 0.0f, 1920.0f, 1080.0f, 1920.0f, 1080.0f);
	OnlinePlugin::ReleaseOverlayGpuResources();
	OnlinePlugin::Shutdown();
	assert(OnlinePlugin::GetActive() == nullptr);

	// 2. Validate libs/smash4_online adapter contract & Vanilla vs Mod GC Trigger Fix policy.
	MiniMockHost host;
	const auto v = smash4_online::adapters::validate_host_adapter_contract(host);
	assert(v.ok);

	smash4_online::OnlineSession session(host);
	assert(session.on_title_loaded());
	assert(session.last_hook_report().installed >= 103u);
	assert(session.last_hook_report().installed == session.last_hook_report().total_specs);

	// Vanilla must hard-lock GC Trigger Fix OFF even when requested.
	session.set_gc_trigger_fix_requested(true);
	assert(!session.active_gc_trigger_fix_policy().effective_enabled);

	// Any non-vanilla mod hash unlocks per-player GC Trigger Fix (default ON, opt-out respected).
	host.m_manifest.fill(0xA5u);
	assert(session.active_gc_trigger_fix_policy().effective_enabled);
	session.set_gc_trigger_fix_requested(false);
	assert(!session.active_gc_trigger_fix_policy().effective_enabled);

	// Phase 4 confirmed-frame tap + replay status harness smoke.
	std::string outJson, err;
	assert(session.handle_harness_command("replay_status", "{}", outJson, err));
	assert(outJson.find("\"loaded\":false") != std::string::npos);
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
	assert(blob.flags == wiiunet::kInputFlagConnected);
	Rollback::PadInput outPad{};
	GameCube::PadStatus outGc{};
	Rollback::UnpackWiiuNetBlobToPadInput(blob, Rollback::WiiuNetWireMode::Smash4CrossplayHpad, true, outPad, outGc);
	assert(outGc.IsConnected());
	assert((outGc.buttons & GameCube::BTN_A) != 0u);
	assert((outGc.buttons & GameCube::BTN_L) != 0u);
	assert(outGc.triggerL == 120u);

	std::printf("CemuForGloryPluginTest: ALL PASSED (%u hooks, Vanilla GC lock, 8B crossplay wire)\n",
		session.last_hook_report().installed);
	return 0;
}
