#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"

#include "Cafe/CafeSystem.h"
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/HW/Espresso/PoyoBridge.h"
#include "Cafe/HW/MMU/MMU.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/Online/ForGlory/ForGloryCoreBackend.h"
#include "Cafe/Online/ForGlory/ForGloryOnline.h"
#include "Cafe/Online/ForGlory/ForGlorySmash4HostAdapter.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Cafe/Online/ForGlory/WiiuNetAdapter.h"
#include "Cafe/Online/Smash4/Smash4AudioRollback.h"
#include "Cafe/Rollback/Rollback.h"
#include "Cafe/Rollback/RollbackInputPolicy.h"
#include "Cemu/Logging/CemuLogging.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"

#include "smash4_online/game_setup_session.h"
#include "smash4_online/host.h"
#include "smash4_online/mii_sync.h"
#include "smash4_online/mii_trophy_ffl.h"
#include "smash4_online/msbt_utf16.h"
#include "smash4_online/plugins/mod_ruleset_plugin.h"
#include "smash4_online/plugins/ranked_sss_plugin.h"
#include "smash4_online/plugins/sound_settings_plugin.h"
#include "smash4_online/save_unlock_plugin.h"
#include "smash4_online/stage_strike_state.h"
#include "smash4_online/vfs_assets.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ForGloryOnline::Extensions
{
	namespace
	{
		constexpr uint32_t kExtScratchPoolBytes = 64u * 1024u; // 64 KiB via RPLLoader_AllocateCodeCaveMem
		constexpr size_t kMaxExtHooks = 64u;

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
			return va == kVaSssV11Init ||
			       va == kVaSssV15Finalize ||
			       va == kVaSssOnCancel ||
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

		void SyncRankedSssHoveredStageFromPreview(uint16_t shownId, bool shownOmega) noexcept;

		PoyoBridge::GuestHookAction ExtHookTrampoline(PoyoBridge::GuestHookContext& ctx, void* user) noexcept
		{
			auto* slot = static_cast<ExtHookSlot*>(user);
			if (!slot || !slot->fn)
				return PoyoBridge::GuestHookAction::RunOriginal;
			if (slot->va == smash4_online::mii_trophy::kVaFflInitCharModelCpuStep ||
			    slot->va == smash4_online::mii_trophy::kVaFflInitCharModelGpuStep)
			{
				NotifyMiiOffscreenBakeActivity();
			}
			smash4_online::GuestCallContext gctx = MakeGuestCallContext(slot->va, ctx);
			const smash4_online::HookAction act = slot->fn(gctx, slot->user);
			// Eliminate 1-frame BLASTZONES lag: whenever StagePreviewController::ShowStage runs
			// (after on_preview_show_stage canonicalizes r5), synchronize RankedSssPlugin's
			// hovered stage/form and overlay epoch atomically on the exact same guest frame.
			if (slot->va == smash4_online::plugins::sss_v304::kVaStagePreviewShowStage && ctx.gpr)
			{
				uint16_t shownId = smash4_online::stage_strike::kInvalidStageId;
				bool shownOmega = false;
				if (ShouldSyncHoveredStageOnPreviewShowStage(
				        act, static_cast<uint16_t>(ctx.gpr[4] & 0xFFFFu), ctx.gpr[5], shownId, shownOmega))
				{
					SyncRankedSssHoveredStageFromPreview(shownId, shownOmega);
				}
			}
			return (act == smash4_online::HookAction::kReturn)
				? PoyoBridge::GuestHookAction::Return
				: PoyoBridge::GuestHookAction::RunOriginal;
		}

		class ExtensionsHost final
			: public smash4_online::ISmash4Host
			, public smash4_online::IGuestMemHost
			, public smash4_online::IHookHost
			, public smash4_online::INetHost
			, public smash4_online::IRollbackHost
		{
		public:
			ExtensionsHost()
			{
				m_vfsHost.BindCemuRuntimeDefaults();
				m_overlayHost.BindCemuRuntimeDefaults();
			}

			void Configure(const std::filesystem::path& onlineDir,
			               const std::array<uint8_t, 32>& manifestSha256)
			{
				m_onlineDir = onlineDir;
				m_manifestSha256 = manifestSha256;
				m_nonVanillaMod = smash4_online::derive_non_vanilla_mod_active(manifestSha256);
				m_vfsHost.BindCemuRuntimeDefaults();
				const std::filesystem::path replayDir = ForGloryOnline::Hygiene::ResolveReplayDirectory(
					onlineDir, {}, LookupEnv4Glory("REPLAY_DIR"));
				m_vfsHost.ConfigurePaths(onlineDir, replayDir);
				m_overlayHost.BindCemuRuntimeDefaults();
			}

			HostAdapter::CemuVfsHost& VfsHost() noexcept { return m_vfsHost; }
			HostAdapter::CemuOverlayHost& OverlayHost() noexcept { return m_overlayHost; }

			bool AllocateScratch() noexcept
			{
				ReleaseScratch();
				constexpr uint32_t kExtScratchPageAlign = 16384u; // 16 KiB host CoW page isolation
				const uint32_t allocBytes = (kExtScratchPoolBytes + kExtScratchPageAlign - 1u) & ~(kExtScratchPageAlign - 1u);
				MEMPTR<void> mem = RPLLoader_AllocateCodeCaveMem(kExtScratchPageAlign, allocBytes);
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
			smash4_online::IVfsHost& vfs() noexcept override { return m_vfsHost; }
			smash4_online::IOverlayHost& overlay() noexcept override { return m_overlayHost; }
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
			bool send_setup_action(uint8_t actionKind, uint8_t targetSlot,
			                       std::span<const uint8_t> payload, uint32_t matchIndex) override
			{
				return CoreBackend::SendSetupAction(actionKind, targetSlot, payload.data(), payload.size(), matchIndex);
			}
			size_t drain_setup_actions(std::vector<smash4_online::ReceivedSetupAction>& out) override
			{
				return CoreBackend::DrainSetupActions(out);
			}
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
			int effective_input_delay() const noexcept override
			{
				const auto netHud = Rollback::GetNetHudMetrics();
				if (netHud.connected && netHud.inputDelay >= 0)
					return netHud.inputDelay;
				return Rollback::GetEffectiveInputDelay();
			}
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
			HostAdapter::CemuVfsHost m_vfsHost;
			HostAdapter::CemuOverlayHost m_overlayHost;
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
			uint64_t snapshotEpoch = 0u;
			std::vector<std::pair<size_t, std::vector<uint8_t>>> spans;
		};

		// Clean-room read-only in-memory virtual file for empty valid-CRC16 FFL_ODB.dat / FFL_HDB.dat.
		// Never writes to host disk and never synthesizes copyrighted Nintendo FFLRes*.dat meshes/textures.
		class CleanFflMemVirtualFile final : public FSCVirtualFile
		{
		public:
			explicit CleanFflMemVirtualFile(std::vector<uint8_t> data)
				: m_data(std::move(data))
			{
			}

			sint32 fscGetType() override { return FSC_TYPE_FILE; }

			uint64 fscQueryValueU64(uint32 id) override
			{
				if (id == FSC_QUERY_SIZE)
					return m_data.size();
				if (id == FSC_QUERY_WRITEABLE)
					return 0u;
				return 0u;
			}

			uint32 fscReadData(void* buffer, uint32 size) override
			{
				if (!buffer || size == 0u || m_seek >= m_data.size())
					return 0u;
				const uint64 avail = m_data.size() - m_seek;
				const uint32 toCopy = static_cast<uint32>(std::min<uint64>(avail, size));
				std::memcpy(buffer, m_data.data() + m_seek, toCopy);
				m_seek += toCopy;
				return toCopy;
			}

			uint32 fscWriteData(void* buffer, uint32 size) override
			{
				if (!buffer || size == 0u || m_seek >= m_data.size())
					return 0u;
				const uint64 avail = m_data.size() - m_seek;
				const uint32 toCopy = static_cast<uint32>(std::min<uint64>(avail, size));
				std::memcpy(m_data.data() + m_seek, buffer, toCopy);
				m_seek += toCopy;
				return toCopy;
			}

			void fscSetSeek(uint64 seek) override
			{
				m_seek = std::min<uint64>(seek, m_data.size());
			}

			uint64 fscGetSeek() override { return m_seek; }

			void fscSetFileLength(uint64 /*endOffset*/) override {}

		private:
			std::vector<uint8_t> m_data;
			uint64 m_seek = 0u;
		};

		// Mounted at FSC_PRIORITY_PATCH on Mii Maker db/ directories ONLY for missing FFL_{ODB,ODB_OLD,HDB}.dat.
		// Always yields live to any real user Mii Maker DB present on host mlc01.
		class CleanFflDbFscDevice final : public fscDeviceC
		{
		public:
			CleanFflDbFscDevice()
				: m_odb(smash4_online::build_clean_ffl_official_db())
				, m_hdb(smash4_online::build_clean_ffl_hidden_db())
			{
			}

			FSCVirtualFile* fscDeviceOpenByPath(std::string_view path, FSC_ACCESS_FLAG accessFlags, void* ctx, sint32* fscStatus) override
			{
				if (!HAS_FLAG(accessFlags, FSC_ACCESS_FLAG::OPEN_FILE) ||
				    HAS_FLAG(accessFlags, FSC_ACCESS_FLAG::FILE_ALWAYS_CREATE))
				{
					*fscStatus = FSC_STATUS_FILE_NOT_FOUND;
					return nullptr;
				}
				while (!path.empty() && (path.front() == '/' || path.front() == '\\'))
					path.remove_prefix(1u);
				std::string lower;
				lower.reserve(path.size());
				for (char c : path)
				{
					if (c == '\\') c = '/';
					lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c);
				}

				const std::vector<uint8_t>* buf = nullptr;
				const char* canonicalName = nullptr;
				if (lower == "ffl_odb.dat")
				{
					buf = &m_odb;
					canonicalName = "FFL_ODB.dat";
				}
				else if (lower == "ffl_odb_old.dat")
				{
					buf = &m_odb;
					canonicalName = "FFL_ODB_OLD.dat";
				}
				else if (lower == "ffl_hdb.dat")
				{
					buf = &m_hdb;
					canonicalName = "FFL_HDB.dat";
				}
				else
				{
					*fscStatus = FSC_STATUS_FILE_NOT_FOUND;
					return nullptr;
				}

				if (ctx)
				{
					const auto* hostDbDir = static_cast<const std::filesystem::path*>(ctx);
					std::error_code ec;
					if (std::filesystem::is_regular_file(*hostDbDir / canonicalName, ec))
					{
						// Real user Mii Maker DB exists on disk; fall through to FSC_PRIORITY_BASE (HostFS).
						*fscStatus = FSC_STATUS_FILE_NOT_FOUND;
						return nullptr;
					}
				}

				*fscStatus = FSC_STATUS_OK;
				return new CleanFflMemVirtualFile(*buf);
			}

			bool fscDeviceCreateDir(std::string_view, void*, sint32* fscStatus) override
			{
				*fscStatus = FSC_STATUS_FILE_NOT_FOUND;
				return false;
			}
			bool fscDeviceRemoveFileOrDir(std::string_view, void*, sint32* fscStatus) override
			{
				*fscStatus = FSC_STATUS_FILE_NOT_FOUND;
				return false;
			}
			bool fscDeviceRename(std::string_view, std::string_view, void*, sint32* fscStatus) override
			{
				*fscStatus = FSC_STATUS_FILE_NOT_FOUND;
				return false;
			}

		private:
			std::vector<uint8_t> m_odb;
			std::vector<uint8_t> m_hdb;
		};

		// Verified USA v304 one-shot Battle % HUD 3D Mii bust capture entry point (called from 0x029C76CC).
		inline constexpr uint32_t kVaMiiHudBust = 0x029C7188u;
		inline constexpr std::array<uint32_t, 4> kSigMiiHudBust = {
			0x9421FEF0u, 0xBF2100C4u, 0x7C0802A6u, 0xDBE10100u
		};

		// Observe-only hook (always kRunOriginal) for one-shot Mii offscreen GPU bakes
		// (MiiHudBust 0x029C7188, and FFLInitCharModel{CPU,GPU}Step when MiiTrophyFFL is not armed)
		// so Vulkan compiles <=1024x1024 Mii color RTT pipelines synchronously without dropping draws.
		smash4_online::HookAction HookObserveMiiBakeActivity(smash4_online::GuestCallContext&, void*) noexcept
		{
			NotifyMiiOffscreenBakeActivity();
			return smash4_online::HookAction::kRunOriginal;
		}

		struct ExtensionsState
		{
			ExtensionsHost host;
			smash4_online::vfs_assets::VfsAssetCache vfsCache;
			smash4_online::plugins::SaveUnlockPlugin saveUnlock;
			smash4_online::plugins::ModRulesetPlugin modRuleset;
			smash4_online::plugins::RankedSssPlugin rankedSss;
			smash4_online::plugins::SoundSettingsPlugin soundSettings;
			smash4_online::mii_trophy::MiiTrophyFflFallback miiTrophyFallback;
			CleanFflDbFscDevice cleanFflDbDevice;
			std::array<std::filesystem::path, 3> fflDbHostDirs{};
			std::vector<std::string> mountedFflDbPaths;

			std::atomic<bool> armed{ false };
			std::atomic<bool> pendingGpuRelease{ false };
			std::atomic<bool> hasNativeFflRes{ false };
			std::atomic<uint64_t> miiOffscreenBakeUntilMs{ 0u };
			std::atomic<bool> guestTriggerPatchDetected{ false };
			std::atomic<bool> gcTriggerStockEmulationRequested{ false };
			std::atomic<uint8_t> gcTriggerRuntimeMode{ static_cast<uint8_t>(ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode::Off) };
			std::atomic<bool> roomSuspendedModRuleset{ false };
			std::atomic<uint32_t> pendingSaveRestoreCount{ 0u };
			std::mutex rankedSssMtx;
			std::mutex rankedSssOverlayMtx;
			RankedSssStageDecidedFn stageDecidedCb = nullptr;
			RankedSssLocalActionFn localActionCb = nullptr;
			uint32_t sssMsbtScratchVa = 0u;
			bool roomOmegaToggled = false;
			uint64_t sssReportedStruckMask = 0ull;
			uint64_t sssReportedBannedMask = 0ull;
			bool sssReportedStageLocked = false;
			uint32_t sssLastSyncedPreviewScene = 0u;
			uint16_t sssLastSyncedPreviewStage = smash4_online::stage_strike::kInvalidStageId;
			bool sssLastSyncedPreviewOmega = false;
			Teams2v2StageStrikePlan teams2v2Plan{};
			uint8_t teams2v2LocalSlot = 0u;
			uint16_t teams2v2SyncSeq = 0u;
			uint16_t teams2v2LastRxSeq = 0u;
			std::array<smash4_online::stage_strike::RankedSssPlayerCardInput, 4> teams2v2Players{};

			// Offline Input Delay state ("Match Online Delay", 0..6f, guest-frame-stepped, match-gated).
			std::atomic<int> effectiveOfflineDelayFrames{ 0 };
			std::atomic<bool> offlineDelayOnlineSuppressed{ false };
			std::atomic<bool> offlineDelayMatchActive{ false };
			std::atomic<uint64_t> offlineDelayGuestFrame{ 0u };
			std::mutex offlineDelayMtx;
			OfflineDelayPolicyConfig offlineDelayPolicy{};
			DelayPolicyConfig cachedOnlineDelayPolicy{};
			std::optional<int> cachedLastOnlineDelay{};
			OfflineInputDelayControllerBank offlineDelayBank{};

			std::mutex recentRbMtx;
			RollingRollbackWindow60f recentRbWindow{};
			std::atomic<int> recentRbDepth{ 0 };

			std::mutex saveRestoreMtx;
			std::unordered_map<const void*, PendingSaveRestore> pendingSaveRestores;
			std::unordered_set<const void*> pendingProfileWriteTokens;
			std::atomic<uint32_t> pendingProfileWriteCount{ 0u };
			std::atomic<SaveDataProfilesWrittenFn> profilesWrittenCb{ nullptr };
			smash4_online::OverlayViewport lastViewport{};
			std::mutex vpMtx;

			// Background VfsAssetCache pre-warm worker so Game 1 Ranked SSS never stalls
			// the Vulkan render thread or PPC guest MSBT hooks on cold BRF/RF06/chrome/LVD I/O.
			std::mutex vfsPrewarmMtx;
			std::condition_variable vfsPrewarmCv;
			std::thread vfsPrewarmThread;
			std::atomic<bool> vfsPrewarmStop{ false };
			bool vfsPrewarmCommonQueued = false;
			bool vfsPrewarmRunCommon = false;
			std::vector<std::pair<uint16_t, bool>> vfsPrewarmStages;
			std::vector<smash4_online::vfs_assets::VfsAssetCache::PrewarmFighterReq> vfsPrewarmFighters;

			ExtensionsState()
				: vfsCache(host.VfsHost())
				, saveUnlock(host)
				, modRuleset(host)
				, rankedSss(host, &vfsCache)
				, soundSettings(host)
				, miiTrophyFallback(host)
			{
			}

			~ExtensionsState()
			{
				vfsPrewarmStop.store(true, std::memory_order_release);
				vfsPrewarmCv.notify_all();
				if (vfsPrewarmThread.joinable())
					vfsPrewarmThread.join();
			}
		};

		ExtensionsState& State()
		{
			static ExtensionsState s_state;
			return s_state;
		}

		void StopAndJoinVfsPrewarmWorker(ExtensionsState& st) noexcept
		{
			st.vfsPrewarmStop.store(true, std::memory_order_release);
			{
				std::lock_guard lk(st.vfsPrewarmMtx);
				st.vfsPrewarmRunCommon = false;
				st.vfsPrewarmCommonQueued = false;
				st.vfsPrewarmStages.clear();
				st.vfsPrewarmFighters.clear();
			}
			st.vfsPrewarmCv.notify_all();
			if (st.vfsPrewarmThread.joinable())
				st.vfsPrewarmThread.join();
		}

		void EnsureVfsPrewarmWorkerLocked(ExtensionsState& st)
		{
			if (st.vfsPrewarmThread.joinable() || st.vfsPrewarmStop.load(std::memory_order_acquire))
				return;
			st.vfsPrewarmThread = std::thread([&st]() {
				for (;;)
				{
					bool doCommon = false;
					std::vector<std::pair<uint16_t, bool>> stages;
					std::vector<smash4_online::vfs_assets::VfsAssetCache::PrewarmFighterReq> fighters;
					{
						std::unique_lock lk(st.vfsPrewarmMtx);
						st.vfsPrewarmCv.wait(lk, [&st]() {
							return st.vfsPrewarmStop.load(std::memory_order_acquire) ||
							       st.vfsPrewarmRunCommon ||
							       !st.vfsPrewarmStages.empty() ||
							       !st.vfsPrewarmFighters.empty();
						});
						if (st.vfsPrewarmStop.load(std::memory_order_acquire))
							break;
						doCommon = st.vfsPrewarmRunCommon;
						st.vfsPrewarmRunCommon = false;
						stages.swap(st.vfsPrewarmStages);
						fighters.swap(st.vfsPrewarmFighters);
					}
					try
					{
						if (doCommon)
							st.vfsCache.prewarm_common_assets(&st.vfsPrewarmStop);
						if (!fighters.empty() && !st.vfsPrewarmStop.load(std::memory_order_acquire))
							st.vfsCache.prewarm_fighter_assets(fighters, &st.vfsPrewarmStop);
						if (!stages.empty() && !st.vfsPrewarmStop.load(std::memory_order_acquire))
							st.vfsCache.prewarm_stage_blastzones(stages, &st.vfsPrewarmStop);
					}
					catch (...)
					{
					}
				}
			});
		}

		void QueueVfsCommonPrewarm(ExtensionsState& st) noexcept
		{
			if (!st.armed.load(std::memory_order_acquire))
				return;
			try
			{
				std::lock_guard lk(st.vfsPrewarmMtx);
				if (st.vfsPrewarmCommonQueued || st.vfsPrewarmStop.load(std::memory_order_acquire))
					return;
				st.vfsPrewarmCommonQueued = true;
				st.vfsPrewarmRunCommon = true;
				EnsureVfsPrewarmWorkerLocked(st);
			}
			catch (...)
			{
				return;
			}
			st.vfsPrewarmCv.notify_one();
		}

		void QueueVfsRankedSssPrewarm(
			ExtensionsState& st,
			const smash4_online::stage_strike::RankedStageRulesetConfig* cfg,
			std::vector<smash4_online::vfs_assets::VfsAssetCache::PrewarmFighterReq> fighters) noexcept
		{
			if (!st.armed.load(std::memory_order_acquire))
				return;
			std::vector<std::pair<uint16_t, bool>> stages;
			if (cfg != nullptr)
			{
				stages.reserve(cfg->stages.size());
				for (const auto& s : cfg->stages)
				{
					const uint16_t uid = s.resolved_ui_stage_id();
					if (uid != smash4_online::stage_strike::kInvalidStageId)
						stages.emplace_back(uid, s.is_omega);
				}
			}
			if (stages.empty() && fighters.empty())
				return;
			try
			{
				std::lock_guard lk(st.vfsPrewarmMtx);
				if (st.vfsPrewarmStop.load(std::memory_order_acquire))
					return;
				if (!st.vfsPrewarmCommonQueued)
				{
					st.vfsPrewarmCommonQueued = true;
					st.vfsPrewarmRunCommon = true;
				}
				st.vfsPrewarmStages.insert(st.vfsPrewarmStages.end(), stages.begin(), stages.end());
				st.vfsPrewarmFighters.insert(st.vfsPrewarmFighters.end(), fighters.begin(), fighters.end());
				EnsureVfsPrewarmWorkerLocked(st);
			}
			catch (...)
			{
				return;
			}
			st.vfsPrewarmCv.notify_one();
		}

		void SyncRankedSssHoveredStageFromPreview(uint16_t shownId, bool shownOmega) noexcept
		{
			auto& st = State();
			if (st.armed.load(std::memory_order_acquire) && st.rankedSss.is_active())
				st.rankedSss.set_hovered_stage_id(shownId, shownOmega);
		}

		void RecomputeEffectiveOfflineDelayLocked(ExtensionsState& st) noexcept
		{
			OfflineDelayRuntimeState rt{};
			rt.rollbackActive = Rollback::IsSessionRunning();
			rt.replayPlayback = Rollback::IsReplayPlaybackActive();
			rt.inOnlineMenuOrRoom = st.offlineDelayOnlineSuppressed.load(std::memory_order_acquire);
			rt.inOfflineMatch = st.offlineDelayMatchActive.load(std::memory_order_acquire);
			const int frames = ComputeEffectiveOfflineDelayFrames(
				st.offlineDelayPolicy, st.cachedOnlineDelayPolicy, st.cachedLastOnlineDelay, rt);
			const int prev = st.effectiveOfflineDelayFrames.exchange(frames, std::memory_order_release);
			if (frames == 0 && prev != 0)
				st.offlineDelayBank.ResetAll();
		}

		void OnCoreBackendOfflineDelayChanged(const OfflineDelayPolicyConfig& offlinePol,
		                                      const DelayPolicyConfig& onlinePol,
		                                      std::optional<int> lastOnline) noexcept
		{
			auto& st = State();
			std::lock_guard lk(st.offlineDelayMtx);
			st.offlineDelayPolicy = offlinePol;
			st.cachedOnlineDelayPolicy = onlinePol;
			st.cachedLastOnlineDelay = lastOnline;
			RecomputeEffectiveOfflineDelayLocked(st);
		}

		bool BroadcastTeams2v2SyncLocked(ExtensionsState& st,
		                                 uint8_t actorSlot,
		                                 uint8_t actorSide,
		                                 uint16_t stageId,
		                                 bool isBan,
		                                 bool isPick,
		                                 bool isOmega,
		                                 bool isDecision,
		                                 uint8_t gameNum,
		                                 uint8_t stepIdx) noexcept
		{
			if (!st.teams2v2Plan.valid)
				return false;
			Teams2v2StageSyncPacket pkt{};
			pkt.version = 1u;
			pkt.flags = kTeams2v2SyncFlagIs2v2;
			if (isOmega)
				pkt.flags |= kTeams2v2SyncFlagIsOmega;
			if (isPick)
				pkt.flags |= kTeams2v2SyncFlagIsPick;
			if (isBan)
				pkt.flags |= kTeams2v2SyncFlagIsBan;
			if (isDecision)
				pkt.flags |= kTeams2v2SyncFlagIsDecision;
			pkt.gameNumber = gameNum;
			pkt.stepIndex = stepIdx;
			pkt.actorSlot = actorSlot;
			pkt.actorSide = actorSide;
			pkt.stageId = stageId;
			pkt.captainSlots = st.teams2v2Plan.captainSlot;
			pkt.teamMasks = {
				st.teams2v2Plan.TeamMaskForSide(0u),
				st.teams2v2Plan.TeamMaskForSide(1u),
			};
			pkt.actionSequence = ++st.teams2v2SyncSeq;
			std::array<uint8_t, kTeams2v2StageSyncPacketBytes> wire{};
			if (!EncodeTeams2v2StageSyncPacket(pkt, wire))
				return false;
			const uint8_t kind = isPick
				? static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStagePick)
				: (isBan
					? static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStageBan)
					: static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStageStrike));
			return CoreBackend::SendSetupAction(kind, 0xFFu, wire.data(), wire.size(), gameNum);
		}

		std::array<uint8_t, 32> ResolveActiveManifestSha256Impl() noexcept
		{
			if (LaunchSettings::IsTrainingModpackLaunch())
				return {};
			return ResolveManifestSha256FromEnv();
		}

		bool IsEnvFlagTruthy(const char* v) noexcept
		{
			return v && (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y');
		}

		std::string AsciiLower(std::string s)
		{
			for (char& ch : s)
			{
				if (ch >= 'A' && ch <= 'Z')
					ch = static_cast<char>(ch - 'A' + 'a');
			}
			return s;
		}

		std::vector<smash4_online::ImportedMiiFile> ScanCustomMiisFromDirs(
			const std::filesystem::path& onlineDir,
			std::filesystem::path& outSourceDir)
		{
			outSourceDir.clear();
			std::vector<std::filesystem::path> candidateDirs;
			if (const char* envDir = LookupEnv4Glory("MII_DIR"); envDir && envDir[0])
				candidateDirs.emplace_back(envDir);
			if (const char* envDir = LookupEnv4Glory("MIIS_DIR"); envDir && envDir[0])
				candidateDirs.emplace_back(envDir);
			if (const char* envDir = std::getenv("SMASH_MIIS_DIR"); envDir && envDir[0])
				candidateDirs.emplace_back(envDir);
			if (!onlineDir.empty())
				candidateDirs.push_back(onlineDir / "miis");
#if defined(_WIN32)
			if (const char* localApp = std::getenv("LOCALAPPDATA"); localApp && localApp[0])
			{
				candidateDirs.push_back(std::filesystem::path(localApp) / "4Glory" / "miis");
				candidateDirs.push_back(std::filesystem::path(localApp) / "Sm4shNet" / "miis");
			}
#else
			if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0])
			{
				candidateDirs.push_back(std::filesystem::path(xdg) / "4glory" / "miis");
				candidateDirs.push_back(std::filesystem::path(xdg) / "sm4shnet" / "miis");
			}
			else if (const char* home = std::getenv("HOME"); home && home[0])
			{
				candidateDirs.push_back(std::filesystem::path(home) / ".local" / "share" / "4glory" / "miis");
				candidateDirs.push_back(std::filesystem::path(home) / ".local" / "share" / "sm4shnet" / "miis");
			}
#endif

			std::vector<smash4_online::ImportedMiiFile> out;
			for (const auto& dir : candidateDirs)
			{
				std::error_code ec;
				if (dir.empty() || !std::filesystem::is_directory(dir, ec) || ec)
					continue;
				struct Entry
				{
					std::string sortKey;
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
					const std::string extLower = AsciiLower(p.extension().string());
					if (extLower != ".ffsd" && extLower != ".cfsd")
						continue;
					const auto fsz = std::filesystem::file_size(p, sec);
					if (sec || fsz != smash4_online::kFflStoreDataSize)
						continue;
					files.push_back(Entry{
						AsciiLower(p.filename().string()),
						AsciiLower(p.stem().string()),
						p,
					});
				}
				if (files.empty())
					continue;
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
					smash4_online::classify_mii_filename(
						f.stemLower, item.preferred_class, item.class_override, item.account_only);
					out.push_back(item);
				}
				if (!out.empty())
				{
					outSourceDir = dir;
					break;
				}
			}
			return out;
		}
		ForGloryOnline::Hygiene::GuestTriggerPatchScan ScanGuestTriggerPatchApplied(const ExtensionsHost& host) noexcept
		{
			// Mod-agnostic auto-yield: scans the verified 14-VA USA v304 trigger hook set
			// (4f88268 11-VA Sm4shGccTriggers_v304/Project 4/4xM dev + 3 UCF_US_v288 PadGc exits
			// at 0x03458C30/0x03458C7C/0x03458CDC) so host trigger synthesis yields cleanly, while
			// restricting StockEmulation strictly to Sm4shGccTriggers_v304 (#383).
			static constexpr std::array<std::pair<uint32_t, uint32_t>, 6> kCoreTriggerHookAnchor = {{
				{ 0x030B8F08u, 0x9421FFB8u },
				{ 0x03458680u, 0x2C030000u },
				{ 0x02E71774u, 0x9421FF90u },
				{ 0x03458C34u, 0x915F0000u },
				{ 0x030B8F60u, 0x8183007Cu },
				{ 0x030B7724u, 0x811A0000u },
			}};
			static_assert(ForGloryOnline::Hygiene::kVanillaTriggerHookSites.size() >= kCoreTriggerHookAnchor.size());
			(void)kCoreTriggerHookAnchor;
			return ForGloryOnline::Hygiene::DetectGuestTriggerPatchDetailWithReader(
				[&host](uint32_t va, uint32_t& outWord) noexcept -> bool {
					if (!host.is_accessible(va, 4u))
						return false;
					outWord = memory_readU32(va);
					return true;
				});
		}

		bool IsVanillaModKey(std::string_view raw) noexcept
		{
			if (raw.empty())
				return true;
			std::string low;
			low.reserve(raw.size());
			for (unsigned char c : raw)
				low.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c));
			return low == "vanilla" || low == "smash4" || low == "smash4-wiiu";
		}

		void SyncModRulesetOnlineGate(ExtensionsState& st) noexcept
		{
			const bool online = ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode();
			const bool roomSusp = st.roomSuspendedModRuleset.load(std::memory_order_acquire);
			// Restore live guest sys_buf switches [0x1074..0x1097] (+ bit 29 of 0x1098) from the
			// pristine pre-online baseline atomically under saveRestoreMtx BEFORE disabling disk
			// sanitization on Online -> Offline exit. If restore fails (e.g., sys_buf unmapped),
			// keep has_live_sys_buf_overlay() and disk protection armed fail-closed.
			{
				std::lock_guard lk(st.saveRestoreMtx);
				if (!online && st.modRuleset.has_live_sys_buf_overlay())
				{
					if (st.saveUnlock.restore_live_sys_buf_switches_from_baseline())
						st.modRuleset.on_live_sys_buf_overlay_restored();
				}
				const bool protectDiskRuleset =
					ForGloryOnline::Hygiene::ShouldProtectModRulesetDiskWrite(
						online,
						st.modRuleset.is_overlay_active(),
						st.modRuleset.has_live_sys_buf_overlay());
				st.saveUnlock.set_mod_ruleset_overlay_active(protectDiskRuleset);
			}
			// Only allow ModRulesetPlugin online overlay to mutate guest appState/sys_buf when actively
			// in Online Mode and not suspended for a custom Online Room; offline 4xM/mods always persist untouched,
			// while Vanilla local competitive seeding runs strictly offline on verified Vanilla hashes only.
			const bool allowOverlayNow = online && !roomSusp;
			st.modRuleset.set_online_mode(online);
			st.modRuleset.set_suspended_for_online_room(!allowOverlayNow);
		}

		void OnOnlineModeChanged(bool /*active*/) noexcept
		{
			auto& st = State();
			if (!st.armed.load(std::memory_order_acquire))
				return;
			SyncModRulesetOnlineGate(st);
		}

		void EnterSoundSettingsAudioGuard(void* /*user*/) noexcept
		{
			Smash4AudioRollback::EnterInternalCall();
		}

		void LeaveSoundSettingsAudioGuard(void* /*user*/) noexcept
		{
			Smash4AudioRollback::LeaveInternalCall();
		}

		void OnCoreBackendMuteMusicChanged(bool muted) noexcept
		{
			State().soundSettings.set_mute_music_enabled(muted);
		}
		bool IsGcTriggerStockEmulationRequested(const ExtensionsHost& host) noexcept
		{
			if (LaunchSettings::IsGcTriggerStockEmulationRequested())
				return true;
			bool envVal = false;
			if (smash4_online::parse_bool_flag(host.get_env_4glory("GC_TRIGGER_STOCK_EMULATION"), envVal))
				return envVal;
			return false;
		}

		ForGloryOnline::Hygiene::ResolvedGcTriggerFixRuntimePolicy ApplyResolvedGcTriggerPolicy(
			ExtensionsState& st,
			const smash4_online::GcTriggerFixPolicy& basePol,
			bool guestPatchDetected,
			bool stockEmulationRequested,
			bool guestPatchSupportsStockEmulation) noexcept
		{
			const auto resolved = ForGloryOnline::Hygiene::ResolveGcTriggerFixRuntimePolicy(
				basePol.is_vanilla_manifest,
				basePol.effective_enabled,
				basePol.threshold,
				guestPatchDetected,
				stockEmulationRequested,
				guestPatchSupportsStockEmulation);
			st.gcTriggerRuntimeMode.store(static_cast<uint8_t>(resolved.mode), std::memory_order_release);
			Rollback::SetGuestTriggerPatchAutoYield(resolved.guestTriggerAutoYield);
			Rollback::SetLocalGcTriggerFixPolicy(resolved.effectiveHostPrewireFix, resolved.threshold);
			return resolved;
		}
	} // namespace

	std::array<uint8_t, 32> ResolveActiveManifestSha256() noexcept
	{
		return ResolveActiveManifestSha256Impl();
	}

	void RefreshGcTriggerFixAutoYield() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		if (st.guestTriggerPatchDetected.load(std::memory_order_acquire))
			return;
		const auto scan = ScanGuestTriggerPatchApplied(st.host);
		if (scan.detected)
		{
			st.guestTriggerPatchDetected.store(true, std::memory_order_release);
			const auto basePol = smash4_online::resolve_gc_trigger_fix_policy(
				CoreBackend::GetActiveManifestSha256(), std::nullopt, &st.host);
			const bool stockRequested = st.gcTriggerStockEmulationRequested.load(std::memory_order_acquire);
			const auto resolved = ApplyResolvedGcTriggerPolicy(
				st, basePol, /*guestPatchDetected=*/true, stockRequested, scan.supportsStockEmulation);
			if (resolved.mode == ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode::StockEmulation)
			{
				cemuLog_log(LogType::Force,
					"[ForGlory:Ext] Guest mod patches trigger hook (VA=0x{:08x} word=0x{:08x} != 0x{:08x}) + user trigger fix OFF -> enabling local pre-wire stock trigger emulation",
					scan.firstVa, scan.firstLiveWord, scan.firstVanillaWord);
			}
			else
			{
				cemuLog_log(LogType::Force,
					"[ForGlory:Ext] Guest mod patches trigger hook (VA=0x{:08x} word=0x{:08x} != 0x{:08x}) -> auto-yielding host GC trigger-click synthesis",
					scan.firstVa, scan.firstLiveWord, scan.firstVanillaWord);
			}
		}
	}

	void OnTitleLoaded(const std::filesystem::path& onlineDir)
	{
		Shutdown();
		auto& st = State();
		st.guestTriggerPatchDetected.store(false, std::memory_order_release);
		st.gcTriggerStockEmulationRequested.store(false, std::memory_order_release);
		st.gcTriggerRuntimeMode.store(
			static_cast<uint8_t>(ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode::Off),
			std::memory_order_release);
		Rollback::SetGuestTriggerPatchAutoYield(false);
		st.roomSuspendedModRuleset.store(false, std::memory_order_release);
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().Reset();
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetModeChangeCallback(&OnOnlineModeChanged);
		ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Configure(
			onlineDir,
			LaunchSettings::GetHarnessPort().has_value(),
			LookupEnv4Glory("EVENTS_JSONL"));

		const auto manifest = ResolveActiveManifestSha256Impl();
		st.host.Configure(onlineDir, manifest);
		CoreBackend::SetActiveManifestSha256(manifest);

		if (!st.host.AllocateScratch())
		{
			cemuLog_log(LogType::Force, "[ForGlory:Ext] Dynamic scratch allocation failed - extensions disabled");
			return;
		}

		// Configure GC Trigger Fix policy (Vanilla hard-locked OFF; non-Vanilla with guest trigger hooks
		// resolves cleanly between GuestAutoYield and local pre-wire StockEmulation).
		const auto gcPol = smash4_online::resolve_gc_trigger_fix_policy(manifest, std::nullopt, &st.host);
		const bool stockEmulationRequested = IsGcTriggerStockEmulationRequested(st.host);
		st.gcTriggerStockEmulationRequested.store(stockEmulationRequested, std::memory_order_release);
		const auto trigScan = ScanGuestTriggerPatchApplied(st.host);
		if (trigScan.detected)
			st.guestTriggerPatchDetected.store(true, std::memory_order_release);
		const auto resolvedGc = ApplyResolvedGcTriggerPolicy(
			st, gcPol, trigScan.detected, stockEmulationRequested, trigScan.supportsStockEmulation);
		if (trigScan.detected)
		{
			if (resolvedGc.mode == ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode::StockEmulation)
			{
				cemuLog_log(LogType::Force,
					"[ForGlory:Ext] Guest mod patches trigger hook (VA=0x{:08x} word=0x{:08x} != 0x{:08x}) + user trigger fix OFF -> enabling local pre-wire stock trigger emulation",
					trigScan.firstVa, trigScan.firstLiveWord, trigScan.firstVanillaWord);
			}
			else
			{
				cemuLog_log(LogType::Force,
					"[ForGlory:Ext] Guest mod patches trigger hook (VA=0x{:08x} word=0x{:08x} != 0x{:08x}) -> auto-yielding host GC trigger-click synthesis",
					trigScan.firstVa, trigScan.firstLiveWord, trigScan.firstVanillaWord);
			}
		}

		// Wire SaveUnlockPlugin + ModRulesetPlugin (strictly gated on IsOnlineMode() so pure
		// Offline Smash / 4xM rules, Item Switch, and Random Stage Switch always persist cleanly).
		{
			std::lock_guard lk(st.saveRestoreMtx);
			st.saveUnlock.refresh_from_env();
		}
		{
			std::filesystem::path importedDir;
			auto importedMiis = ScanCustomMiisFromDirs(onlineDir, importedDir);
			const size_t importedCount = importedMiis.size();
			{
				std::lock_guard lk(st.saveRestoreMtx);
				st.saveUnlock.set_imported_miis(std::move(importedMiis));
			}
			if (importedCount > 0u)
			{
				cemuLog_log(LogType::Force,
					"[ForGlory:Ext] Auto-imported {} custom Mii file(s) from {}",
					importedCount, importedDir.string());
			}
		}
		st.modRuleset.set_before_sys_buf_write_callback([&st]() {
			std::lock_guard lk(st.saveRestoreMtx);
			(void)st.saveUnlock.capture_live_baseline_if_needed();
		});
		st.modRuleset.set_overlay_active_changed_callback([&st](bool active) {
			const bool online = ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().IsOnlineMode();
			std::lock_guard lk(st.saveRestoreMtx);
			st.saveUnlock.set_mod_ruleset_overlay_active(
				ForGloryOnline::Hygiene::ShouldProtectModRulesetDiskWrite(
					online, active, st.modRuleset.has_live_sys_buf_overlay()));
		});
		st.modRuleset.set_after_vanilla_local_sys_buf_seed_callback(
			[&st](uint64_t filePos, const uint8_t* data, size_t len) {
				std::lock_guard lk(st.saveRestoreMtx);
				st.saveUnlock.sync_disk_baseline_switches(filePos, data, len);
			});
		st.modRuleset.set_vanilla_local_seeding_enabled(true);
		(void)st.modRuleset.install_hooks();
		const bool modRulesActive = st.modRuleset.resolve_from_host_context();
		SyncModRulesetOnlineGate(st);
		{
			std::lock_guard lk(st.saveRestoreMtx);
			ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetBootSdSuppressActive(
				st.saveUnlock.should_suppress_empty_sd_during_boot());
		}

		// Mount clean-room empty valid-CRC16 FFL_ODB.dat / FFL_HDB.dat fallbacks ONLY when missing on mlc01
		// (USA 1004a100, JPN 1004a000, EUR 1004a200). Real user Mii Maker DBs always take priority.
		{
			static constexpr std::array<const char*, 3> kMiiMakerLowIds = { "1004a100", "1004a000", "1004a200" };
			st.mountedFflDbPaths.clear();
			for (size_t i = 0; i < kMiiMakerLowIds.size(); ++i)
			{
				const std::string relDb = std::string("usr/save/00050010/") + kMiiMakerLowIds[i] + "/user/common/db";
				st.fflDbHostDirs[i] = ActiveSettings::GetMlcPath(relDb);
				const std::string vfsDb = "/vol/storage_mlc01/" + relDb;
				if (fsc_mount(vfsDb, "", &st.cleanFflDbDevice, &st.fflDbHostDirs[i], FSC_PRIORITY_PATCH) == FSC_STATUS_OK)
					st.mountedFflDbPaths.push_back(vfsDb);
			}
			std::error_code ec;
			const auto fflResDir = ActiveSettings::GetMlcPath("sys/title/0005001b/10056000/content");
			const bool hasFflRes = std::filesystem::is_regular_file(fflResDir / "FFLResHigh.dat", ec) ||
			                       std::filesystem::is_regular_file(fflResDir / "FFLResMiddle.dat", ec);
			st.hasNativeFflRes.store(hasFflRes, std::memory_order_release);
			cemuLog_log(LogType::Force,
				"[ForGlory:Ext] Mii FFL readiness: hasFflRes={} cleanDbMounts={} defaultMiisOnly={}",
				hasFflRes ? 1 : 0, st.mountedFflDbPaths.size(), ShouldForceDefaultMiiAppearance() ? 1 : 0);
		}

		// Install game-native Smash 4 Trophy Mii FFL fallback (14 sig4-verified hooks: 11 render +
		// 3 pure-data Smash Tour / Mii Picker hooks [FFLGetStoreData, FFLUpdateMiddleDB,
		// FFLGetAdditionalInfo ds=1/2/4], strictly gated on *(be32*)0x1044D348 == 0; yields untouched
		// to native nn_ffl whenever NAND FFLRes*.dat exists). If Trophy VFS extraction fails, fall
		// back cleanly to the 3 pure-data hooks so Smash Tour & Mii Picker still never crash.
		// Always arm the lock-free Mii offscreen bake window observer for BOTH native nn_ffl and fallback.
		{
			st.miiOffscreenBakeUntilMs.store(0u, std::memory_order_release);
			std::string trophyErr;
			const bool trophyOk = st.miiTrophyFallback.install_hooks(&trophyErr);
			bool dataFallbackOk = trophyOk;
			if (!trophyOk)
			{
				std::string dataErr;
				dataFallbackOk = st.miiTrophyFallback.install_data_only_fallback_hooks(&dataErr);
				if (!dataFallbackOk && !dataErr.empty())
					trophyErr += "; dataFallback=" + dataErr;
			}
			cemuLog_log(LogType::Force,
				"[ForGlory:Ext] MiiTrophyFFL fallback: armed={} dataFallback={} detail={}",
				trophyOk ? 1 : 0,
				dataFallbackOk ? 1 : 0,
				trophyOk ? "ready (3 official Trophy heads + Smash Tour FFL data fallback)" : trophyErr);
			if (st.host.verify_sig4(kVaMiiHudBust, kSigMiiHudBust))
			{
				(void)st.host.register_hook(
					kVaMiiHudBust,
					&HookObserveMiiBakeActivity,
					nullptr,
					smash4_online::kHookFlagLeaf);
			}
			if (!trophyOk)
			{
				if (st.host.verify_sig4(smash4_online::mii_trophy::kVaFflInitCharModelCpuStep,
				                        smash4_online::mii_trophy::kSigFflInitCharModelCpuStep))
				{
					(void)st.host.register_hook(
						smash4_online::mii_trophy::kVaFflInitCharModelCpuStep,
						&HookObserveMiiBakeActivity,
						nullptr,
						smash4_online::kHookFlagLeaf);
				}
				if (st.host.verify_sig4(smash4_online::mii_trophy::kVaFflInitCharModelGpuStep,
				                        smash4_online::mii_trophy::kSigFflInitCharModelGpuStep))
				{
					(void)st.host.register_hook(
						smash4_online::mii_trophy::kVaFflInitCharModelGpuStep,
						&HookObserveMiiBakeActivity,
						nullptr,
						smash4_online::kHookFlagLeaf);
				}
			}
		}

		// Resolve local/offline input delay policy (0..6f, Auto profile usual fallback, match-gated).
		{
			const char* offEnv = LookupEnv4Glory("OFFLINE_INPUT_DELAY");
			const char* matchEnv = LookupEnv4Glory("MATCH_OFFLINE_DELAY");
			if (!matchEnv || !matchEnv[0])
				matchEnv = LookupEnv4Glory("OFFLINE_MATCH_ONLINE_DELAY");
			const auto offPol = ResolveOfflineDelayPolicyFixed(
				offEnv ? std::string_view(offEnv) : std::string_view{},
				matchEnv ? std::string_view(matchEnv) : std::string_view{});
			const auto onPol = CoreBackend::GetDelayPolicy();
			{
				std::lock_guard lk(st.offlineDelayMtx);
				st.offlineDelayPolicy = offPol;
				st.cachedOnlineDelayPolicy = onPol;
				st.cachedLastOnlineDelay.reset();
				st.offlineDelayMatchActive.store(false, std::memory_order_release);
				st.offlineDelayGuestFrame.store(0u, std::memory_order_release);
				st.offlineDelayBank.ResetAll();
				RecomputeEffectiveOfflineDelayLocked(st);
			}
			CoreBackend::ConfigureOfflineDelayPolicy(offPol);
			CoreBackend::SetOfflineDelayChangedCallback(&OnCoreBackendOfflineDelayChanged);
		}

		// Install RankedSssPlugin (its 6 unique hooks install on PoyoBridge; the 5 shared VAs
		// delegate from Smash4StageSelect.cpp via TryHandleRankedSssHook when active).
		bool rankedSssHooksOk = false;
		{
			std::lock_guard lk(st.rankedSssMtx);
			st.sssMsbtScratchVa = st.host.alloc_scratch(512u, 16u);
			st.roomOmegaToggled = false;
			st.rankedSss.set_room_omega_toggled(false);
			rankedSssHooksOk = st.rankedSss.install_hooks();
		}

		// Install SoundSettingsPlugin (preserves Options -> Sound across BaseSnapshot restore
		// and enforces Launcher "Mute Music" cleanly via USA v304 SoundMgr Category 4).
		st.soundSettings.reset_state();
		st.soundSettings.set_internal_audio_guard(
			&EnterSoundSettingsAudioGuard, &LeaveSoundSettingsAudioGuard, nullptr);
		st.soundSettings.refresh_from_env();
		const bool soundSettingsHooksOk = st.soundSettings.install_hooks();
		CoreBackend::SetMuteMusicChangedCallback(&OnCoreBackendMuteMusicChanged);

		StopAndJoinVfsPrewarmWorker(st);
		st.vfsPrewarmStop.store(false, std::memory_order_release);
		st.armed.store(true, std::memory_order_release);
		cemuLog_log(LogType::Force,
			"[ForGlory:Ext] Armed SaveUnlockPlugin + ModRulesetPlugin(active={}) + RankedSssPlugin(hooks={}) + SoundSettingsPlugin(hooks={}, muteMusic={}) (gcTriggerFix={}, gcTriggerMode={}, offlineDelay={}f)",
			modRulesActive ? 1 : 0, rankedSssHooksOk ? 1 : 0,
			soundSettingsHooksOk ? 1 : 0, st.soundSettings.mute_music_enabled() ? 1 : 0,
			resolvedGc.effectiveHostPrewireFix ? 1 : 0,
			ForGloryOnline::Hygiene::GcTriggerFixRuntimeModeName(resolvedGc.mode),
			GetEffectiveOfflineInputDelayFrames());
	}

	void Shutdown()
	{
		auto& st = State();
		// Clear armed BEFORE tearing down state so PrepareOverlay/RenderOverlay bail immediately.
		if (!st.armed.exchange(false, std::memory_order_acq_rel))
			return;
		StopAndJoinVfsPrewarmWorker(st);
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetModeChangeCallback(nullptr);
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().Reset();
		ForGloryOnline::Hygiene::GlobalOnlineEventLogger().Shutdown();
		st.guestTriggerPatchDetected.store(false, std::memory_order_release);
		st.gcTriggerStockEmulationRequested.store(false, std::memory_order_release);
		st.gcTriggerRuntimeMode.store(
			static_cast<uint8_t>(ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode::Off),
			std::memory_order_release);
		Rollback::SetGuestTriggerPatchAutoYield(false);
		st.roomSuspendedModRuleset.store(false, std::memory_order_release);
		CoreBackend::SetOfflineDelayChangedCallback(nullptr);
		CoreBackend::SetMuteMusicChangedCallback(nullptr);
		st.soundSettings.uninstall_hooks();
		st.soundSettings.set_internal_audio_guard(nullptr, nullptr, nullptr);
		st.soundSettings.reset_state();
		{
			std::lock_guard lk(st.offlineDelayMtx);
			st.effectiveOfflineDelayFrames.store(0, std::memory_order_release);
			st.offlineDelayOnlineSuppressed.store(false, std::memory_order_release);
			st.offlineDelayMatchActive.store(false, std::memory_order_release);
			st.offlineDelayGuestFrame.store(0u, std::memory_order_release);
			st.offlineDelayBank.ResetAll();
		}
		for (const auto& vfsDb : st.mountedFflDbPaths)
			(void)fsc_unmount(vfsDb, FSC_PRIORITY_PATCH);
		st.mountedFflDbPaths.clear();
		{
			std::lock_guard lk(st.rankedSssMtx);
			st.stageDecidedCb = nullptr;
			st.localActionCb = nullptr;
			st.teams2v2Plan = Teams2v2StageStrikePlan{};
			st.teams2v2LocalSlot = 0u;
			st.teams2v2SyncSeq = 0u;
			st.teams2v2LastRxSeq = 0u;
			st.sssMsbtScratchVa = 0u;
			st.roomOmegaToggled = false;
			st.sssReportedStruckMask = 0ull;
			st.sssReportedBannedMask = 0ull;
			st.sssReportedStageLocked = false;
			st.sssLastSyncedPreviewScene = 0u;
			st.sssLastSyncedPreviewStage = smash4_online::stage_strike::kInvalidStageId;
			st.sssLastSyncedPreviewOmega = false;
			st.rankedSss.set_two_page_free_pick(false, {});
			st.rankedSss.clear_strike_set();
			st.rankedSss.uninstall_hooks();
		}
		ResetRecentRollbackDepth60f();
		// Never call g_renderer->DeleteTexture() off the Vulkan render thread:
		// defer GPU texture release to ReleaseOverlayGpuResources() on the render thread.
		st.host.OverlayHost().RequestDeferredReleaseAll();
		st.pendingGpuRelease.store(true, std::memory_order_release);
		st.miiOffscreenBakeUntilMs.store(0u, std::memory_order_release);
		st.miiTrophyFallback.shutdown();
		st.modRuleset.uninstall_hooks();
		st.modRuleset.reset_state();
		st.host.UnregisterAllHooks();
		{
			std::lock_guard lk(st.saveRestoreMtx);
			st.pendingSaveRestores.clear();
			st.pendingSaveRestoreCount.store(0u, std::memory_order_release);
			st.pendingProfileWriteTokens.clear();
			st.pendingProfileWriteCount.store(0u, std::memory_order_release);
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
		bool bootSdSuppress = false;
		uint32_t appliedPatchCount = 0u;
		{
			std::lock_guard lk(st.saveRestoreMtx);
			const uint32_t beforePatchCount = st.saveUnlock.live_patch_count();
			st.saveUnlock.on_scene_change(sceneName);
			const uint32_t afterPatchCount = st.saveUnlock.live_patch_count();
			if (afterPatchCount > beforePatchCount)
				appliedPatchCount = afterPatchCount;
			const bool isBootScene = sceneName.empty() || (sceneName.size() >= 4u && sceneName.substr(0u, 4u) == "Boot");
			bootSdSuppress = isBootScene && st.saveUnlock.should_suppress_empty_sd_during_boot();
		}
		if (appliedPatchCount > 0u)
		{
			cemuLog_log(LogType::Force,
				"[ForGlory:Ext] SaveUnlockPlugin applied 100% live unlock overlay on scene '{}' (patchCount={})",
				sceneName, appliedPatchCount);
		}
		ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().SetBootSdSuppressActive(bootSdSuppress);
		SyncModRulesetOnlineGate(st);
		st.modRuleset.on_scene_change(sceneName);
		st.soundSettings.on_scene_change(sceneName);
		QueueVfsCommonPrewarm(st);
		if (!IsOfflineMatchGameplayScene(sceneName))
			SetOfflineDelayMatchActive(false);
	}

	smash4_online::Wave1QueueGatePolicy GetWave1QueueGatePolicy() noexcept
	{
		auto& st = State();
		return CoreBackend::ResolveEffectiveQueueGatePolicy(
			CoreBackend::GetActiveManifestSha256(),
			st.armed.load(std::memory_order_acquire) ? &st.host : nullptr,
			CoreBackend::GetLocalUnownedDlcStageMask());
	}

	smash4_online::GcTriggerFixPolicy GetGcTriggerFixPolicy() noexcept
	{
		auto& st = State();
		return smash4_online::resolve_gc_trigger_fix_policy(
			CoreBackend::GetActiveManifestSha256(),
			std::nullopt,
			st.armed.load(std::memory_order_acquire) ? &st.host : nullptr);
	}

	ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode GetGcTriggerFixRuntimeMode() noexcept
	{
		return static_cast<ForGloryOnline::Hygiene::GcTriggerFixRuntimeMode>(
			State().gcTriggerRuntimeMode.load(std::memory_order_acquire));
	}

	bool IsModRulesetOverlayActive() noexcept
	{
		auto& st = State();
		return st.armed.load(std::memory_order_acquire) && st.modRuleset.is_overlay_active();
	}

	bool IsModRulesetOverlayActiveForOnlineDefault() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire) || !st.modRuleset.is_overlay_active())
			return false;
		if (st.modRuleset.is_staged_room_ruleset())
		{
			const auto onlineDef = st.modRuleset.online_default_config();
			if (IsVanillaModKey(onlineDef.mod_key))
				return false;
		}
		return true;
	}

	std::string GetModRulesetResolvedSourceForLog() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return "unarmed";
		std::string src = st.modRuleset.resolved_source();
		if (src.find('/') != std::string::npos || src.find('\\') != std::string::npos)
			src = "file:" + std::filesystem::path(src).filename().string();
		return src;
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
		const auto cfg = st.modRuleset.online_default_config();
		if (!IsModRulesetOverlayActiveForOnlineDefault() && IsVanillaModKey(cfg.mod_key))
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
		const auto cfg = st.modRuleset.online_default_config();
		if (!IsModRulesetOverlayActiveForOnlineDefault() && IsVanillaModKey(cfg.mod_key))
			return;
		outHandicapMode = cfg.handicap_mode;
		outMaxHandicapPct = (cfg.handicap_mode == smash4_online::guest_layout::kHandicapModeOn && cfg.max_handicap_pct == 0u)
			? smash4_online::guest_layout::k4xmMaxLegalHandicapPct
			: cfg.max_handicap_pct;
	}

	void GetDefaultOnlineRoomHandicapPolicy(uint8_t& outHandicapMode, uint16_t& outMaxHandicapPct) noexcept
	{
		outHandicapMode = smash4_online::guest_layout::kHandicapModeOff;
		outMaxHandicapPct = 0u;
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		const auto cfg = st.modRuleset.online_default_config();
		if (!IsModRulesetOverlayActiveForOnlineDefault() && IsVanillaModKey(cfg.mod_key))
			return;
		cfg.resolve_room_default_handicap(outHandicapMode, outMaxHandicapPct);
	}

	std::vector<std::vector<uint8_t>> GetActiveModRulesetLinkedStages() noexcept
	{
		auto& st = State();
		const bool nonVanilla = smash4_online::derive_non_vanilla_mod_active(
			CoreBackend::GetActiveManifestSha256());
		if (!st.armed.load(std::memory_order_acquire))
		{
			return ForGloryOnline::Hygiene::ShouldUseVanillaFallbackLinkedStages(false, nonVanilla)
				? smash4_online::plugins::ModRulesetConfig::vanilla_smash4().ranked_linked_stages
				: std::vector<std::vector<uint8_t>>{};
		}
		if (!st.modRuleset.is_overlay_active())
		{
			return ForGloryOnline::Hygiene::ShouldUseVanillaFallbackLinkedStages(false, nonVanilla)
				? smash4_online::plugins::ModRulesetConfig::vanilla_smash4().ranked_linked_stages
				: std::vector<std::vector<uint8_t>>{};
		}
		return st.modRuleset.config().ranked_linked_stages;
	}

	std::vector<uint8_t> GetActiveModRulesetOmegaStages() noexcept
	{
		auto& st = State();
		const bool nonVanilla = smash4_online::derive_non_vanilla_mod_active(
			CoreBackend::GetActiveManifestSha256());
		if (!st.armed.load(std::memory_order_acquire) || !st.modRuleset.is_overlay_active())
		{
			if (!ForGloryOnline::Hygiene::ShouldUseVanillaFallbackLinkedStages(false, nonVanilla))
				return {};
		}
		const auto cfg = st.armed.load(std::memory_order_acquire)
			? st.modRuleset.config()
			: smash4_online::plugins::ModRulesetConfig::vanilla_smash4();
		std::vector<uint8_t> out = cfg.ranked_omega_counterpicks;
		for (uint8_t sid : cfg.omega_random_stage_ids)
		{
			if (std::find(out.begin(), out.end(), sid) == out.end())
				out.push_back(sid);
		}
		return out;
	}

	void SetModRulesetSuspendedForOnlineRoom(bool suspended) noexcept
	{
		auto& st = State();
		st.roomSuspendedModRuleset.store(suspended, std::memory_order_release);
		if (st.armed.load(std::memory_order_acquire))
			SyncModRulesetOnlineGate(st);
	}

	void SetSaveDataProfilesWrittenCallback(SaveDataProfilesWrittenFn cb) noexcept
	{
		State().profilesWrittenCb.store(cb, std::memory_order_release);
	}

	void OnSaveDataRead(uint64_t filePos, const uint8_t* data, size_t len)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(st.saveRestoreMtx);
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

		const auto& boundary = ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary();
		const uint64_t clampedLen = std::min<uint64_t>(len, kSystemDataSize - filePos);
		const uint64_t writeEnd = filePos + clampedLen;
		bool notifyLocalSwitchFlush = false;
		{
			std::lock_guard lk(st.saveRestoreMtx);
			const uint64_t curEpoch = boundary.GetSnapshotRestoreEpoch();
			PendingSaveRestore restore{ data, curEpoch, {} };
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
			snapshotSpan(kMiiFightersProtectedSpan.start, kMiiFightersProtectedSpan.end);

			// Serialized with SyncModRulesetOnlineGate under saveRestoreMtx so a concurrent
			// SetOnlineMode(false) before live sys_buf restore never drops [0x1074..0x1097]
			// protection or records overlaid switches into baseline_save_.
			const bool onlineNow = boundary.IsOnlineMode();
			const bool hasLiveOverlay = st.modRuleset.has_live_sys_buf_overlay();
			const bool protectModRuleset =
				ForGloryOnline::Hygiene::ShouldProtectModRulesetDiskWrite(
					onlineNow, st.modRuleset.is_overlay_active(), hasLiveOverlay);
			if (protectModRuleset)
			{
				snapshotSpan(kModRulesetProtectedSpan.start, kOptionsNoticeFlagsOff + 4u);
			}
			else if (ForGloryOnline::Hygiene::ShouldRecordLocalSaveWriteSwitches(
				         onlineNow, protectModRuleset, hasLiveOverlay))
			{
				st.saveUnlock.sync_disk_baseline_switches(filePos, data, len);
				notifyLocalSwitchFlush = true;
			}

			// Track writes touching the 120-profile NameTag / KeyConfig region (0x027388..0x20EB88)
			// so OnSaveDataWriteEnd can emit controls-dirty.signal for launcher/cloud sync (zero coreinit_FS diff).
			constexpr uint64_t kProfilesSpanStart = 0x027388ull;
			constexpr uint64_t kProfilesSpanEnd = 0x027388ull + 0x1E7800ull;
			if ((filePos < kProfilesSpanEnd) && (writeEnd > kProfilesSpanStart))
			{
				st.pendingProfileWriteTokens.insert(token);
				st.pendingProfileWriteCount.store(static_cast<uint32_t>(st.pendingProfileWriteTokens.size()), std::memory_order_release);
			}
			if (!restore.spans.empty())
			{
				for (auto it = st.pendingSaveRestores.begin(); it != st.pendingSaveRestores.end(); )
				{
					if (it->second.snapshotEpoch != curEpoch)
						it = st.pendingSaveRestores.erase(it);
					else
						++it;
				}
				st.saveUnlock.set_mod_ruleset_overlay_active(protectModRuleset);
				Rollback::EnsureWritable(data, static_cast<size_t>(clampedLen));
				if (st.saveUnlock.sanitize_disk_write_range(filePos, data, len))
				{
					st.pendingSaveRestores[token] = std::move(restore);
				}
				st.pendingSaveRestoreCount.store(static_cast<uint32_t>(st.pendingSaveRestores.size()), std::memory_order_release);
			}
		}
		if (notifyLocalSwitchFlush)
			st.modRuleset.on_local_system_data_flushed(filePos, data, len);
	}

	void OnSaveDataWriteEnd(const void* token)
	{
		if (!token)
			return;
		auto& st = State();
		bool profileWriteCompleted = false;
		if (st.pendingProfileWriteCount.load(std::memory_order_acquire) != 0u)
		{
			std::lock_guard lk(st.saveRestoreMtx);
			if (st.pendingProfileWriteTokens.erase(token) > 0u)
			{
				profileWriteCompleted = true;
				st.pendingProfileWriteCount.store(static_cast<uint32_t>(st.pendingProfileWriteTokens.size()), std::memory_order_release);
			}
		}
		if (profileWriteCompleted)
		{
			if (const auto cb = st.profilesWrittenCb.load(std::memory_order_acquire))
				cb();
		}
		if (st.pendingSaveRestoreCount.load(std::memory_order_acquire) == 0u)
			return;
		PendingSaveRestore restore{};
		bool found = false;
		uint64_t nowEpoch = 0u;
		bool armedNow = false;
		{
			std::lock_guard lk(st.saveRestoreMtx);
			const auto it = st.pendingSaveRestores.find(token);
			if (it != st.pendingSaveRestores.end())
			{
				restore = std::move(it->second);
				st.pendingSaveRestores.erase(it);
				found = true;
			}
			st.pendingSaveRestoreCount.store(static_cast<uint32_t>(st.pendingSaveRestores.size()), std::memory_order_release);
			nowEpoch = ForGloryOnline::Hygiene::GlobalOnlineSessionBoundary().GetSnapshotRestoreEpoch();
			armedNow = st.armed.load(std::memory_order_acquire);
		}
		if (!found || !armedNow || !restore.ptr)
			return;
		// Never write pre-rewind bytes back into guest RAM if a BaseSnapshot restore
		// or shutdown occurred while this async FSA WRITE was in flight.
		if (restore.snapshotEpoch != nowEpoch)
			return;
		for (const auto& [off, bytes] : restore.spans)
		{
			if (!bytes.empty())
			{
				Rollback::EnsureWritable(restore.ptr + off, bytes.size());
				std::memcpy(restore.ptr + off, bytes.data(), bytes.size());
			}
		}
	}

	void OnBaseSnapshotRestored() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		st.soundSettings.on_base_snapshot_restored();
	}

	void OnRollbackRestore(int32_t targetSimFrame) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		st.soundSettings.on_rollback_restore(targetSimFrame);
	}

	void SetMuteMusicEnabled(bool enabled) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		st.soundSettings.set_mute_music_enabled(enabled);
	}

	bool IsMuteMusicEnabled() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		return st.soundSettings.mute_music_enabled();
	}

	void DrainPendingSoundSettingsSync(PoyoBridge::GuestHookContext& ctx) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		if (!st.soundSettings.has_pending_sync())
			return;
		smash4_online::GuestCallContext gctx = MakeGuestCallContext(ctx.hookedPc, ctx);
		if (st.soundSettings.drain_pending_sync(gctx))
		{
			const auto saved = st.soundSettings.last_applied_saved_settings();
			const bool muted = st.soundSettings.last_applied_mute_music();
			cemuLog_log(LogType::Force,
				"[ForGlory:Ext] Synced live SoundMgr volumes (bgm={}{} se={} voice={})",
				saved.bgm,
				muted ? " [muted->0]" : "",
				saved.se,
				saved.voice);
		}
	}

	HostAdapter::CemuVfsHost& GetVfsHost() noexcept
	{
		return State().host.VfsHost();
	}

	HostAdapter::CemuOverlayHost& GetOverlayHost() noexcept
	{
		return State().host.OverlayHost();
	}

	bool IsRankedSssActive() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		return st.rankedSss.is_active();
	}

	bool IsRankedSssSceneReadyForOverlay() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		return st.rankedSss.is_scene_ready_for_overlay();
	}

	bool IsRankedSssWaitingPeerTimedOut() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		return st.rankedSss.waiting_peer_timed_out();
	}

	bool HasRankedSssSetState() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		return st.rankedSss.strike_state().active();
	}

	void SetRankedSssEngaged(bool engaged) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(st.rankedSssMtx);
		st.rankedSss.set_online_engaged(engaged);
		if (!engaged)
		{
			st.roomOmegaToggled = false;
			st.rankedSss.set_room_omega_toggled(false);
		}
	}

	void SetRankedSssStageDecidedCallback(RankedSssStageDecidedFn cb) noexcept
	{
		auto& st = State();
		std::lock_guard lk(st.rankedSssMtx);
		st.stageDecidedCb = cb;
	}

	void SetRankedSssLocalActionCallback(RankedSssLocalActionFn cb) noexcept
	{
		auto& st = State();
		std::lock_guard lk(st.rankedSssMtx);
		st.localActionCb = cb;
	}

	smash4_online::stage_strike::RankedOpponentVisibility ResolveRankedOpponentVisibilityFromEnv() noexcept
	{
		if (const char* visEnv = LookupEnv4Glory("RANKED_OPPONENT_VISIBILITY"); visEnv && visEnv[0])
			return smash4_online::stage_strike::parse_ranked_opponent_visibility(visEnv);
		return smash4_online::stage_strike::RankedOpponentVisibility::kFull;
	}

	bool BeginRankedSssSetEx(const RankedSssSetParams& params)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		st.teams2v2Plan = Teams2v2StageStrikePlan{};
		st.teams2v2LocalSlot = params.localSide;
		st.teams2v2SyncSeq = 0u;
		st.teams2v2LastRxSeq = 0u;
		st.roomOmegaToggled = false;
		st.sssReportedStruckMask = 0ull;
		st.sssReportedBannedMask = 0ull;
		st.sssReportedStageLocked = false;

		// Owner-locked Omega policy: Ranked ALWAYS keeps dynamic Omega toggling OFF;
		// explicit Omega alt-stage entries (e.g. 4xM {3, 41, 10}) remain first-class legal tiles.
		auto pol = st.rankedSss.policy();
		pol.allow_omega_fd_alias = (!params.isRankedSet) && params.allowOmegaFdAlias;
		pol.show_own_ranking = params.showOwnRanking;
		st.rankedSss.set_policy(pol);
		st.rankedSss.set_ranked_set(params.isRankedSet);
		st.rankedSss.set_online_engaged(true);
		st.rankedSss.set_player_card_inputs(params.p1, params.p2, params.visibility);

		auto cfg = params.customRuleset.has_value()
			? *params.customRuleset
			: (st.modRuleset.is_overlay_active()
				? st.modRuleset.config().to_ranked_stage_ruleset_config()
				: smash4_online::stage_strike::RankedStageRulesetConfig::default_smash4_competitive());
		cfg.allow_omega_fd_alias = pol.allow_omega_fd_alias;
		cfg.is_2v2_teams = false;
		const bool ok = st.rankedSss.begin_strike_set(cfg, params.sessionSeed, params.localSide, false);
		if (ok)
		{
			std::vector<smash4_online::vfs_assets::VfsAssetCache::PrewarmFighterReq> prewarmFighters;
			prewarmFighters.push_back({ params.p1.fighter_id, params.p1.costume_id, params.p1.mii_slot, params.p1.is_random_locked, true });
			const bool oppBlind = (params.visibility == smash4_online::stage_strike::RankedOpponentVisibility::kBlind);
			prewarmFighters.push_back({
				oppBlind ? static_cast<uint16_t>(0u) : params.p2.fighter_id,
				oppBlind ? static_cast<uint8_t>(0u) : params.p2.costume_id,
				oppBlind ? 0xFFFFFFFFu : params.p2.mii_slot,
				oppBlind || params.p2.is_random_locked,
				!oppBlind
			});
			QueueVfsRankedSssPrewarm(st, &cfg, std::move(prewarmFighters));
		}
		return ok;
	}

	bool BeginRankedSssSet(uint64_t sessionSeed, uint8_t localSide,
	                       const std::string& p1Name, const std::string& p1Code, uint8_t p1Fighter, uint8_t p1Costume,
	                       const std::string& p2Name, const std::string& p2Code, uint8_t p2Fighter, uint8_t p2Costume)
	{
		RankedSssSetParams params{};
		params.sessionSeed = sessionSeed;
		params.localSide = localSide;
		params.isRankedSet = true;
		params.allowOmegaFdAlias = false;
		params.visibility = ResolveRankedOpponentVisibilityFromEnv();
		params.p1.port_index = 0u;
		params.p1.display_name = !p1Name.empty() ? p1Name : p1Code;
		params.p1.fighter_id = p1Fighter;
		params.p1.costume_id = p1Costume;
		params.p2.port_index = 1u;
		params.p2.display_name = !p2Name.empty() ? p2Name : p2Code;
		params.p2.fighter_id = p2Fighter;
		params.p2.costume_id = p2Costume;
		return BeginRankedSssSetEx(params);
	}

	bool UpdateRankedSssSetCards(const smash4_online::stage_strike::RankedSssPlayerCardInput& p1,
	                             const smash4_online::stage_strike::RankedSssPlayerCardInput& p2,
	                             smash4_online::stage_strike::RankedOpponentVisibility vis)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		{
			std::lock_guard lk(st.rankedSssMtx);
			st.rankedSss.set_player_card_inputs(p1, p2, vis);
		}
		std::vector<smash4_online::vfs_assets::VfsAssetCache::PrewarmFighterReq> prewarmFighters;
		prewarmFighters.push_back({ p1.fighter_id, p1.costume_id, p1.mii_slot, p1.is_random_locked, true });
		const bool oppBlind = (vis == smash4_online::stage_strike::RankedOpponentVisibility::kBlind);
		prewarmFighters.push_back({
			oppBlind ? static_cast<uint16_t>(0u) : p2.fighter_id,
			oppBlind ? static_cast<uint8_t>(0u) : p2.costume_id,
			oppBlind ? 0xFFFFFFFFu : p2.mii_slot,
			oppBlind || p2.is_random_locked,
			!oppBlind
		});
		QueueVfsRankedSssPrewarm(st, nullptr, std::move(prewarmFighters));
		return true;
	}

	bool BeginRankedSssSet2v2(uint64_t sessionSeed,
	                          uint8_t localSlot,
	                          const Teams2v2StageStrikePlan& plan,
	                          const std::array<smash4_online::stage_strike::RankedSssPlayerCardInput, 4>& players,
	                          const smash4_online::stage_strike::RankedStageRulesetConfig* customCfg,
	                          bool allowOmegaFdAlias,
	                          bool isRankedSet)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire) || !plan.valid || localSlot >= 4u)
			return false;
		const int localSideInt = plan.SideOfSlot(static_cast<int>(localSlot));
		if (localSideInt < 0 || localSideInt >= 2)
			return false;

		std::lock_guard lk(st.rankedSssMtx);
		st.teams2v2Plan = plan;
		st.teams2v2LocalSlot = localSlot;
		st.teams2v2SyncSeq = 0u;
		st.teams2v2LastRxSeq = 0u;
		st.teams2v2Players = players;
		st.roomOmegaToggled = false;
		st.sssReportedStruckMask = 0ull;
		st.sssReportedBannedMask = 0ull;
		st.sssReportedStageLocked = false;

		auto pol = st.rankedSss.policy();
		pol.allow_omega_fd_alias = (!isRankedSet) && allowOmegaFdAlias;
		st.rankedSss.set_policy(pol);
		st.rankedSss.set_online_engaged(true);
		st.rankedSss.set_ranked_set(isRankedSet);
		auto buildTeamCard = [&](uint8_t side) {
			smash4_online::stage_strike::RankedSssTeamCardInput tc{};
			tc.is_2v2 = true;
			tc.team_side = side;
			tc.member_count = 2u;
			const uint8_t m0 = plan.memberSlots[side][0];
			const uint8_t m1 = plan.memberSlots[side][1];
			tc.members[0] = players[m0];
			tc.members[1] = players[m1];
			tc.set_wins = players[m0].set_wins;
			tc.set_best_of = players[m0].set_best_of;
			tc.captain_member_index = (plan.captainSlot[side] == m1) ? 1u : 0u;
			return tc;
		};
		st.rankedSss.set_team_card_inputs(
			buildTeamCard(0u),
			buildTeamCard(1u),
			smash4_online::stage_strike::RankedOpponentVisibility::kFull);

		auto cfg = customCfg
			? *customCfg
			: (st.modRuleset.is_overlay_active()
				? st.modRuleset.config().to_ranked_stage_ruleset_config()
				: smash4_online::stage_strike::RankedStageRulesetConfig::default_smash4_competitive());
		cfg.allow_omega_fd_alias = allowOmegaFdAlias;
		cfg.is_2v2_teams = true;
		cfg.team_captain_slot = plan.captainSlot;

		const bool ok = st.rankedSss.begin_team_strike_set(
			cfg,
			sessionSeed,
			localSlot,
			static_cast<uint8_t>(localSideInt),
			plan.captainSlot[0],
			plan.captainSlot[1],
			false);
		if (ok)
		{
			CoreBackend::StageSetupConfigureTeams2v2(plan);
			std::vector<smash4_online::vfs_assets::VfsAssetCache::PrewarmFighterReq> prewarmFighters;
			prewarmFighters.reserve(4u);
			for (const auto& p : players)
				prewarmFighters.push_back({ p.fighter_id, p.costume_id, p.mii_slot, p.is_random_locked, false });
			QueueVfsRankedSssPrewarm(st, &cfg, std::move(prewarmFighters));
		}
		return ok;
	}

	bool UpdateRankedSss2v2Cards(const Teams2v2StageStrikePlan& plan,
	                             const std::array<smash4_online::stage_strike::RankedSssPlayerCardInput, 4>& players)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire) || !plan.valid)
			return false;
		{
			std::lock_guard lk(st.rankedSssMtx);
			st.teams2v2Players = players;
			auto buildTeamCard = [&](uint8_t side) {
				smash4_online::stage_strike::RankedSssTeamCardInput tc{};
				tc.is_2v2 = true;
				tc.team_side = side;
				tc.member_count = 2u;
				const uint8_t m0 = plan.memberSlots[side][0];
				const uint8_t m1 = plan.memberSlots[side][1];
				tc.members[0] = players[m0];
				tc.members[1] = players[m1];
				tc.set_wins = players[m0].set_wins;
				tc.set_best_of = players[m0].set_best_of;
				tc.captain_member_index = (plan.captainSlot[side] == m1) ? 1u : 0u;
				return tc;
			};
			st.rankedSss.set_team_card_inputs(
				buildTeamCard(0u),
				buildTeamCard(1u),
				smash4_online::stage_strike::RankedOpponentVisibility::kFull);
		}
		std::vector<smash4_online::vfs_assets::VfsAssetCache::PrewarmFighterReq> prewarmFighters;
		prewarmFighters.reserve(4u);
		for (const auto& p : players)
			prewarmFighters.push_back({ p.fighter_id, p.costume_id, p.mii_slot, p.is_random_locked, false });
		QueueVfsRankedSssPrewarm(st, nullptr, std::move(prewarmFighters));
		return true;
	}

	bool AdvanceRankedSssNextGame(uint8_t prevWinnerSide, uint16_t prevStageId, uint8_t prevStageForm)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.rankedSss.strike_state().active())
			return false;
		st.roomOmegaToggled = false;
		st.rankedSss.set_room_omega_toggled(false);
		st.sssReportedStruckMask = 0ull;
		st.sssReportedBannedMask = 0ull;
		st.sssReportedStageLocked = false;
		return st.rankedSss.begin_next_game(prevWinnerSide, prevStageId, prevStageForm);
	}

	bool ApplyRemoteRankedSss1v1Action(uint8_t actorSlot, uint16_t stageId, bool isOmega)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		RankedSssStageDecidedFn decidedCb = nullptr;
		uint16_t decidedStage = smash4_online::stage_strike::kInvalidStageId;
		uint8_t decidedForm = smash4_online::stage_strike::kStageFormNormal;
		bool applied = false;
		{
			std::lock_guard lk(st.rankedSssMtx);
			if (!st.rankedSss.is_active() || st.teams2v2Plan.valid)
				return false;
			const auto before = st.rankedSss.current_snapshot();
			if (!before.active || before.stage_locked || actorSlot >= 2u)
				return false;
			if (actorSlot != before.active_turn_side)
				return false;

			bool effOmega = isOmega;
			bool hasNormal = false;
			bool hasOmega = false;
			for (const auto& t : before.tiles)
			{
				if (t.ui_stage_id == stageId || t.stage_id == stageId)
				{
					if (t.is_omega) hasOmega = true;
					else hasNormal = true;
				}
			}
			if (hasOmega && !hasNormal)
				effOmega = true;
			else if (!before.allow_omega_fd_alias && !hasOmega)
				effOmega = false;

			const uint64_t nowMs = st.host.monotonic_now_ms();
			auto& strike = st.rankedSss.strike_state();
			smash4_online::stage_strike::StrikeRejectReason res =
				smash4_online::stage_strike::StrikeRejectReason::kWrongPhase;
			if (before.phase == smash4_online::stage_strike::StageStrikePhase::kGame1StarterStrike)
				res = strike.submit_strike(actorSlot, stageId, nowMs, effOmega);
			else if (before.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusWinnerBan)
				res = strike.submit_ban(actorSlot, stageId, nowMs, effOmega);
			else if (before.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick)
				res = strike.submit_pick(actorSlot, stageId, effOmega, nowMs);

			if (res == smash4_online::stage_strike::StrikeRejectReason::kOk)
			{
				applied = true;
				st.rankedSss.notify_state_changed();
				const auto after = st.rankedSss.current_snapshot();
				st.sssReportedStruckMask |= after.struck_mask;
				st.sssReportedBannedMask |= after.banned_mask;
				if (after.stage_locked)
					st.sssReportedStageLocked = true;
				if (after.stage_locked && after.decided_stage_id != smash4_online::stage_strike::kInvalidStageId)
				{
					decidedCb = st.stageDecidedCb;
					decidedStage = after.decided_stage_id;
					decidedForm = after.decided_stage_form;
				}
			}
		}
		if (applied && decidedCb && decidedStage != smash4_online::stage_strike::kInvalidStageId)
			decidedCb(decidedStage, decidedForm);
		return applied;
	}

	bool ApplyRemoteRankedSss2v2Action(uint8_t actorSlot, uint16_t stageId, bool isOmega)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		RankedSssStageDecidedFn decidedCb = nullptr;
		uint16_t decidedStage = smash4_online::stage_strike::kInvalidStageId;
		uint8_t decidedForm = smash4_online::stage_strike::kStageFormNormal;
		bool applied = false;
		{
			std::lock_guard lk(st.rankedSssMtx);
			if (!st.rankedSss.is_active() || !st.teams2v2Plan.valid)
				return false;
			const auto before = st.rankedSss.current_snapshot();
			if (!before.active || before.stage_locked || actorSlot >= 4u || before.active_turn_side >= 2u)
				return false;
			if (!st.teams2v2Plan.CanSlotActForSide(static_cast<int>(actorSlot), before.active_turn_side))
				return false;

			bool effOmega = isOmega;
			bool hasNormal = false;
			bool hasOmega = false;
			for (const auto& t : before.tiles)
			{
				if (t.ui_stage_id == stageId || t.stage_id == stageId)
				{
					if (t.is_omega) hasOmega = true;
					else hasNormal = true;
				}
			}
			if (hasOmega && !hasNormal)
				effOmega = true;
			else if (!before.allow_omega_fd_alias && !hasOmega)
				effOmega = false;

			const uint64_t nowMs = st.host.monotonic_now_ms();
			auto& strike = st.rankedSss.strike_state();
			smash4_online::stage_strike::StrikeRejectReason res =
				smash4_online::stage_strike::StrikeRejectReason::kWrongPhase;
			if (before.phase == smash4_online::stage_strike::StageStrikePhase::kGame1StarterStrike)
				res = strike.submit_strike_for_slot(actorSlot, before.active_turn_side, stageId, nowMs, effOmega);
			else if (before.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusWinnerBan)
				res = strike.submit_ban_for_slot(actorSlot, before.active_turn_side, stageId, nowMs, effOmega);
			else if (before.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick)
				res = strike.submit_pick_for_slot(actorSlot, before.active_turn_side, stageId, effOmega, nowMs);

			if (res == smash4_online::stage_strike::StrikeRejectReason::kOk)
			{
				applied = true;
				st.rankedSss.notify_state_changed();
				const auto after = st.rankedSss.current_snapshot();
				st.sssReportedStruckMask |= after.struck_mask;
				st.sssReportedBannedMask |= after.banned_mask;
				if (after.stage_locked)
					st.sssReportedStageLocked = true;
				if (after.stage_locked && after.decided_stage_id != smash4_online::stage_strike::kInvalidStageId)
				{
					decidedCb = st.stageDecidedCb;
					decidedStage = after.decided_stage_id;
					decidedForm = after.decided_stage_form;
				}
			}
		}
		if (applied && decidedCb && decidedStage != smash4_online::stage_strike::kInvalidStageId)
			decidedCb(decidedStage, decidedForm);
		return applied;
	}

	bool IsStageInRankedSssPool(uint16_t uiStageId) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.rankedSss.is_active())
			return false;
		return st.rankedSss.strike_state().find_stage_index(uiStageId) >= 0;
	}

	bool IsRankedSssOmegaTogglePermittedNow() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.rankedSss.is_active() || st.rankedSss.is_ranked_set())
			return false;
		if (!st.rankedSss.policy().allow_omega_fd_alias)
			return false;
		const auto snap = st.rankedSss.current_snapshot();
		if (!snap.active || snap.stage_locked)
			return false;
		if (snap.phase != smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick)
			return false;
		if (!snap.omega_selectable_now)
			return false;
		if (st.teams2v2Plan.valid)
			return st.teams2v2Plan.CanSlotActForSide(static_cast<int>(st.teams2v2LocalSlot), snap.active_turn_side);
		return snap.is_local_turn;
	}

	bool IsRankedSssDrawerOpenNow() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.rankedSss.is_active())
			return false;
		return st.rankedSss.is_drawer_open_or_opening();
	}

	bool IsRankedSss2v2TeamsActive() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		return st.teams2v2Plan.valid && st.rankedSss.is_active();
	}

	Teams2v2StageStrikePlan GetActiveTeams2v2Plan() noexcept
	{
		auto& st = State();
		std::lock_guard lk(st.rankedSssMtx);
		return st.teams2v2Plan;
	}

	bool CanLocalSlotActOnRankedSss() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.rankedSss.is_active())
			return false;
		const auto snap = st.rankedSss.current_snapshot();
		if (!snap.active || snap.stage_locked)
			return false;
		if (st.teams2v2Plan.valid)
			return st.teams2v2Plan.CanSlotActForSide(static_cast<int>(st.teams2v2LocalSlot), snap.active_turn_side);
		return snap.is_local_turn;
	}

	int GetRankedSssActiveTurnSlot() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return -1;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.rankedSss.is_active())
			return -1;
		const auto snap = st.rankedSss.current_snapshot();
		if (!snap.active || snap.stage_locked)
			return -1;
		if (st.teams2v2Plan.valid && snap.active_turn_side < 2u)
			return static_cast<int>(st.teams2v2Plan.captainSlot[snap.active_turn_side]);
		return static_cast<int>(snap.active_turn_side);
	}

	int GetRankedSssLocalSlot() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return -1;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.rankedSss.is_active())
			return -1;
		if (st.teams2v2Plan.valid)
			return static_cast<int>(st.teams2v2LocalSlot);
		const auto snap = st.rankedSss.current_snapshot();
		if (!snap.active)
			return -1;
		return static_cast<int>(snap.local_side);
	}

	bool GetRankedSssHoveredStage(uint16_t& outStageId, bool& outIsOmega) noexcept
	{
		outStageId = smash4_online::stage_strike::kInvalidStageId;
		outIsOmega = false;
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.rankedSss.is_active())
			return false;
		const uint16_t hov = st.rankedSss.hovered_stage_id();
		if (hov == 0u || hov == smash4_online::stage_strike::kInvalidStageId)
			return false;
		outStageId = hov;
		outIsOmega = st.rankedSss.hovered_is_omega();
		return true;
	}

	static bool SyncRankedSssPreviewCommon(PoyoBridge::GuestHookContext& ctx,
	                                       uint32_t sssThis,
	                                       uint16_t stageId,
	                                       bool isOmega,
	                                       bool allowWhenLocked) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		if (sssThis < 0x1000u || stageId == 0u || stageId == smash4_online::stage_strike::kInvalidStageId)
			return false;

		uint16_t effStageId = smash4_online::stage_strike::kInvalidStageId;
		bool effOmega = false;
		bool needShowStage = false;
		{
			std::lock_guard lk(st.rankedSssMtx);
			if (!st.armed.load(std::memory_order_acquire) || !st.rankedSss.is_active())
				return false;
			const auto snap = st.rankedSss.current_snapshot();
			if (!snap.active)
				return false;
			if (!allowWhenLocked)
			{
				if (snap.stage_locked)
					return false;
				const bool canLocalAct = st.teams2v2Plan.valid
					? st.teams2v2Plan.CanSlotActForSide(static_cast<int>(st.teams2v2LocalSlot), snap.active_turn_side)
					: snap.is_local_turn;
				if (canLocalAct)
					return false;
			}

			bool matched = false;
			for (const auto& t : snap.tiles)
			{
				const uint16_t tid = (t.ui_stage_id != smash4_online::stage_strike::kInvalidStageId)
					? t.ui_stage_id
					: t.stage_id;
				if (t.ui_stage_id == stageId || t.stage_id == stageId)
				{
					if (!matched || t.is_omega == isOmega)
					{
						matched = true;
						effStageId = tid;
						effOmega = t.is_omega || (isOmega && st.rankedSss.policy().allow_omega_fd_alias);
						if (t.is_omega == isOmega)
							break;
					}
				}
			}
			if (!matched && !allowWhenLocked)
				return false;
			if (!matched)
			{
				effStageId = stageId;
				effOmega = isOmega;
			}

			const bool alreadySynced =
				(st.sssLastSyncedPreviewScene == sssThis) &&
				(st.sssLastSyncedPreviewStage == effStageId) &&
				(st.sssLastSyncedPreviewOmega == effOmega) &&
				(st.rankedSss.hovered_stage_id() == effStageId) &&
				(st.rankedSss.hovered_is_omega() == effOmega);
			// Always keep BLASTZONES card synchronized atomically with the active preview stage.
			if (st.rankedSss.hovered_stage_id() != effStageId || st.rankedSss.hovered_is_omega() != effOmega)
				st.rankedSss.set_hovered_stage_id(effStageId, effOmega);
			if (alreadySynced)
				return true;
			st.sssLastSyncedPreviewScene = sssThis;
			st.sssLastSyncedPreviewStage = effStageId;
			st.sssLastSyncedPreviewOmega = effOmega;
			needShowStage = true;
		}

		if (needShowStage && ctx.gpr &&
		    st.host.is_accessible(sssThis + smash4_online::plugins::sss_v304::kSssPreviewCtrlOff, 4u))
		{
			const uint32_t previewCtrl = st.host.mem().read_be32(
				sssThis + smash4_online::plugins::sss_v304::kSssPreviewCtrlOff);
			if (previewCtrl >= 0x1000u)
			{
				const uint32_t sr3 = ctx.gpr[3];
				const uint32_t sr4 = ctx.gpr[4];
				const uint32_t sr5 = ctx.gpr[5];
				const uint32_t sr6 = ctx.gpr[6];
				smash4_online::GuestCallContext gctx = MakeGuestCallContext(
					smash4_online::plugins::sss_v304::kVaStagePreviewShowStage, ctx);
				(void)st.host.hooks().call_u32(
					gctx,
					smash4_online::plugins::sss_v304::kVaStagePreviewShowStage,
					previewCtrl,
					static_cast<uint32_t>(effStageId),
					effOmega ? 1u : 0u,
					0u);
				ctx.gpr[3] = sr3;
				ctx.gpr[4] = sr4;
				ctx.gpr[5] = sr5;
				ctx.gpr[6] = sr6;
			}
		}
		return true;
	}

	bool SyncRankedSssRemoteHoverPreview(PoyoBridge::GuestHookContext& ctx,
	                                     uint32_t sssThis,
	                                     uint16_t stageId,
	                                     bool isOmega) noexcept
	{
		return SyncRankedSssPreviewCommon(ctx, sssThis, stageId, isOmega, /*allowWhenLocked=*/false);
	}

	bool SyncRankedSssDecidedStagePreview(PoyoBridge::GuestHookContext& ctx,
	                                      uint32_t sssThis,
	                                      uint16_t stageId,
	                                      bool isOmega) noexcept
	{
		return SyncRankedSssPreviewCommon(ctx, sssThis, stageId, isOmega, /*allowWhenLocked=*/true);
	}

	std::string FormatRankedSss2v2StatusLine() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return {};
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.teams2v2Plan.valid || !st.rankedSss.is_active())
			return {};
		const auto snap = st.rankedSss.current_snapshot();
		if (snap.stage_locked)
			return "Stage Selected!";
		const bool isBan = (snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusWinnerBan);
		const bool isPick = (snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick);
		const uint8_t rem = isBan ? snap.bans_remaining : snap.strikes_remaining_this_turn;
		return st.teams2v2Plan.FormatStatusPrompt(
			static_cast<int>(st.teams2v2LocalSlot), snap.active_turn_side, isBan, isPick, rem,
			snap.is_final_game1_choice);
	}

	bool SubmitLocalRankedSss2v2Action(uint16_t stageId, bool isPick, bool isOmega)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.teams2v2Plan.valid || !st.rankedSss.is_active())
			return false;
		const auto snap = st.rankedSss.current_snapshot();
		if (!snap.active || snap.stage_locked || snap.active_turn_side >= 2u)
			return false;
		if (!st.teams2v2Plan.CanSlotActForSide(static_cast<int>(st.teams2v2LocalSlot), snap.active_turn_side))
			return false;

		const uint64_t nowMs = st.host.monotonic_now_ms();
		auto& strike = st.rankedSss.strike_state();
		const bool isBan = (snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusWinnerBan);
		smash4_online::stage_strike::StrikeRejectReason res =
			smash4_online::stage_strike::StrikeRejectReason::kWrongPhase;
		if (isPick || snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick)
		{
			res = strike.submit_pick_for_slot(st.teams2v2LocalSlot, snap.active_turn_side, stageId, isOmega, nowMs);
		}
		else if (isBan)
		{
			res = strike.submit_ban_for_slot(st.teams2v2LocalSlot, snap.active_turn_side, stageId, nowMs, isOmega);
		}
		else
		{
			res = strike.submit_strike_for_slot(st.teams2v2LocalSlot, snap.active_turn_side, stageId, nowMs, isOmega);
		}
		if (res != smash4_online::stage_strike::StrikeRejectReason::kOk)
			return false;

		st.rankedSss.notify_state_changed();
		const auto after = st.rankedSss.current_snapshot();
		const bool wireIsPick = (snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick);
		const bool pickedFinalGame1 =
			(!wireIsPick && isPick && snap.is_final_game1_choice &&
			 after.last_acted_stage_id != smash4_online::stage_strike::kInvalidStageId);
		const uint16_t wireStageId = pickedFinalGame1 ? after.last_acted_stage_id : stageId;
		const bool wireIsOmega = pickedFinalGame1 ? after.last_acted_is_omega : isOmega;
		(void)BroadcastTeams2v2SyncLocked(
			st,
			st.teams2v2LocalSlot,
			snap.active_turn_side,
			wireStageId,
			isBan,
			wireIsPick,
			wireIsOmega,
			after.stage_locked,
			snap.game_number,
			static_cast<uint8_t>(snap.phase));
		return true;
	}

	bool ApplyRemoteRankedSss2v2Sync(const Teams2v2StageSyncPacket& pkt)
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire) || (pkt.flags & kTeams2v2SyncFlagIs2v2) == 0u)
			return false;
		std::lock_guard lk(st.rankedSssMtx);
		if (!st.teams2v2Plan.valid || !st.rankedSss.is_active())
			return false;
		if (pkt.captainSlots != st.teams2v2Plan.captainSlot)
			return false;
		if (pkt.actionSequence != 0u && pkt.actionSequence <= st.teams2v2LastRxSeq)
			return false;
		const auto snap = st.rankedSss.current_snapshot();
		if (!snap.active || snap.stage_locked || snap.game_number != pkt.gameNumber)
			return false;
		if (pkt.actorSide != snap.active_turn_side)
			return false;
		if (!st.teams2v2Plan.CanSlotActForSide(static_cast<int>(pkt.actorSlot), pkt.actorSide))
			return false;

		const uint64_t nowMs = st.host.monotonic_now_ms();
		const bool isOmega = (pkt.flags & kTeams2v2SyncFlagIsOmega) != 0u;
		const bool isPick = (pkt.flags & kTeams2v2SyncFlagIsPick) != 0u;
		const bool isBan = (pkt.flags & kTeams2v2SyncFlagIsBan) != 0u;
		auto& strike = st.rankedSss.strike_state();
		smash4_online::stage_strike::StrikeRejectReason res =
			smash4_online::stage_strike::StrikeRejectReason::kWrongPhase;
		if (isPick || snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick)
			res = strike.submit_pick_for_slot(pkt.actorSlot, pkt.actorSide, pkt.stageId, isOmega, nowMs);
		else if (isBan || snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusWinnerBan)
			res = strike.submit_ban_for_slot(pkt.actorSlot, pkt.actorSide, pkt.stageId, nowMs, isOmega);
		else
			res = strike.submit_strike_for_slot(pkt.actorSlot, pkt.actorSide, pkt.stageId, nowMs, isOmega);
		if (res != smash4_online::stage_strike::StrikeRejectReason::kOk)
			return false;

		st.rankedSss.notify_state_changed();
		st.teams2v2LastRxSeq = pkt.actionSequence;
		(void)CoreBackend::StageSetupApplySyncPacket(pkt);
		return true;
	}

	size_t PumpTeams2v2StageSync()
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return 0u;
		std::vector<smash4_online::ReceivedSetupAction> rx;
		if (CoreBackend::DrainSetupActions(rx) == 0u)
			return 0u;
		size_t applied = 0u;
		for (const auto& act : rx)
		{
			const bool isStageKind =
				act.action_kind == static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStageStrike) ||
				act.action_kind == static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStageBan) ||
				act.action_kind == static_cast<uint8_t>(smash4_online::GameSetupActionKind::kStagePick);
			if (!isStageKind)
				continue;
			Teams2v2StageSyncPacket pkt{};
			if (!DecodeTeams2v2StageSyncPacket(act.payload.data(), act.payload.size(), pkt))
				continue;
			if (ApplyRemoteRankedSss2v2Sync(pkt))
				++applied;
			else if (CoreBackend::StageSetupApplySyncPacket(pkt))
				++applied;
		}
		return applied;
	}

	void ClearRankedSssSet() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(st.rankedSssMtx);
		st.teams2v2Plan = Teams2v2StageStrikePlan{};
		st.teams2v2LocalSlot = 0u;
		st.teams2v2SyncSeq = 0u;
		st.teams2v2LastRxSeq = 0u;
		st.roomOmegaToggled = false;
		st.rankedSss.set_room_omega_toggled(false);
		st.sssReportedStruckMask = 0ull;
		st.sssReportedBannedMask = 0ull;
		st.sssReportedStageLocked = false;
		st.sssLastSyncedPreviewScene = 0u;
		st.sssLastSyncedPreviewStage = smash4_online::stage_strike::kInvalidStageId;
		st.sssLastSyncedPreviewOmega = false;
		st.rankedSss.clear_strike_set();
	}

	void PrepareOverlay(float presentX, float presentY, float presentW, float presentH,
	                    float windowW, float windowH)
	{
		auto& st = State();
		if (st.pendingGpuRelease.exchange(false, std::memory_order_acq_rel))
		{
			std::lock_guard lk(st.rankedSssOverlayMtx);
			st.rankedSss.release_overlay_gpu_resources();
			st.host.OverlayHost().ReleaseAllGpuResources();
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
		std::lock_guard lk(st.rankedSssOverlayMtx);
		HostAdapter::CemuOverlayHost::ScopedPreparePhase prepareScope(st.host.OverlayHost());
		if (st.armed.load(std::memory_order_acquire))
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
		std::lock_guard lk(st.rankedSssOverlayMtx);
		if (!st.armed.load(std::memory_order_acquire) || !st.rankedSss.is_scene_ready_for_overlay())
			return;
		ImDrawList* bgList = ImGui::GetBackgroundDrawList();
		ImDrawList* fgList = ImGui::GetForegroundDrawList();
		HostAdapter::CemuOverlayHost::ScopedRenderPhase renderScope(st.host.OverlayHost(), bgList, fgList);
		st.rankedSss.render_overlay(vp, bgList, fgList);
	}

	void ReleaseOverlayGpuResources()
	{
		auto& st = State();
		const bool hadPending = st.pendingGpuRelease.exchange(false, std::memory_order_acq_rel);
		if (!hadPending && !st.armed.load(std::memory_order_acquire))
			return;
		std::lock_guard lk(st.rankedSssOverlayMtx);
		st.rankedSss.release_overlay_gpu_resources();
		st.host.OverlayHost().ReleaseAllGpuResources();
	}

	// ---- Local / Offline Input Delay ("Match Online Delay", 0..6f, 0f fast-path default) ----
	void ConfigureTwoPageFreePickSss(bool enabled, const std::vector<uint16_t>& legalStages) noexcept
	{
		auto& st = State();
		std::lock_guard lk(st.rankedSssMtx);
		st.rankedSss.set_two_page_free_pick(enabled, legalStages);
	}

	int ObserveAndGetRecentRollbackDepth60f(uint64_t simFrame,
	                                        uint64_t rollbacksTriggered,
	                                        uint64_t rollbackFramesTotal,
	                                        uint64_t maxRollbackDepth) noexcept
	{
		auto& st = State();
		std::lock_guard lk(st.recentRbMtx);
		const int v = static_cast<int>(st.recentRbWindow.Observe(
			simFrame, rollbacksTriggered, rollbackFramesTotal, maxRollbackDepth));
		st.recentRbDepth.store(v, std::memory_order_release);
		return v;
	}

	int ObserveLiveRollbackDepth60f() noexcept
	{
		const auto m = Rollback::GetNetHudMetrics();
		return ObserveAndGetRecentRollbackDepth60f(
			m.simFrame, m.rollbacksTriggered, m.rollbackFramesTotal, m.maxRollbackDepth);
	}

	int GetRecentRollbackDepth60f() noexcept
	{
		return State().recentRbDepth.load(std::memory_order_acquire);
	}

	void ResetRecentRollbackDepth60f() noexcept
	{
		auto& st = State();
		std::lock_guard lk(st.recentRbMtx);
		st.recentRbWindow.Reset();
		st.recentRbDepth.store(0, std::memory_order_release);
	}

	void SetOfflineInputDelayPolicy(const OfflineDelayPolicyConfig& policy) noexcept
	{
		auto& st = State();
		{
			std::lock_guard lk(st.offlineDelayMtx);
			st.offlineDelayPolicy = policy;
			st.offlineDelayPolicy.explicitFrames =
				std::clamp<int>(st.offlineDelayPolicy.explicitFrames, kMinInputDelayFrames, kMaxInputDelayFrames);
			RecomputeEffectiveOfflineDelayLocked(st);
		}
		CoreBackend::ConfigureOfflineDelayPolicy(policy);
	}

	OfflineDelayPolicyConfig GetOfflineInputDelayPolicy() noexcept
	{
		auto& st = State();
		std::lock_guard lk(st.offlineDelayMtx);
		return st.offlineDelayPolicy;
	}

	void SetOfflineInputDelayFrames(int frames) noexcept
	{
		const int clamped = std::clamp<int>(frames, kMinInputDelayFrames, kMaxInputDelayFrames);
		OfflineDelayPolicyConfig pol{};
		pol.enabled = (clamped > 0);
		pol.matchOnlineDelay = false;
		pol.explicitFrames = clamped;
		SetOfflineInputDelayPolicy(pol);
	}

	void NotifyLastOnlineInputDelay(int frames) noexcept
	{
		const int clamped = std::clamp<int>(frames, kMinInputDelayFrames, kMaxInputDelayFrames);
		auto& st = State();
		{
			std::lock_guard lk(st.offlineDelayMtx);
			st.cachedLastOnlineDelay = clamped;
			RecomputeEffectiveOfflineDelayLocked(st);
		}
		CoreBackend::NotifyLastOnlineInputDelay(clamped);
	}

	void SetOfflineDelayOnlineSuppressed(bool suppressed) noexcept
	{
		auto& st = State();
		const bool prev = st.offlineDelayOnlineSuppressed.exchange(suppressed, std::memory_order_acq_rel);
		if (prev != suppressed)
		{
			std::lock_guard lk(st.offlineDelayMtx);
			RecomputeEffectiveOfflineDelayLocked(st);
		}
	}

	void SetOfflineDelayMatchActive(bool inOfflineMatch) noexcept
	{
		auto& st = State();
		const bool prev = st.offlineDelayMatchActive.exchange(inOfflineMatch, std::memory_order_acq_rel);
		if (prev != inOfflineMatch)
		{
			std::lock_guard lk(st.offlineDelayMtx);
			RecomputeEffectiveOfflineDelayLocked(st);
		}
	}

	void SetOfflineDelayGuestFrame(uint64_t guestFrame) noexcept
	{
		State().offlineDelayGuestFrame.store(guestFrame, std::memory_order_release);
	}

	uint64_t GetOfflineDelayGuestFrame() noexcept
	{
		return State().offlineDelayGuestFrame.load(std::memory_order_acquire);
	}

	int GetEffectiveOfflineInputDelayFrames() noexcept
	{
		auto& st = State();
		const int cached = st.effectiveOfflineDelayFrames.load(std::memory_order_relaxed);
		if (cached <= 0)
			return 0;
		if (!st.offlineDelayMatchActive.load(std::memory_order_acquire) ||
		    Rollback::IsSessionRunning() || Rollback::IsReplayPlaybackActive() ||
		    st.offlineDelayOnlineSuppressed.load(std::memory_order_acquire))
			return 0;
		return cached;
	}

	void ResetOfflineInputDelayBuffers() noexcept
	{
		auto& st = State();
		std::lock_guard lk(st.offlineDelayMtx);
		st.offlineDelayBank.ResetAll();
	}

	bool ApplyOfflineVpadDelay(int channel,
	                           uint32_t& hold,
	                           uint32_t& trig,
	                           uint32_t& release,
	                           float& lx,
	                           float& ly,
	                           float& rx,
	                           float& ry,
	                           std::optional<uint64_t> guestFrameOverride) noexcept
	{
		const int delayFrames = GetEffectiveOfflineInputDelayFrames();
		if (delayFrames <= 0)
			return false;
		auto& st = State();
		const uint64_t gf = guestFrameOverride.has_value()
			? *guestFrameOverride
			: st.offlineDelayGuestFrame.load(std::memory_order_acquire);
		std::lock_guard lk(st.offlineDelayMtx);
		return st.offlineDelayBank.ApplyVpadAtFrame(
			channel, static_cast<uint32_t>(delayFrames), gf, hold, trig, release, lx, ly, rx, ry);
	}

	bool ApplyOfflineKpadDelay(int channel,
	                           uint32_t& hold,
	                           uint32_t& trig,
	                           uint32_t& release,
	                           float& lx,
	                           float& ly,
	                           float& rx,
	                           float& ry,
	                           std::optional<uint64_t> guestFrameOverride) noexcept
	{
		const int delayFrames = GetEffectiveOfflineInputDelayFrames();
		if (delayFrames <= 0)
			return false;
		auto& st = State();
		const uint64_t gf = guestFrameOverride.has_value()
			? *guestFrameOverride
			: st.offlineDelayGuestFrame.load(std::memory_order_acquire);
		std::lock_guard lk(st.offlineDelayMtx);
		return st.offlineDelayBank.ApplyKpadAtFrame(
			channel, static_cast<uint32_t>(delayFrames), gf, hold, trig, release, lx, ly, rx, ry);
	}

	void ApplyOfflineGcPortsDelay(std::array<wiiunet::smash4::Smash4Pad, 4>& ports,
	                              std::optional<uint64_t> guestFrameOverride) noexcept
	{
		const int delayFrames = GetEffectiveOfflineInputDelayFrames();
		if (delayFrames <= 0)
			return;
		auto& st = State();
		const uint64_t gf = guestFrameOverride.has_value()
			? *guestFrameOverride
			: st.offlineDelayGuestFrame.load(std::memory_order_acquire);
		std::lock_guard lk(st.offlineDelayMtx);
		for (int p = 0; p < 4; ++p)
		{
			OfflineGcPadSample s{};
			s.connected = true;
			s.buttons = ports[p].buttons;
			s.stickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(ports[p].sx) + 128, 0, 255));
			s.stickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(ports[p].sy) + 128, 0, 255));
			s.cStickX = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(ports[p].cx) + 128, 0, 255));
			s.cStickY = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(ports[p].cy) + 128, 0, 255));
			s.triggerL = ports[p].tl;
			s.triggerR = ports[p].tr;
			if (st.offlineDelayBank.ApplyGcPortAtFrame(p, static_cast<uint32_t>(delayFrames), gf, s))
			{
				ports[p].buttons = s.buttons;
				ports[p].sx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(s.stickX) - 128, -128, 127));
				ports[p].sy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(s.stickY) - 128, -128, 127));
				ports[p].cx = static_cast<int8_t>(std::clamp<int>(static_cast<int>(s.cStickX) - 128, -128, 127));
				ports[p].cy = static_cast<int8_t>(std::clamp<int>(static_cast<int>(s.cStickY) - 128, -128, 127));
				ports[p].tl = s.triggerL;
				ports[p].tr = s.triggerR;
			}
		}
	}

	void ApplyOfflineGcPadSamplesDelay(std::array<OfflineGcPadSample, 4>& ports,
	                                   std::optional<uint64_t> guestFrameOverride) noexcept
	{
		const int delayFrames = GetEffectiveOfflineInputDelayFrames();
		if (delayFrames <= 0)
			return;
		auto& st = State();
		const uint64_t gf = guestFrameOverride.has_value()
			? *guestFrameOverride
			: st.offlineDelayGuestFrame.load(std::memory_order_acquire);
		std::lock_guard lk(st.offlineDelayMtx);
		for (int p = 0; p < 4; ++p)
			(void)st.offlineDelayBank.ApplyGcPortAtFrame(p, static_cast<uint32_t>(delayFrames), gf, ports[p]);
	}

	bool ApplyOfflineGcPortSampleDelay(int port,
	                                   OfflineGcPadSample& sample,
	                                   std::optional<uint64_t> guestFrameOverride) noexcept
	{
		const int delayFrames = GetEffectiveOfflineInputDelayFrames();
		if (delayFrames <= 0 || port < 0 || port >= 8)
			return false;
		auto& st = State();
		const uint64_t gf = guestFrameOverride.has_value()
			? *guestFrameOverride
			: st.offlineDelayGuestFrame.load(std::memory_order_acquire);
		std::lock_guard lk(st.offlineDelayMtx);
		return st.offlineDelayBank.ApplyGcPortAtFrame(port, static_cast<uint32_t>(delayFrames), gf, sample);
	}

	bool ApplyOfflineGcSubframePacketDelay(int port,
	                                       OfflineGcFramePacket& packet,
	                                       std::optional<uint64_t> guestFrameOverride) noexcept
	{
		const int delayFrames = GetEffectiveOfflineInputDelayFrames();
		if (delayFrames <= 0 || port < 0 || port >= 8)
			return false;
		auto& st = State();
		const uint64_t gf = guestFrameOverride.has_value()
			? *guestFrameOverride
			: st.offlineDelayGuestFrame.load(std::memory_order_acquire);
		std::lock_guard lk(st.offlineDelayMtx);
		return st.offlineDelayBank.ApplyGcSubframePacketAtFrame(port, static_cast<uint32_t>(delayFrames), gf, packet);
	}

	bool TryHandleRankedSssHook(uint32_t va, PoyoBridge::GuestHookContext& ctx,
	                            PoyoBridge::GuestHookAction& outAction) noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		using namespace smash4_online::plugins::sss_v304;
		// Verified from StageFormController::Update (USA v304 0x0298CAA8/0x0298CAB4):
		// ButtonMgr::IsTriggered (0x03098A50) mask 0x4000 = X (Strike/Ban), 0x8000 = Y (Room Pick Omega toggle).
		constexpr uint32_t kButtonMaskY = 0x8000u;

		if (va == kVaSssV23Step)
			(void)PumpTeams2v2StageSync();

		RankedSssStageDecidedFn pendingDecidedCb = nullptr;
		uint16_t pendingDecidedStage = smash4_online::stage_strike::kInvalidStageId;
		uint8_t pendingDecidedForm = smash4_online::stage_strike::kStageFormNormal;

		RankedSssLocalActionFn pendingLocalActCb = nullptr;
		uint8_t pendingLocalActSlot = 0u;
		uint16_t pendingLocalActStage = smash4_online::stage_strike::kInvalidStageId;
		bool pendingLocalActOmega = false;

		smash4_online::GuestCallContext gctx = MakeGuestCallContext(va, ctx);

		// v11_Init and v15_Finalize manage paired Lumen UV / scene teardown state; dispatch them
		// directly outside rankedSssMtx even if online_engaged was paused during a scene pop so
		// v15_Finalize always restores patched UVs cleanly.
		if (va == kVaSssV11Init)
		{
			{
				std::lock_guard lk(st.rankedSssMtx);
				st.sssLastSyncedPreviewScene = 0u;
				st.sssLastSyncedPreviewStage = smash4_online::stage_strike::kInvalidStageId;
				st.sssLastSyncedPreviewOmega = false;
			}
			const smash4_online::HookAction act = st.rankedSss.on_v11_init(gctx);
			outAction = (act == smash4_online::HookAction::kReturn)
				? PoyoBridge::GuestHookAction::Return
				: PoyoBridge::GuestHookAction::RunOriginal;
			return true;
		}
		if (va == kVaSssV15Finalize)
		{
			{
				std::lock_guard lk(st.rankedSssMtx);
				st.sssLastSyncedPreviewScene = 0u;
				st.sssLastSyncedPreviewStage = smash4_online::stage_strike::kInvalidStageId;
				st.sssLastSyncedPreviewOmega = false;
			}
			const smash4_online::HookAction act = st.rankedSss.on_v15_finalize(gctx);
			outAction = (act == smash4_online::HookAction::kReturn)
				? PoyoBridge::GuestHookAction::Return
				: PoyoBridge::GuestHookAction::RunOriginal;
			return true;
		}

		smash4_online::stage_strike::StageStrikeSnapshot beforeSnap{};
		bool canLocalAct = false;

		// Phase A: Inspect state under a short lock and RELEASE rankedSssMtx BEFORE
		// dispatching into RankedSssPlugin::on_* (on_v23_step calls CallOriginal(), which
		// synchronously re-enters CheckBackOrRules/CanSelectStage/CommitStage/OnCancel
		// and MSBT::GetTextByLabel on this exact PPC thread).
		{
			std::lock_guard lk(st.rankedSssMtx);
			if (!st.armed.load(std::memory_order_acquire) || !st.rankedSss.is_active())
				return false;

			beforeSnap = st.rankedSss.current_snapshot();
			canLocalAct = st.teams2v2Plan.valid
				? st.teams2v2Plan.CanSlotActForSide(static_cast<int>(st.teams2v2LocalSlot), beforeSnap.active_turn_side)
				: beforeSnap.is_local_turn;

			// In 2v2 Teams Room mode, non-captain observers NEVER commit or select stages locally;
			// they observe live state synced from Team Red / Team Blue captains.
			if (st.teams2v2Plan.valid && !canLocalAct)
			{
				if (va == kVaSssCanSelectStage)
				{
					if (ctx.gpr)
						ctx.gpr[3] = 0u;
					outAction = PoyoBridge::GuestHookAction::Return;
					return true;
				}
				if (va == kVaSssCommitStage)
				{
					outAction = PoyoBridge::GuestHookAction::Return;
					return true;
				}
			}

			const bool omegaTogglePermittedBefore =
				!st.rankedSss.is_ranked_set() &&
				st.rankedSss.policy().allow_omega_fd_alias &&
				beforeSnap.active && !beforeSnap.stage_locked &&
				beforeSnap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick &&
				beforeSnap.omega_selectable_now &&
				canLocalAct;

			if (!omegaTogglePermittedBefore)
			{
				st.roomOmegaToggled = false;
				st.rankedSss.set_room_omega_toggled(false);
			}

			// On A-button commit (SSS_CommitStage): explicit Omega alt-stage tiles (e.g. 4xM {3, 41, 10})
			// select directly in form=OMEGA (r5=0) without mode flips; Room Y-toggled Omega applies
			// ONLY when omegaTogglePermittedBefore is true.
			if (va == kVaSssCommitStage && ctx.gpr)
			{
				const uint16_t commitId = static_cast<uint16_t>(ctx.gpr[4] & 0xFFFFu);
				bool hasN = false, hasO = false;
				for (const auto& t : beforeSnap.tiles)
				{
					if (t.ui_stage_id == commitId || t.stage_id == commitId)
					{
						if (t.is_omega) hasO = true;
						else hasN = true;
					}
				}
				if (hasO && !hasN)
					ctx.gpr[5] = 0u; // Omega
				else if (omegaTogglePermittedBefore && st.roomOmegaToggled)
					ctx.gpr[5] = 0u; // Room Y-toggled Omega on FD
				else
					ctx.gpr[5] = 1u; // Normal
			}
		}

		// Phase B: Run RankedSssPlugin hook handler strictly OUTSIDE rankedSssMtx.
		// RankedSssPlugin guards its own state internally and never holds its mutex across guest calls.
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

		// Phase C: Enforce owner-locked Omega & button contract after v23_Step.
		// Poll guest ButtonMgr strictly OUTSIDE rankedSssMtx to avoid recursive lock or render stalls.
		if (va == kVaSssV23Step && ctx.gpr)
		{
			const uint32_t sssThis = ctx.gpr[3];
			bool omegaToggleNow = false;
			bool roomOmegaToggledNow = false;
			bool hasExplicitOmegaStages = false;
			uint16_t hovId = smash4_online::stage_strike::kInvalidStageId;
			bool hovExplicitOmega = false;
			{
				std::lock_guard lk(st.rankedSssMtx);
				if (st.armed.load(std::memory_order_acquire) && st.rankedSss.is_active())
				{
					const auto afterV23Snap = st.rankedSss.current_snapshot();
					const bool canActAfter = st.teams2v2Plan.valid
						? st.teams2v2Plan.CanSlotActForSide(static_cast<int>(st.teams2v2LocalSlot), afterV23Snap.active_turn_side)
						: afterV23Snap.is_local_turn;
					omegaToggleNow =
						!st.rankedSss.is_ranked_set() &&
						st.rankedSss.policy().allow_omega_fd_alias &&
						afterV23Snap.active && !afterV23Snap.stage_locked &&
						afterV23Snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick &&
						afterV23Snap.omega_selectable_now &&
						canActAfter;
					if (!omegaToggleNow)
					{
						st.roomOmegaToggled = false;
						st.rankedSss.set_room_omega_toggled(false);
					}
					roomOmegaToggledNow = st.roomOmegaToggled;
					hasExplicitOmegaStages = afterV23Snap.has_explicit_omega_stages;
					hovId = st.rankedSss.hovered_stage_id();
					bool hovN = false, hovO = false;
					for (const auto& t : afterV23Snap.tiles)
					{
						if (t.ui_stage_id == hovId || t.stage_id == hovId)
						{
							if (t.is_omega) hovO = true;
							else hovN = true;
						}
					}
					hovExplicitOmega = (hovO && !hovN) || st.rankedSss.hovered_is_omega();
					if (st.rankedSss.is_drawer_open_or_opening())
						omegaToggleNow = false;
				}
			}

			if (sssThis >= 0x1000u && st.host.is_accessible(sssThis + kSssFormCtrlOff, 4u))
			{
				const uint32_t formCtrl = st.host.mem().read_be32(sssThis + kSssFormCtrlOff);
				if (formCtrl >= 0x1000u && st.host.is_accessible(formCtrl, kFormCtrlEnableXOmegaOff + 1u))
				{
					// Always keep retail My Music, X-omega, and Y-8player toggles locked out so X stays Strike/Ban
					// and Y never opens My Music on online SSS.
					(void)st.host.mem().write_u8(formCtrl + 0x30u, 0u);
					(void)st.host.mem().write_u8(formCtrl + kFormCtrlLockToggleOff, 1u);
					(void)st.host.mem().write_u8(formCtrl + kFormCtrlEnableXOmegaOff, 0u);

					if (omegaToggleNow && st.host.is_accessible(sssThis + kSssButtonMgrOff, 4u))
					{
						const uint32_t btnMgr = st.host.mem().read_be32(sssThis + kSssButtonMgrOff);
						if (btnMgr >= 0x1000u)
						{
							const uint32_t yTrig = st.host.hooks().call_u32(
								gctx, kVaButtonMgrIsTriggered, btnMgr, kButtonMaskY, 0u);
							if ((yTrig & 0xFFu) != 0u)
							{
								(void)st.host.hooks().call_u32(gctx, kVaButtonMgrConsumeInput, btnMgr);
								std::lock_guard lk(st.rankedSssMtx);
								st.roomOmegaToggled = !st.roomOmegaToggled;
								roomOmegaToggledNow = st.roomOmegaToggled;
								st.rankedSss.set_room_omega_toggled(roomOmegaToggledNow);
								st.rankedSss.set_hovered_stage_id(hovId, hovExplicitOmega || roomOmegaToggledNow);
							}
						}
					}

					const bool wantOmegaForm = hovExplicitOmega || (omegaToggleNow && roomOmegaToggledNow);
					(void)st.host.mem().write_u8(formCtrl + kFormCtrlAllowOmegaOff,
						(wantOmegaForm || omegaToggleNow || hasExplicitOmegaStages) ? 1u : 0u);
					(void)st.host.mem().write_be32(formCtrl + kFormCtrlCurrentFormOff, wantOmegaForm ? 1u : 0u);
				}
			}
		}

		// Phase D: Diff mutations under a short lock (at-most-once across nested v23_Step -> CommitStage).
		{
			std::lock_guard lk(st.rankedSssMtx);
			if (st.armed.load(std::memory_order_acquire) && st.rankedSss.is_active())
			{
				const auto afterSnap = st.rankedSss.current_snapshot();

				// Detect local stage strike/ban/pick mutations for BOTH 2v2 ("S4T2") and 1v1 ("S4SS") sync!
				if ((va == kVaSssCommitStage || va == kVaSssV23Step) && canLocalAct)
				{
					const uint64_t newStruck = (afterSnap.struck_mask & ~beforeSnap.struck_mask) & ~st.sssReportedStruckMask;
					const uint64_t newBanned = (afterSnap.banned_mask & ~beforeSnap.banned_mask) & ~st.sssReportedBannedMask;
					const bool newlyPicked = (!beforeSnap.stage_locked && afterSnap.stage_locked &&
					                          !st.sssReportedStageLocked &&
					                          afterSnap.decided_stage_id != smash4_online::stage_strike::kInvalidStageId);
					uint16_t actedStage = smash4_online::stage_strike::kInvalidStageId;
					bool isBan = false;
					bool isPick = false;
					bool isOmega = false;
					auto findStageFromBitmask = [&](uint64_t diffMask) {
						for (size_t i = 0u; i < afterSnap.tiles.size() && i < 64u; ++i)
						{
							if ((diffMask & (1ull << i)) != 0ull)
							{
								actedStage = (afterSnap.tiles[i].ui_stage_id != smash4_online::stage_strike::kInvalidStageId)
									? afterSnap.tiles[i].ui_stage_id
									: afterSnap.tiles[i].stage_id;
								isOmega = afterSnap.tiles[i].is_omega;
								break;
							}
						}
					};
					if (newBanned != 0ull)
					{
						isBan = true;
						if (afterSnap.last_acted_stage_id != smash4_online::stage_strike::kInvalidStageId)
						{
							actedStage = afterSnap.last_acted_stage_id;
							isOmega = afterSnap.last_acted_is_omega;
						}
						else
						{
							findStageFromBitmask(newBanned);
						}
						st.sssReportedBannedMask |= newBanned;
					}
					else if (newStruck != 0ull)
					{
						if (afterSnap.last_acted_stage_id != smash4_online::stage_strike::kInvalidStageId)
						{
							actedStage = afterSnap.last_acted_stage_id;
							isOmega = afterSnap.last_acted_is_omega;
						}
						else
						{
							findStageFromBitmask(newStruck);
						}
						st.sssReportedStruckMask |= newStruck;
					}
					else if (newlyPicked)
					{
						isPick = true;
						actedStage = afterSnap.decided_stage_id;
						isOmega = (afterSnap.decided_stage_form == smash4_online::stage_strike::kStageFormOmega);
					}
					if (actedStage != smash4_online::stage_strike::kInvalidStageId)
					{
						if (st.teams2v2Plan.valid)
						{
							(void)BroadcastTeams2v2SyncLocked(
								st,
								st.teams2v2LocalSlot,
								beforeSnap.active_turn_side,
								actedStage,
								isBan,
								isPick,
								isOmega,
								afterSnap.stage_locked,
								beforeSnap.game_number,
								static_cast<uint8_t>(beforeSnap.phase));
						}
						else if (st.localActionCb)
						{
							pendingLocalActCb = st.localActionCb;
							pendingLocalActSlot = beforeSnap.local_side;
							pendingLocalActStage = actedStage;
							pendingLocalActOmega = isOmega;
						}
					}
				}

				// Detect final stage decision (local action, anti-stall timer expiry, OR pre-locked
				// single-starter Room strike ruleset on first live StageSelectScene tick) and notify after unlock!
				if (ForGloryOnline::Hygiene::ShouldNotifyRankedSssStageDecided(
				        afterSnap.stage_locked,
				        st.sssReportedStageLocked,
				        afterSnap.decided_stage_id,
				        smash4_online::stage_strike::kInvalidStageId))
				{
					st.sssReportedStageLocked = true;
					if (st.stageDecidedCb)
					{
						pendingDecidedCb = st.stageDecidedCb;
						pendingDecidedStage = afterSnap.decided_stage_id;
						pendingDecidedForm = afterSnap.decided_stage_form;
					}
				}
			}
		}

		outAction = (act == smash4_online::HookAction::kReturn)
			? PoyoBridge::GuestHookAction::Return
			: PoyoBridge::GuestHookAction::RunOriginal;

		// Invoke callbacks strictly outside rankedSssMtx to avoid any re-entrancy deadlock.
		if (pendingLocalActCb && pendingLocalActStage != smash4_online::stage_strike::kInvalidStageId)
			pendingLocalActCb(pendingLocalActSlot, pendingLocalActStage, pendingLocalActOmega);
		if (pendingDecidedCb && pendingDecidedStage != smash4_online::stage_strike::kInvalidStageId)
			pendingDecidedCb(pendingDecidedStage, pendingDecidedForm);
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

		std::string label;
		if (st.host.mem().read_cstr(gctx.r(4u), label, 64u) && !label.empty())
		{
			const auto snap = st.rankedSss.current_snapshot();
			const bool canLocalAct = st.teams2v2Plan.valid
				? st.teams2v2Plan.CanSlotActForSide(static_cast<int>(st.teams2v2LocalSlot), snap.active_turn_side)
				: snap.is_local_turn;
			const bool omegaToggleNow =
				!st.rankedSss.is_ranked_set() &&
				st.rankedSss.policy().allow_omega_fd_alias &&
				snap.active && !snap.stage_locked &&
				snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick &&
				snap.omega_selectable_now &&
				canLocalAct;

			auto writeOverrideSlot = [&](uint32_t slotIdx, std::string_view text) noexcept -> bool {
				if (st.sssMsbtScratchVa == 0u)
					st.sssMsbtScratchVa = st.host.alloc_scratch(512u, 16u);
				if (st.sssMsbtScratchVa == 0u)
					return false;
				const uint32_t dstVa = st.sssMsbtScratchVa + slotIdx * 256u;
				uint8_t buf[256]{};
				const size_t bytes = text.empty()
					? 2u
					: smash4_online::msbt::sanitize_utf8_to_utf16be_bytes(text, buf, sizeof(buf), false);
				if (bytes == 0u || !st.host.mem().write_bytes(dstVa, buf, bytes))
					return false;
				gctx.set_r(3u, dstVa);
				return true;
			};

			// Native Smash 4 Omega Form chrome button hint:
			//   - NEVER shown in Ranked (Vanilla or 4xM) or during Strike/Ban phases!
			//   - Shown as "(Y) Omega Form" / "(Y) Normal Form" ONLY during Room Pick when permitted.
			if (label == "MmelStage_67")
			{
				const std::string_view hint = omegaToggleNow
					? (st.roomOmegaToggled ? std::string_view("(Y) Normal Form") : std::string_view("(Y) Omega Form"))
					: std::string_view("");
				return writeOverrideSlot(0u, hint);
			}

			// Sub-banner during Pick phase: never emit stale "(X) Omega = FD" or Ranked Omega hints.
			if (label == "MmelStage_68" &&
			    snap.phase == smash4_online::stage_strike::StageStrikePhase::kGame2PlusLoserPick)
			{
				std::string sub = omegaToggleNow
					? (st.roomOmegaToggled ? "(A) Pick | (Y) Normal Form" : "(A) Pick | (Y) Omega Form")
					: "(A) Select Stage";
				if (snap.timer_seconds >= 0)
					sub += "  |  " + std::to_string(snap.timer_seconds) + "s";
				return writeOverrideSlot(1u, sub);
			}
		}

		return st.rankedSss.handle_msbt_get_text_by_label(gctx);
	}

	bool HasNativeFflResources() noexcept
	{
		return State().hasNativeFflRes.load(std::memory_order_acquire);
	}

	bool ShouldForceDefaultMiiAppearance() noexcept
	{
		if (IsEnvFlagTruthy(LookupEnv4Glory("TEST_ALLOW_CUSTOM_COSTUME_WITHOUT_FFLRES")))
			return false;
		if (IsEnvFlagTruthy(LookupEnv4Glory("DEFAULT_MIIS_ONLY")))
			return true;
		return !HasNativeFflResources();
	}

	bool IsMiiMovesetNamesEnabled() noexcept
	{
		return IsEnvFlagTruthy(LookupEnv4Glory("MII_MOVESET_NAMES"));
	}

	bool GetDefaultOnlineCustomMiiSize() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		const auto cfg = st.modRuleset.online_default_config();
		if (!IsModRulesetOverlayActiveForOnlineDefault() && IsVanillaModKey(cfg.mod_key))
			return false;
		// Keep Vanilla and arbitrary unlisted custom mods strictly neutral (false);
		// enable custom Mii height/weight by default only on the 4xM mod ruleset.
		return cfg.mod_key == "4xm";
	}

	void NotifyMiiOffscreenBakeActivity() noexcept
	{
		const uint64_t nowMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		State().miiOffscreenBakeUntilMs.store(
			nowMs + kMiiOffscreenBakeWindowMs, std::memory_order_release);
	}

	bool IsMiiOffscreenBakeWindowActive() noexcept
	{
		auto& st = State();
		if (!st.armed.load(std::memory_order_acquire))
			return false;
		const uint64_t untilMs = st.miiOffscreenBakeUntilMs.load(std::memory_order_acquire);
		if (untilMs == 0u)
			return false;
		const uint64_t nowMs = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		return IsMiiOffscreenBakeWindowActiveAt(nowMs, untilMs);
	}

	bool ReadLocalCssMii(uint32_t cssSlot,
	                     uint8_t fighterId,
	                     bool allowCustomSize,
	                     smash4_online::CustomMiiSyncRecord& outRecord,
	                     std::array<uint8_t, 4>& outSpecials,
	                     uint32_t fallbackMiiSlot,
	                     const smash4_online::CssMiiSpecialsOverride* cssSpecialsOverride,
	                     bool userSelectedMiiThisVisit) noexcept
	{
		outRecord = smash4_online::CustomMiiSyncRecord{};
		outSpecials = { 0u, 0u, 0u, 0u };
		if (fighterId < 1u || fighterId > 3u || cssSlot >= 8u)
			return false;

		const bool defaultMiisOnly =
			IsEnvFlagTruthy(LookupEnv4Glory("DEFAULT_MIIS_ONLY")) &&
			!IsEnvFlagTruthy(LookupEnv4Glory("TEST_ALLOW_CUSTOM_COSTUME_WITHOUT_FFLRES"));

		const uint32_t selBase = smash4_online::guest_layout::kAddrLocalCssBlock +
		                         cssSlot * static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssSlotStride) +
		                         static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssFighterSelOff);
		std::array<uint8_t, 4> cssSpecials{ 0u, 0u, 0u, 0u };
		uint32_t liveMiiSlot = 0xFFFFFFFFu;
		if (memory_isAddressRangeAccessible(selBase + smash4_online::kCssSelCustomSpecialsOff, 4u))
		{
			const uint8_t* sp = reinterpret_cast<const uint8_t*>(
				memory_getPointerFromVirtualOffset(selBase + smash4_online::kCssSelCustomSpecialsOff));
			for (size_t i = 0u; i < 4u; ++i)
				cssSpecials[i] = (sp[i] <= smash4_online::kMaxMiiSpecialIdx) ? sp[i] : 0u;
		}
		if (memory_isAddressRangeAccessible(selBase + smash4_online::kCssSelMiiSlotOff, 4u))
		{
			const uint8_t* p = reinterpret_cast<const uint8_t*>(
				memory_getPointerFromVirtualOffset(selBase + smash4_online::kCssSelMiiSlotOff));
			liveMiiSlot = (static_cast<uint32_t>(p[0]) << 24u) |
			              (static_cast<uint32_t>(p[1]) << 16u) |
			              (static_cast<uint32_t>(p[2]) << 8u) |
			              static_cast<uint32_t>(p[3]);
		}

		auto readBe32 = [](uint32_t va, uint32_t& v) noexcept -> bool {
			if (!memory_isAddressRangeAccessible(va, 4u))
				return false;
			const uint8_t* p = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(va));
			v = (static_cast<uint32_t>(p[0]) << 24u) | (static_cast<uint32_t>(p[1]) << 16u) |
			    (static_cast<uint32_t>(p[2]) << 8u) | static_cast<uint32_t>(p[3]);
			return true;
		};
		const uint8_t* sysBuf = nullptr;
		size_t sysLen = 0u;
		uint32_t saveMgr = 0u;
		uint32_t sysVa = 0u;
		if (readBe32(smash4_online::plugins::save_layout::kSaveManagerPtrVa, saveMgr) &&
		    saveMgr >= 0x10000000u && readBe32(saveMgr, sysVa) && sysVa >= 0x10000000u &&
		    memory_isAddressRangeAccessible(sysVa, smash4_online::plugins::save_layout::kSystemDataSize))
		{
			sysBuf = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(sysVa));
			sysLen = smash4_online::plugins::save_layout::kSystemDataSize;
		}

		bool cssSpecialsAuthoritative = false;
		if (cssSpecialsOverride != nullptr && cssSpecialsOverride->active &&
		    cssSpecialsOverride->fighter_id == fighterId)
		{
			const uint32_t defaultClassSlot = static_cast<uint32_t>(fighterId - 1u);
			const bool preferRemOverDefault =
				!userSelectedMiiThisVisit &&
				(liveMiiSlot == defaultClassSlot) &&
				(fallbackMiiSlot < smash4_online::kMiiFighterSlotCount) &&
				(fallbackMiiSlot != defaultClassSlot);
			const uint32_t resolvedCandSlot = preferRemOverDefault
				? fallbackMiiSlot
				: ((liveMiiSlot < smash4_online::kMiiFighterSlotCount)
					? liveMiiSlot
					: ((fallbackMiiSlot < smash4_online::kMiiFighterSlotCount) ? fallbackMiiSlot : defaultClassSlot));
			if (cssSpecialsOverride->is_authoritative_for(fighterId, resolvedCandSlot))
			{
				cssSpecials = smash4_online::clamp_mii_specials(cssSpecialsOverride->specials);
				cssSpecialsAuthoritative = true;
			}
		}

		return ResolveLocalMiiRecordFromSystemData(
			sysBuf, sysLen, fighterId, liveMiiSlot, fallbackMiiSlot,
			cssSpecials, allowCustomSize, defaultMiisOnly, outRecord, outSpecials,
			cssSpecialsAuthoritative, userSelectedMiiThisVisit);
	}

	bool InjectGuestMiiManagerSlots(const std::array<bool, 8>& active,
	                                const std::array<uint8_t, 8>& fighterIds,
	                                const std::array<bool, 8>& hasMii,
	                                const std::array<smash4_online::CustomMiiSyncRecord, 8>& miis,
	                                bool allowCustomSize) noexcept
	{
		auto readBe32 = [](uint32_t va, uint32_t& v) noexcept -> bool {
			if (!memory_isAddressRangeAccessible(va, 4u))
				return false;
			const uint8_t* p = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(va));
			v = (static_cast<uint32_t>(p[0]) << 24u) | (static_cast<uint32_t>(p[1]) << 16u) |
			    (static_cast<uint32_t>(p[2]) << 8u) | static_cast<uint32_t>(p[3]);
			return true;
		};

		// Non-destructively ensure SaveData Mii table has at least the 3 default Guest Miis if blank.
		uint32_t saveMgr = 0u;
		uint32_t sysVa = 0u;
		if (readBe32(smash4_online::plugins::save_layout::kSaveManagerPtrVa, saveMgr) &&
		    saveMgr >= 0x10000000u && readBe32(saveMgr, sysVa) && sysVa >= 0x10000000u &&
		    memory_isAddressRangeAccessible(sysVa, smash4_online::plugins::save_layout::kSystemDataSize))
		{
			uint8_t* sysBuf = reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(sysVa));
			bool anyActive = false;
			for (uint32_t s = 0u; s < smash4_online::kMiiFighterSlotCount; ++s)
			{
				const size_t off = smash4_online::kMiiFightersTableOff +
				                   static_cast<size_t>(s) * smash4_online::kMiiFighterEntryStride;
				if ((sysBuf[off + 0xB0u] & 1u) != 0u)
				{
					anyActive = true;
					break;
				}
			}
			if (!anyActive)
			{
				Rollback::EnsureWritable(sysBuf + smash4_online::kMiiFightersTableOff,
				                         3u * smash4_online::kMiiFighterEntryStride);
				(void)smash4_online::seed_default_guest_miis_in_system_data(
					sysBuf, smash4_online::plugins::save_layout::kSystemDataSize, nullptr);
			}
		}

		// Populate GuestMiiManager (*(0x102F7350) -> inner -> buf (+0x10)[idx * 0x60]).
		uint32_t miiMgr = 0u;
		uint32_t inner = 0u;
		uint32_t maxSlots = 0u;
		uint32_t bufVa = 0u;
		if (!readBe32(smash4_online::kAddrGuestMiiManagerPtr, miiMgr) || miiMgr < 0x10000000u ||
		    !readBe32(miiMgr, inner) || inner < 0x10000000u ||
		    !readBe32(inner + 0x74u, maxSlots) || maxSlots == 0u || maxSlots > 256u ||
		    !readBe32(inner + 0x10u, bufVa) || bufVa < 0x10000000u)
		{
			return false;
		}
		constexpr uint32_t kSlotBytes = static_cast<uint32_t>(smash4_online::kFflStoreDataSize);
		if (!memory_isAddressRangeAccessible(bufVa, maxSlots * kSlotBytes))
			return false;

		uint8_t* slotsBuf = reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(bufVa));
		bool anyMiiInjected = false;
		for (uint8_t slot = 0u; slot < 8u; ++slot)
		{
			if (!active[slot] || fighterIds[slot] < 1u || fighterIds[slot] > 3u)
				continue;
			const uint32_t idx = static_cast<uint32_t>(slot) + 1u;
			if (idx >= maxSlots)
				continue;
			anyMiiInjected = true;
			smash4_online::CustomMiiSyncRecord resolved{};
			const uint8_t cls = static_cast<uint8_t>(fighterIds[slot] - 1u);
			if (hasMii[slot])
			{
				resolved = miis[slot];
				resolved.mii_class = cls;
				if (!smash4_online::scrub_custom_mii_sync_record_name(resolved) ||
				    !smash4_online::sanitize_custom_mii_sync_record(resolved, allowCustomSize))
					(void)smash4_online::build_default_custom_mii_sync_record(cls, resolved);
			}
			else
			{
				(void)smash4_online::build_default_custom_mii_sync_record(cls, resolved);
			}
			uint8_t* dst = slotsBuf + idx * kSlotBytes;
			Rollback::EnsureWritable(dst, kSlotBytes);
			std::memcpy(dst, resolved.ffl_store_data.data(), kSlotBytes);
		}
		if (anyMiiInjected)
			NotifyMiiOffscreenBakeActivity();

		// Non-destructively ensure slots 9..11 (SaveData Mii trio indices) are populated if zero.
		for (uint8_t cls = 0u; cls < 3u; ++cls)
		{
			const uint32_t idx = 9u + static_cast<uint32_t>(cls);
			if (idx >= maxSlots)
				break;
			uint8_t* dst = slotsBuf + idx * kSlotBytes;
			bool allZero = true;
			for (uint32_t b = 0u; b < kSlotBytes; ++b)
			{
				if (dst[b] != 0u)
				{
					allZero = false;
					break;
				}
			}
			if (!allZero)
				continue;
			std::array<uint8_t, smash4_online::kFflStoreDataSize> ffl{};
			if (smash4_online::build_default_guest_mii_store_data(cls, ffl))
			{
				Rollback::EnsureWritable(dst, kSlotBytes);
				std::memcpy(dst, ffl.data(), kSlotBytes);
			}
		}
		return true;
	}

	namespace
	{
		bool ResolveLiveSystemDataBuffer(const uint8_t*& outBuf, size_t& outLen) noexcept
		{
			outBuf = nullptr;
			outLen = 0u;
			auto readBe32 = [](uint32_t va, uint32_t& v) noexcept -> bool {
				if (!memory_isAddressRangeAccessible(va, 4u))
					return false;
				const uint8_t* p = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(va));
				v = (static_cast<uint32_t>(p[0]) << 24u) | (static_cast<uint32_t>(p[1]) << 16u) |
				    (static_cast<uint32_t>(p[2]) << 8u) | static_cast<uint32_t>(p[3]);
				return true;
			};
			uint32_t saveMgr = 0u;
			uint32_t sysVa = 0u;
			if (!readBe32(smash4_online::plugins::save_layout::kSaveManagerPtrVa, saveMgr) ||
			    saveMgr < 0x10000000u ||
			    !readBe32(saveMgr, sysVa) ||
			    sysVa < 0x10000000u ||
			    !memory_isAddressRangeAccessible(sysVa, smash4_online::plugins::save_layout::kSystemDataSize))
			{
				return false;
			}
			outBuf = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(sysVa));
			outLen = smash4_online::plugins::save_layout::kSystemDataSize;
			return true;
		}
	} // namespace

	bool ReadSystemDataMiiBaseline(uint8_t fighterId,
	                               uint32_t miiSlot,
	                               std::array<uint8_t, 4>& outBaselineSpecials,
	                               std::string& outCreateIdHex) noexcept
	{
		outBaselineSpecials = { 0u, 0u, 0u, 0u };
		outCreateIdHex.clear();
		if (fighterId < 1u || fighterId > 3u)
			return false;
		const uint8_t expectedClass = static_cast<uint8_t>(fighterId - 1u);
		const uint32_t normSlot = (miiSlot < smash4_online::kMiiFighterSlotCount)
			? miiSlot
			: static_cast<uint32_t>(expectedClass);

		const uint8_t* sysBuf = nullptr;
		size_t sysLen = 0u;
		if (ResolveLiveSystemDataBuffer(sysBuf, sysLen))
		{
			smash4_online::CustomMiiSyncRecord rec{};
			std::array<uint8_t, 4> entrySpec{ 0u, 0u, 0u, 0u };
			if (smash4_online::extract_mii_from_system_data_slot(sysBuf, sysLen, normSlot, rec, entrySpec) &&
			    rec.mii_class == expectedClass)
			{
				outBaselineSpecials = smash4_online::clamp_mii_specials(entrySpec);
				outCreateIdHex = smash4_online::extract_ffl_create_id_hex(
					rec.ffl_store_data.data(), rec.ffl_store_data.size());
				if (!outCreateIdHex.empty())
					return true;
			}
		}

		std::array<uint8_t, smash4_online::kFflStoreDataSize> defFfl{};
		if (smash4_online::build_default_guest_mii_store_data(expectedClass, defFfl))
		{
			outCreateIdHex = smash4_online::extract_ffl_create_id_hex(defFfl.data(), defFfl.size());
			return !outCreateIdHex.empty();
		}
		return false;
	}

	bool IsSystemDataMiiSlotMatchingClass(uint32_t miiSlot, uint8_t expectedClass) noexcept
	{
		const uint8_t* sysBuf = nullptr;
		size_t sysLen = 0u;
		if (!ResolveLiveSystemDataBuffer(sysBuf, sysLen))
			return (miiSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots);
		return ForGloryOnline::Hygiene::IsSystemDataMiiEntryMatchingClass(sysBuf, sysLen, miiSlot, expectedClass);
	}

	uint32_t PopulateEntry92MiiFieldsFromSystemData(uint8_t* entry92,
	                                                uint32_t cssSlotIdx,
	                                                uint8_t fighterId,
	                                                uint32_t preferredMiiSlot,
	                                                uint32_t fallbackLiveMiiSlot,
	                                                bool allowCustomSize,
	                                                bool injectGuestMiiManager,
	                                                const smash4_online::CssMiiSpecialsOverride* cssSpecialsOverride) noexcept
	{
		if (fighterId < 1u || fighterId > 3u || !entry92)
			return ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;

		const uint8_t* sysBuf = nullptr;
		size_t sysLen = 0u;
		const bool hasSys = ResolveLiveSystemDataBuffer(sysBuf, sysLen);
		const uint32_t resolvedSlot = ForGloryOnline::Hygiene::ResolvePostMatchCssMiiSaveSlot(
			fighterId,
			preferredMiiSlot,
			fallbackLiveMiiSlot,
			[&](uint32_t candSlot, uint8_t expectedClass) noexcept {
				return hasSys
					? ForGloryOnline::Hygiene::IsSystemDataMiiEntryMatchingClass(sysBuf, sysLen, candSlot, expectedClass)
					: (candSlot < ForGloryOnline::Hygiene::kMaxValidMiiSaveSlots);
			});

		ForGloryOnline::Hygiene::CssMiiSelectionFields fields{};
		if (hasSys && ForGloryOnline::Hygiene::ExtractCssMiiSelectionFieldsFromSystemData(
		                  sysBuf, sysLen, fighterId, cssSlotIdx, resolvedSlot, fields))
		{
			// Trap 2 fix: preserve active live CSS Mii Specials override across Game 1 -> Game 2
			// CSS returns and slot re-commits whenever (fighterId, resolvedSlot) still matches.
			if (cssSpecialsOverride != nullptr &&
			    cssSpecialsOverride->is_authoritative_for(fighterId, resolvedSlot))
			{
				fields.specials = smash4_online::clamp_mii_specials(cssSpecialsOverride->specials);
			}
			ForGloryOnline::Hygiene::ApplyCssMiiSelectionFieldsToEntry92(entry92, fields);
			if (injectGuestMiiManager && cssSlotIdx < 8u)
			{
				smash4_online::CustomMiiSyncRecord rec{};
				std::array<uint8_t, 4> entrySpecials{ 0u, 0u, 0u, 0u };
				if (smash4_online::extract_mii_from_system_data_slot(
				        sysBuf, sysLen, resolvedSlot, rec, entrySpecials))
				{
					std::array<bool, 8> act{};
					std::array<uint8_t, 8> fids{};
					std::array<bool, 8> hasMii{};
					std::array<smash4_online::CustomMiiSyncRecord, 8> miis{};
					act[cssSlotIdx] = true;
					fids[cssSlotIdx] = fighterId;
					hasMii[cssSlotIdx] = true;
					miis[cssSlotIdx] = rec;
					(void)InjectGuestMiiManagerSlots(act, fids, hasMii, miis, allowCustomSize);
				}
			}
			return resolvedSlot;
		}

		// Fallback when SaveData is unreadable: stamp specials override (if authoritative),
		// slotId (+0x3C), and resolved Mii slot (+0x40).
		if (cssSpecialsOverride != nullptr &&
		    cssSpecialsOverride->is_authoritative_for(fighterId, resolvedSlot))
		{
			const auto clamped = smash4_online::clamp_mii_specials(cssSpecialsOverride->specials);
			for (size_t i = 0u; i < 4u; ++i)
				entry92[0x0Cu + i] = clamped[i];
		}
		const uint32_t slotId = (cssSlotIdx < 4u) ? cssSlotIdx : 0xFFu;
		entry92[0x3Cu] = static_cast<uint8_t>((slotId >> 24u) & 0xFFu);
		entry92[0x3Du] = static_cast<uint8_t>((slotId >> 16u) & 0xFFu);
		entry92[0x3Eu] = static_cast<uint8_t>((slotId >> 8u) & 0xFFu);
		entry92[0x3Fu] = static_cast<uint8_t>(slotId & 0xFFu);
		entry92[0x40u] = static_cast<uint8_t>((resolvedSlot >> 24u) & 0xFFu);
		entry92[0x41u] = static_cast<uint8_t>((resolvedSlot >> 16u) & 0xFFu);
		entry92[0x42u] = static_cast<uint8_t>((resolvedSlot >> 8u) & 0xFFu);
		entry92[0x43u] = static_cast<uint8_t>(resolvedSlot & 0xFFu);
		return resolvedSlot;
	}

	uint32_t RestoreCustomMiiToGuestCssSlot(uint32_t cssSlotIdx,
	                                        uint8_t fighterId,
	                                        uint32_t rememberedMiiSlot,
	                                        bool allowCustomSize,
	                                        bool injectGuestMiiManager,
	                                        const smash4_online::CssMiiSpecialsOverride* cssSpecialsOverride) noexcept
	{
		if (cssSlotIdx >= 8u || fighterId < 1u || fighterId > 3u)
			return ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
		const uint32_t selVa = smash4_online::guest_layout::kAddrLocalCssBlock +
		                       cssSlotIdx * static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssSlotStride) +
		                       static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssFighterSelOff);
		if (!memory_isAddressRangeAccessible(selVa, 0x44u))
			return ForGloryOnline::Hygiene::kInvalidMiiSaveSlot;
		uint8_t* entry92 = reinterpret_cast<uint8_t*>(memory_getPointerFromVirtualOffset(selVa));
		const uint32_t liveMiiSlot =
			(static_cast<uint32_t>(entry92[0x40u]) << 24u) |
			(static_cast<uint32_t>(entry92[0x41u]) << 16u) |
			(static_cast<uint32_t>(entry92[0x42u]) << 8u) |
			static_cast<uint32_t>(entry92[0x43u]);
		Rollback::EnsureWritable(entry92, 0x44u);
		return PopulateEntry92MiiFieldsFromSystemData(
			entry92, cssSlotIdx, fighterId, rememberedMiiSlot, liveMiiSlot,
			allowCustomSize, injectGuestMiiManager, cssSpecialsOverride);
	}
} // namespace ForGloryOnline::Extensions
