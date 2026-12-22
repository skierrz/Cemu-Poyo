#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"

#include "Cafe/CafeSystem.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"

#include "smash4_online/host.h"
#include "smash4_online/plugins/mod_ruleset_plugin.h"
#include "smash4_online/plugins/ranked_sss_plugin.h"
#include "smash4_online/save_unlock_plugin.h"
#include "smash4_online/stage_strike_state.h"
#include "smash4_online/vfs_assets.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ForGloryOnline::Extensions
{
	namespace
	{
		constexpr uint32_t kExtScratchPoolBytes = 64u * 1024u; // 64 KiB via RPLLoader_AllocateCodeCaveMem
		constexpr size_t kMaxExtHooks = 32u;

		const char* LookupEnv4Glory(const char* suffix) noexcept
		{
			if (!suffix || !suffix[0])
				return nullptr;
			std::string k1 = std::string("FORGLORY_") + suffix;
			if (const char* v = std::getenv(k1.c_str()); v && v[0])
				return v;
			std::string k2 = std::string("SM4SHNET_") + suffix;
			if (const char* v = std::getenv(k2.c_str()); v && v[0])
				return v;
			return nullptr;
		}

		bool ParseHexSha256(std::string_view hex, std::array<uint8_t, 32>& out) noexcept
		{
			if (hex.size() != 64u)
				return false;
			auto nibble = [](char c) -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
				if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
				return -1;
			};
			for (size_t i = 0; i < 32u; ++i)
			{
				const int hi = nibble(hex[i * 2u]);
				const int lo = nibble(hex[i * 2u + 1u]);
				if (hi < 0 || lo < 0)
					return false;
				out[i] = static_cast<uint8_t>((hi << 4) | lo);
			}
			return true;
		}

		bool IsSharedStageSelectVa(uint32_t va) noexcept
		{
			using namespace smash4_online::plugins::sss_v304;
			return va == kVaSssOnCancel ||
			       va == kVaSssCheckBackOrRules ||
			       va == kVaSssCanSelectStage ||
			       va == kVaSssCommitStage ||
			       va == kVaSssV23Step;
		}

		struct ExtHookSlot
		{
			uint32_t va = 0u;
			smash4_online::GuestHookFn fn = nullptr;
			void* user = nullptr;
		};

		double ReadPoyoFprPs0(const smash4_online::GuestCallContext& ctx, uint32_t reg) noexcept
		{
			if (!ctx.opaque_engine || reg >= 32u)
				return 0.0;
			return PoyoBridge::ReadGuestFprPs0(*static_cast<const PoyoBridge::GuestHookContext*>(ctx.opaque_engine), reg);
		}

		void WritePoyoFprPs0(smash4_online::GuestCallContext& ctx, uint32_t reg, double val) noexcept
		{
			if (!ctx.opaque_engine || reg >= 32u)
				return;
			PoyoBridge::WriteGuestFprPs0(*static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine), reg, val);
		}

		smash4_online::GuestCallContext MakeGuestCallContext(uint32_t va, PoyoBridge::GuestHookContext& ctx) noexcept
		{
			smash4_online::GuestCallContext gctx{};
			gctx.hooked_pc = va;
			gctx.gpr = ctx.gpr;
			gctx.lr = ctx.lr;
			gctx.pc = ctx.pc;
			gctx.core_id = ctx.coreId;
			gctx.opaque_engine = &ctx;
			gctx.read_f_ps0 = &ReadPoyoFprPs0;
			gctx.write_f_ps0 = &WritePoyoFprPs0;
			return gctx;
		}

		PoyoBridge::GuestHookAction ExtHookTrampoline(PoyoBridge::GuestHookContext& ctx, void* user) noexcept
		{
			auto* slot = static_cast<ExtHookSlot*>(user);
			if (!slot || !slot->fn)
				return PoyoBridge::GuestHookAction::RunOriginal;
			smash4_online::GuestCallContext gctx = MakeGuestCallContext(slot->va, ctx);
			const smash4_online::HookAction act = slot->fn(gctx, slot->user);
			return (act == smash4_online::HookAction::kReturn)
				? PoyoBridge::GuestHookAction::Return
				: PoyoBridge::GuestHookAction::RunOriginal;
		}

		class ExtensionsHost final
			: public smash4_online::ISmash4Host
			, public smash4_online::IGuestMemHost
			, public smash4_online::IHookHost
			, public smash4_online::IVfsHost
			, public smash4_online::IOverlayHost
			, public smash4_online::INetHost
			, public smash4_online::IRollbackHost
		{
		public:
			void Configure(const std::filesystem::path& onlineDir,
			               const std::array<uint8_t, 32>& manifestSha256)
			{
				m_onlineDir = onlineDir;
				m_manifestSha256 = manifestSha256;
				m_nonVanillaMod = smash4_online::derive_non_vanilla_mod_active(manifestSha256);
			}

			bool AllocateScratch() noexcept
			{
				ReleaseScratch();
				MEMPTR<void> mem = RPLLoader_AllocateCodeCaveMem(256u, kExtScratchPoolBytes);
				const uint32_t base = mem.GetMPTR();
				if (base == 0u || !memory_isAddressRangeAccessible(base, kExtScratchPoolBytes))
				{
					if (base != 0u)
						RPLLoader_ReleaseCodeCaveMem(mem);
					return false;
				}
				uint8_t* ptr = memory_getPointerFromVirtualOffset(base);
				Rollback::EnsureWritable(ptr, kExtScratchPoolBytes);
				std::memset(ptr, 0, kExtScratchPoolBytes);
				m_scratchMem = mem;
				m_scratchArena.ConfigureRange(base, kExtScratchPoolBytes);
				cemuLog_log(LogType::Force, "[ForGlory:Ext] Allocated {} KiB dynamic scratch pool at 0x{:08x}..0x{:08x}",
					kExtScratchPoolBytes / 1024u, base, base + kExtScratchPoolBytes);
				return true;
			}

			void ReleaseScratch() noexcept
			{
				m_scratchArena.ClearRange();
				if (m_scratchMem.GetMPTR() != 0u)
				{
					RPLLoader_ReleaseCodeCaveMem(m_scratchMem);
					m_scratchMem = nullptr;
				}
			}

			void UnregisterAllHooks() noexcept
			{
				std::lock_guard lk(m_hookMtx);
				for (auto& e : m_hooks)
				{
					if (e.va != 0u)
					{
						PoyoBridge::UnregisterGuestHook(e.va);
						e = ExtHookSlot{};
					}
				}
			}

			// ---- ISmash4Host ----
			smash4_online::EngineKind engine_kind() const noexcept override { return smash4_online::EngineKind::kCemuPoyo; }
			const char* engine_name() const noexcept override { return "cemu-poyo"; }
			smash4_online::IGuestMemHost& mem() noexcept override { return *this; }
			smash4_online::IHookHost& hooks() noexcept override { return *this; }
			smash4_online::IVfsHost& vfs() noexcept override { return *this; }
			smash4_online::IOverlayHost& overlay() noexcept override { return *this; }
			smash4_online::INetHost& net() noexcept override { return *this; }
			smash4_online::IRollbackHost& rollback() noexcept override { return *this; }
			const char* get_env_4glory(const char* suffix) const noexcept override { return LookupEnv4Glory(suffix); }
			void log(smash4_online::LogLevel, std::string_view tag, std::string_view msg) const noexcept override
			{
				cemuLog_log(LogType::Force, "[ForGlory:{}] {}", tag, msg);
			}

			// ---- IGuestMemHost ----
			bool is_accessible(uint32_t va, size_t size) const noexcept override
			{
				return va != 0u && memory_isAddressRangeAccessible(va, static_cast<uint32_t>(size));
			}
			bool read_bytes(uint32_t va, void* dst, size_t size) const noexcept override
			{
				if (!dst || !is_accessible(va, size))
					return false;
				std::memcpy(dst, memory_getPointerFromVirtualOffset(va), size);
				return true;
			}
			bool write_bytes(uint32_t va, const void* src, size_t size) noexcept override
			{
				if (!src || !is_accessible(va, size))
					return false;
				uint8_t* ptr = memory_getPointerFromVirtualOffset(va);
				Rollback::EnsureWritable(ptr, size);
				std::memcpy(ptr, src, size);
				return true;
			}
			void mark_dirty(uint32_t va, size_t size) noexcept override
			{
				if (m_scratchArena.Contains(va, size))
					return;
				if (is_accessible(va, size))
					Rollback::EnsureWritable(memory_getPointerFromVirtualOffset(va), size);
			}
			uint32_t alloc_scratch(uint32_t size, uint32_t align) noexcept override
			{
				const uint32_t va = m_scratchArena.Alloc(size, align);
				if (va == 0u || !memory_isAddressRangeAccessible(va, size))
					return 0u;
				uint8_t* ptr = memory_getPointerFromVirtualOffset(va);
				Rollback::EnsureWritable(ptr, size);
				std::memset(ptr, 0, size);
				return va;
			}

			// ---- IHookHost ----
			bool verify_sig4(uint32_t va, const std::array<uint32_t, 4>& expected_be) const noexcept override
			{
				return PoyoBridge::VerifyGuestSig4(va, expected_be);
			}
			uint64_t title_id() const noexcept override { return CafeSystem::GetForegroundTitleId(); }
			uint32_t rpx_hash() const noexcept override { return CafeSystem::GetRPXHashUpdated(); }
			uint32_t module_crc32() const noexcept override { return smash4_online::kSmash4UsaV304ModuleCrc; }
			bool requires_guest_nex_bypass() const noexcept override { return false; }

			bool register_hook(uint32_t va, smash4_online::GuestHookFn fn, void* user, uint32_t flags) noexcept override
			{
				if (va == 0u || !fn)
					return false;
				// Shared StageSelectScene VAs are owned by Smash4StageSelect.cpp and delegated
				// via TryHandleRankedSssHook() so Bella's Room/Unranked SSS and RankedSssPlugin never collide!
				if (IsSharedStageSelectVa(va))
					return true;
				const bool isLeaf = ((flags & smash4_online::kHookFlagLeaf) != 0u);
				std::lock_guard lk(m_hookMtx);
				ExtHookSlot* slot = nullptr;
				for (auto& e : m_hooks)
				{
					if (e.va == va) { slot = &e; break; }
					if (e.va == 0u && !slot) slot = &e;
				}
				if (!slot)
					return false;
				slot->va = va;
				slot->fn = fn;
				slot->user = user;
				return PoyoBridge::RegisterGuestHook(va, &ExtHookTrampoline, slot, isLeaf);
			}

			void unregister_hook(uint32_t va) noexcept override
			{
				if (va == 0u || IsSharedStageSelectVa(va))
					return;
				PoyoBridge::UnregisterGuestHook(va);
				std::lock_guard lk(m_hookMtx);
				for (auto& e : m_hooks)
				{
					if (e.va == va)
					{
						e = ExtHookSlot{};
						break;
					}
				}
			}

			smash4_online::GuestCallResult call_guest(smash4_online::GuestCallContext& ctx,
			                                          uint32_t target_pc,
			                                          const smash4_online::GuestCallArgs& args) noexcept override
			{
				smash4_online::GuestCallResult out{};
				if (!ctx.opaque_engine || target_pc == 0u)
					return out;
				auto& poyoCtx = *static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine);
				const auto r = PoyoBridge::CallGuestFull(poyoCtx, target_pc,
					args.gpr.data(), args.gpr_count, args.fpr.data(), args.fpr_count);
				out.r3 = r.r3;
				out.r4 = r.r4;
				out.f1 = r.f1;
				return out;
			}

			void call_original(smash4_online::GuestCallContext& ctx) noexcept override
			{
				if (!ctx.opaque_engine)
					return;
				auto& poyoCtx = *static_cast<PoyoBridge::GuestHookContext*>(ctx.opaque_engine);
				PoyoBridge::CallOriginal(poyoCtx);
			}

			// ---- IVfsHost ----
			bool read_whole(std::string_view, std::vector<uint8_t>&, size_t) const override { return false; }
			bool read_slice(std::string_view, uint64_t, uint32_t, std::vector<uint8_t>&) const override { return false; }
			bool detile_gx2_surface(const smash4_online::Gx2DetileParams&, const uint8_t*, size_t, uint8_t*, size_t) const noexcept override { return false; }
			std::filesystem::path online_dir() const override { return m_onlineDir; }
			std::filesystem::path replay_dir() const override { return m_onlineDir / "replays"; }
			std::filesystem::path font_assets_dir() const override { return ActiveSettings::GetUserDataPath("4glory/fonts"); }

			// ---- IOverlayHost ----
			smash4_online::OverlayTextureId create_rgba_texture(uint32_t width, uint32_t height,
			                                                    const uint8_t* straight_rgba8) override
			{
				if (!g_renderer || !straight_rgba8 || width == 0u || height == 0u)
					return nullptr;
				const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
				std::vector<uint8> rgba(straight_rgba8, straight_rgba8 + bytes);
				return reinterpret_cast<smash4_online::OverlayTextureId>(
					g_renderer->GenerateTextureRGBA(rgba, Vector2i{ static_cast<int>(width), static_cast<int>(height) }));
			}
			void destroy_texture(smash4_online::OverlayTextureId tex) override
			{
				if (!tex || !g_renderer)
					return;
				g_renderer->DeleteTexture(reinterpret_cast<ImTextureID>(tex));
			}

			// ---- INetHost ----
			uint64_t monotonic_now_ms() const noexcept override
			{
				return static_cast<uint64_t>(
					std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
			}
			std::array<uint8_t, 32> active_manifest_sha256() const noexcept override { return m_manifestSha256; }
			bool is_non_vanilla_mod_active() const noexcept override { return m_nonVanillaMod; }
			bool configure_handover(const smash4_online::MatchHandoverPlan&, std::string*) override { return false; }
			bool connect_handover_pre_match(uint64_t) override { return false; }
			void disconnect_handover() override {}
			bool has_active_handover() const noexcept override { return false; }
			bool is_transport_connected() const noexcept override { return false; }
			bool is_peer_disconnected() const noexcept override { return false; }
			void poll_transport_only() override {}
			bool send_setup_action(uint8_t, uint8_t, std::span<const uint8_t>, uint32_t) override { return false; }
			size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>&) override { return 0u; }
			void post_json_https_async(smash4_online::HttpPostRequest,
			                           std::function<void(smash4_online::HttpPostResponse)> cb) override
			{
				if (cb)
				{
					smash4_online::HttpPostResponse resp{};
					resp.error = "unused";
					cb(resp);
				}
			}

			// ---- IRollbackHost ----
			bool capture_base_snapshot(int32_t) override { return false; }
			bool has_base_snapshot() const noexcept override { return Rollback::HasBaseSnapshot(); }
			void clear_base_snapshot() override {}
			bool restore_base_snapshot(int32_t&) override { return false; }
			bool engage_match_rollback(int32_t, const smash4_online::RollbackMatchConfig&) override { return false; }
			void disengage_match_rollback(bool, bool) override {}
			bool reset_for_next_match_in_set(uint32_t, uint64_t, bool) override { return false; }
			bool is_rollback_active() const noexcept override { return Rollback::IsSessionRunning(); }
			bool is_resimulating() const noexcept override { return Rollback::IsResimulating(); }
			int32_t current_sim_frame() const noexcept override { return static_cast<int32_t>(Rollback::GetSimFrame()); }
			int32_t confirmed_sim_frame() const noexcept override { return static_cast<int32_t>(Rollback::GetSimFrame()); }
			uint64_t boot_swap_count() const noexcept override { return Rollback::GetBootSwapCount(); }
			float peer_rtt_ms() const noexcept override { return 0.0f; }
			uint32_t recent_rollback_depth() const noexcept override { return 0u; }
			int effective_input_delay() const noexcept override { return Rollback::GetEffectiveInputDelay(); }
			void set_user_input_delay(int d) noexcept override { Rollback::SetUserInputDelay(d); }
			bool get_confirmed_buttons(int32_t, std::array<uint16_t, 8>&) const noexcept override { return false; }
			void record_confirmed_digest(int32_t, uint64_t, const wiiunet::smash4::CrossplayDigestV2&) noexcept override {}
			void rebase_deterministic_timebase(uint64_t) noexcept override {}
			void set_online_start_strip(bool) noexcept override {}
			uint16_t poll_local_hpad_buttons() const noexcept override { return 0u; }
			void set_popup_input_drain_active(bool) noexcept override {}
			smash4_online::LocalPadSource active_local_pad_source() const noexcept override { return smash4_online::LocalPadSource::kVpad; }
			uint32_t active_local_gc_port() const noexcept override { return 0u; }

		private:
			std::filesystem::path m_onlineDir;
			std::array<uint8_t, 32> m_manifestSha256{};
			bool m_nonVanillaMod = false;
			MEMPTR<void> m_scratchMem{ nullptr };
			GuestScratchArena m_scratchArena;
			std::mutex m_hookMtx;
			std::array<ExtHookSlot, kMaxExtHooks> m_hooks{};
		};

		struct PendingSaveRestore
		{
			uint8_t* ptr = nullptr;
			std::vector<std::pair<size_t, std::vector<uint8_t>>> spans;
		};

		struct ExtensionsState
		{
			ExtensionsHost host;
			smash4_online::vfs_assets::VfsAssetCache vfsCache;
			smash4_online::plugins::SaveUnlockPlugin saveUnlock;
			smash4_online::plugins::ModRulesetPlugin modRuleset;
			smash4_online::plugins::RankedSssPlugin rankedSss;

			std::atomic<bool> armed{ false };
			std::atomic<bool> pendingGpuRelease{ false };
			std::mutex rankedSssMtx;
			std::mutex saveRestoreMtx;
			std::unordered_map<const void*, PendingSaveRestore> pendingSaveRestores;
			smash4_online::OverlayViewport lastViewport{};
			std::mutex vpMtx;

			ExtensionsState()
				: vfsCache(host)
				, saveUnlock(host)
				, modRuleset(host)
				, rankedSss(host, &vfsCache)
			{
			}
		};

		ExtensionsState& State()
		{
			static ExtensionsState s_state;
			return s_state;
		}

		std::array<uint8_t, 32> ResolveActiveManifestSha256Impl() noexcept
		{
			return ResolveManifestSha256FromEnv();
		}
	} // namespace

	std::array<uint8_t, 32> ResolveActiveManifestSha256() noexcept
	{
		return ResolveActiveManifestSha256Impl();
	}

	void OnTitleLoaded(const std::filesystem::path& onlineDir)
	{
		Shutdown();
		auto& st = State();
		const auto manifest = ResolveActiveManifestSha256Impl();
		st.host.Configure(onlineDir, manifest);
		CoreBackend::SetActiveManifestSha256(manifest);

		if (!st.host.AllocateScratch())
		{
			cemuLog_log(LogType::Force, "[ForGlory:Ext] Dynamic scratch allocation failed - extensions disabled");
			return;
		}

		// Configure GC Trigger Fix hard-lock policy (OFF on Vanilla, auto-enabled on verified non-Vanilla mods).
		const auto gcPol = smash4_online::resolve_gc_trigger_fix_policy(manifest, std::nullopt, &st.host);
		Rollback::SetLocalGcTriggerFixPolicy(gcPol.effective_enabled, gcPol.threshold);

		// Wire SaveUnlockPlugin + ModRulesetPlugin (Option 2: 4xM 4-stock / 8-min + legal random stage mask).
		st.saveUnlock.refresh_from_env();
		st.modRuleset.set_before_sys_buf_write_callback([&st]() {
			(void)st.saveUnlock.capture_live_baseline_if_needed();
		});
		st.modRuleset.set_overlay_active_changed_callback([&st](bool active) {
			st.saveUnlock.set_mod_ruleset_overlay_active(active);
		});
		(void)st.modRuleset.install_hooks();
		const bool modRulesActive = st.modRuleset.resolve_from_host_context();
		st.saveUnlock.set_mod_ruleset_overlay_active(modRulesActive);

		// Install RankedSssPlugin (its 6 unique hooks install on PoyoBridge; the 5 shared VAs
		// delegate from Smash4StageSelect.cpp via TryHandleRankedSssHook when active).
		{
			std::lock_guard lk(st.rankedSssMtx);
			(void)st.rankedSss.install_hooks();
		}

		st.armed.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force,
			"[ForGlory:Ext] Armed SaveUnlockPlugin + ModRulesetPlugin(active={}) + RankedSssPlugin (gcTriggerFix={})",
			modRulesActive ? 1 : 0, gcPol.effective_enabled ? 1 : 0);
	}

	void Shutdown()
	{
		auto& st = State();
		// Clear armed BEFORE tearing down state so PrepareOverlay/RenderOverlay bail immediately.
		if (!st.armed.exchange(false, std::memory_order_acq_rel))
			return;
		{
			std::lock_guard lk(st.rankedSssMtx);
			st.rankedSss.clear_strike_set();
			st.rankedSss.uninstall_hooks();
		}
		// Never call g_renderer->DeleteTexture() off the Vulkan render thread:
		// defer GPU texture release to ReleaseOverlayGpuResources() on the render thread.
		st.pendingGpuRelease.store(true, std::memory_order_release);
		st.modRuleset.uninstall_hooks();
		st.host.UnregisterAllHooks();
		{
			std::lock_guard lk(st.saveRestoreMtx);
			st.pendingSaveRestores.clear();
		}
		st.host.ReleaseScratch();
	}

	bool IsArmed() noexcept
	{
		return State().armed.load(std::memory_order_acquire);
	}

	void OnSceneChange(std::string_view sceneName) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		st.saveUnlock.on_scene_change(sceneName);
		st.modRuleset.on_scene_change(sceneName);
	}

	smash4_online::Wave1QueueGatePolicy GetWave1QueueGatePolicy() noexcept
	{
		auto& st = State();
		return smash4_online::resolve_wave1_queue_gate_policy(
			CoreBackend::GetActiveManifestSha256(),
			st.armed.load(std::memory_order_acquire) ? &st.host : nullptr);
	}

	smash4_online::GcTriggerFixPolicy GetGcTriggerFixPolicy() noexcept
	{
		auto& st = State();
		return smash4_online::resolve_gc_trigger_fix_policy(
			CoreBackend::GetActiveManifestSha256(),
			std::nullopt,
			st.armed.load(std::memory_order_acquire) ? &st.host : nullptr);
	}

	bool IsModRulesetOverlayActive() noexcept
	{
		auto& st = State();
		return st.armed.load(std::memory_order_acquire) && st.modRuleset.is_overlay_active();
	}

	void GetDefaultOnlineRules(uint8_t& outStocks, uint8_t& outTimeMinutes,
	                           bool& outTeamAttack, bool& outPauseAllowed) noexcept
	{
		outStocks = 2u;
		outTimeMinutes = 6u;
		outTeamAttack = true;
		outPauseAllowed = false;
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		const auto cfg = st.modRuleset.config();
		if (!st.modRuleset.is_overlay_active() && cfg.mod_key == "vanilla")
			return;
		outStocks = std::clamp<uint8_t>(cfg.stocks, 1u, 99u);
		outTimeMinutes = std::clamp<uint8_t>(cfg.time_minutes, 0u, 99u);
		outTeamAttack = cfg.team_attack;
		outPauseAllowed = cfg.pause_allowed;
	}

	void GetDefaultOnlineHandicapPolicy(uint8_t& outHandicapMode, uint16_t& outMaxHandicapPct) noexcept
	{
		outHandicapMode = smash4_online::guest_layout::kHandicapModeOff;
		outMaxHandicapPct = 0u;
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		const auto cfg = st.modRuleset.config();
		if (!st.modRuleset.is_overlay_active() && cfg.mod_key == "vanilla")
			return;
		outHandicapMode = cfg.handicap_mode;
		outMaxHandicapPct = cfg.max_handicap_pct;
	}

	void SetModRulesetSuspendedForOnlineRoom(bool suspended) noexcept
	{
		auto& st = State();
		if (st.armed.load(std::memory_order_acquire))
			st.modRuleset.set_suspended_for_online_room(suspended);
	}

	void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len)
	{
		auto& st = State();
		if (st.armed.load(std::memory_order_acquire))
			st.saveUnlock.capture_disk_baseline_range(filePos, data, len);
	}

	void OnSaveDataWriteBegin(const void* token, uint64_t filePos, uint8_t* data, size_t len)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire) || !token || !data || len == 0u)
			return;
		using namespace smash4_online::plugins::save_layout;
		if (filePos >= kSystemDataSize)
			return;

		const uint64_t clampedLen = std::min<uint64_t>(len, kSystemDataSize - filePos);
		const uint64_t writeEnd = filePos + clampedLen;
		PendingSaveRestore restore{ data, {} };
		auto snapshotSpan = [&](uint32_t spanStart, uint32_t spanEnd) {
			const uint64_t lo = std::max<uint64_t>(filePos, spanStart);
			const uint64_t hi = std::min<uint64_t>(writeEnd, spanEnd);
			if (lo >= hi)
				return;
			const size_t dstOff = static_cast<size_t>(lo - filePos);
			const size_t n = static_cast<size_t>(hi - lo);
			restore.spans.emplace_back(dstOff, std::vector<uint8_t>(data + dstOff, data + dstOff + n));
		};
		for (const auto& span : kUnlockProtectedSpans)
			snapshotSpan(span.start, span.end);
		snapshotSpan(kModRulesetProtectedSpan.start, kOptionsNoticeFlagsOff + 4u);
		if (restore.spans.empty())
			return;

		if (st.saveUnlock.sanitize_disk_write_range(filePos, data, len))
		{
			std::lock_guard lk(st.saveRestoreMtx);
			st.pendingSaveRestores[token] = std::move(restore);
		}
	}

	void OnSaveDataWriteEnd(const void* token)
	{
		auto& st = State();
		PendingSaveRestore restore{};
		{
			std::lock_guard lk(st.saveRestoreMtx);
			const auto it = st.pendingSaveRestores.find(token);
			if (it == st.pendingSaveRestores.end())
				return;
			restore = std::move(it->second);
			st.pendingSaveRestores.erase(it);
		}
		for (const auto& [off, bytes] : restore.spans)
			std::memcpy(restore.ptr + off, bytes.data(), bytes.size());
	}

	bool IsRankedSssActive() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		return st.rankedSss.is_active();
	}

	void SetRankedSssEngaged(bool engaged) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(st.rankedSssMtx);
		st.rankedSss.set_online_engaged(engaged);
	}

	bool BeginRankedSssSet(uint64_t sessionSeed, uint8_t localSide,
	                       const std::string& p1Name, const std::string& p1Code, uint8_t p1Fighter, uint8_t p1Costume,
	                       const std::string& p2Name, const std::string& p2Code, uint8_t p2Fighter, uint8_t p2Costume)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		st.rankedSss.set_online_engaged(true);
		smash4_online::stage_strike::RankedSssPlayerCardInput p1{};
		p1.port_index = 0u;
		p1.display_name = !p1Name.empty() ? p1Name : p1Code;
		p1.fighter_id = p1Fighter;
		p1.costume_id = p1Costume;
		smash4_online::stage_strike::RankedSssPlayerCardInput p2{};
		p2.port_index = 1u;
		p2.display_name = !p2Name.empty() ? p2Name : p2Code;
		p2.fighter_id = p2Fighter;
		p2.costume_id = p2Costume;

		smash4_online::stage_strike::RankedOpponentVisibility vis =
			smash4_online::stage_strike::RankedOpponentVisibility::kFull;
		if (const char* visEnv = LookupEnv4Glory("RANKED_OPPONENT_VISIBILITY"); visEnv && visEnv[0])
			vis = smash4_online::stage_strike::parse_ranked_opponent_visibility(visEnv);
		st.rankedSss.set_player_card_inputs(p1, p2, vis);

		const auto cfg = st.modRuleset.is_overlay_active()
			? st.modRuleset.config().to_ranked_stage_ruleset_config()
			: smash4_online::stage_strike::RankedStageRulesetConfig::default_smash4_competitive();
		return st.rankedSss.begin_strike_set(cfg, sessionSeed, localSide, false);
	}

	void ClearRankedSssSet() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(st.rankedSssMtx);
		st.rankedSss.clear_strike_set();
	}

	void PrepareOverlay(float presentX, float presentY, float presentW, float presentH,
	                    float windowW, float windowH)
	{
		auto& st = State();
		if (st.pendingGpuRelease.exchange(false, std::memory_order_acq_rel))
		{
			std::lock_guard lk(st.rankedSssMtx);
			st.rankedSss.release_overlay_gpu_resources();
		}
		if (!st.armed.load(std::memory_order_acquire))
			return;
		smash4_online::OverlayViewport vp{};
		vp.present_x = presentX;
		vp.present_y = presentY;
		vp.present_w = (presentW > 1.0f) ? presentW : windowW;
		vp.present_h = (presentH > 1.0f) ? presentH : windowH;
		vp.window_w = windowW;
		vp.window_h = windowH;
		{
			std::lock_guard lk(st.vpMtx);
			st.lastViewport = vp;
		}
		std::lock_guard lk(st.rankedSssMtx);
		if (st.armed.load(std::memory_order_acquire) && st.rankedSss.is_active())
			st.rankedSss.prepare_overlay(vp);
	}

	void RenderOverlay(float windowW, float windowH)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		smash4_online::OverlayViewport vp{};
		{
			std::lock_guard lk(st.vpMtx);
			vp = st.lastViewport;
		}
		if (vp.window_w <= 1.0f || vp.window_h <= 1.0f)
		{
			vp.present_x = 0.0f;
			vp.present_y = 0.0f;
			vp.present_w = windowW;
			vp.present_h = windowH;
			vp.window_w = windowW;
			vp.window_h = windowH;
		}
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.armed.load(std::memory_order_acquire) || !st.rankedSss.is_active())
			return;
		st.rankedSss.render_overlay(vp, ImGui::GetBackgroundDrawList(), ImGui::GetForegroundDrawList());
	}

	void ReleaseOverlayGpuResources()
	{
		auto& st = State();
		const bool hadPending = st.pendingGpuRelease.exchange(false, std::memory_order_acq_rel);
		if (!hadPending && !st.armed.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(st.rankedSssMtx);
		st.rankedSss.release_overlay_gpu_resources();
	}

	bool TryHandleRankedSssHook(uint32_t va, PoyoBridge::GuestHookContext& ctx,
	                            PoyoBridge::GuestHookAction& outAction) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.armed.load(std::memory_order_acquire) || !st.rankedSss.is_active())
			return false;
		smash4_online::GuestCallContext gctx = MakeGuestCallContext(va, ctx);

		using namespace smash4_online::plugins::sss_v304;
		smash4_online::HookAction act = smash4_online::HookAction::kRunOriginal;
		if (va == kVaSssOnCancel)
			act = st.rankedSss.on_cancel(gctx);
		else if (va == kVaSssCheckBackOrRules)
			act = st.rankedSss.on_check_back_or_rules(gctx);
		else if (va == kVaSssCanSelectStage)
			act = st.rankedSss.on_can_select_stage(gctx);
		else if (va == kVaSssCommitStage)
			act = st.rankedSss.on_commit_stage(gctx);
		else if (va == kVaSssV23Step)
			act = st.rankedSss.on_v23_step(gctx);
		else
			return false;

		outAction = (act == smash4_online::HookAction::kReturn)
			? PoyoBridge::GuestHookAction::Return
			: PoyoBridge::GuestHookAction::RunOriginal;
		return true;
	}

	bool TryHandleRankedSssMsbt(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.armed.load(std::memory_order_acquire) || !st.rankedSss.is_active())
			return false;
		const uint32_t hookVa = ctx.pc ? *ctx.pc : 0u;
		smash4_online::GuestCallContext gctx = MakeGuestCallContext(hookVa, ctx);
		return st.rankedSss.handle_msbt_get_text_by_label(gctx);
	}
} // namespace ForGloryOnline::Extensions
