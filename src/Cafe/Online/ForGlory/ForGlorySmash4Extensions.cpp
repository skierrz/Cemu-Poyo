#include "Cafe/Online/ForGlory/ForGlorySmash4Extensions.h"

#include "Cafe/CafeSystem.h"
#include "Cafe/Filesystem/fsc.h"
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
#include "smash4_online/mii_sync.h"
#include "smash4_online/mii_trophy_ffl.h"
#include "smash4_online/plugins/mod_ruleset_plugin.h"
#include "smash4_online/plugins/ranked_sss_plugin.h"
#include "smash4_online/save_unlock_plugin.h"
#include "smash4_online/stage_strike_state.h"
#include "smash4_online/vfs_assets.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
			bool read_whole(std::string_view vfsPath, std::vector<uint8_t>& out, size_t maxBytes) const override
			{
				out.clear();
				if (vfsPath.empty() || maxBytes == 0u ||
				    vfsPath.find("..") != std::string_view::npos ||
				    vfsPath.find('\0') != std::string_view::npos)
				{
					return false;
				}
				const std::string pathStr(vfsPath);
				sint32 fscStatus = FSC_STATUS_UNDEFINED;
				FSCVirtualFile* f = fsc_open(
					pathStr.c_str(),
					FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION,
					&fscStatus,
					FSC_PRIORITY_MAX);
				if (!f)
					return false;
				if (!fsc_isFile(f))
				{
					fsc_close(f);
					return false;
				}
				const uint64_t fileSize = f->fscQueryValueU64(FSC_QUERY_SIZE);
				if (fileSize == 0u || fileSize > static_cast<uint64_t>(maxBytes))
				{
					fsc_close(f);
					return false;
				}
				out.resize(static_cast<size_t>(fileSize));
				uint64_t got = 0u;
				while (got < fileSize)
				{
					const uint32_t step = static_cast<uint32_t>(
						std::min<uint64_t>(fileSize - got, 32ull * 1024ull * 1024ull));
					const uint32_t n = fsc_readFile(f, out.data() + got, step);
					if (n == 0u)
					{
						out.clear();
						fsc_close(f);
						return false;
					}
					got += n;
				}
				fsc_close(f);
				return true;
			}

			bool read_slice(std::string_view vfsPath, uint64_t offset, uint32_t len, std::vector<uint8_t>& out) const override
			{
				out.clear();
				if (vfsPath.empty() ||
				    vfsPath.find("..") != std::string_view::npos ||
				    vfsPath.find('\0') != std::string_view::npos)
				{
					return false;
				}
				const std::string pathStr(vfsPath);
				sint32 fscStatus = FSC_STATUS_UNDEFINED;
				FSCVirtualFile* f = fsc_open(
					pathStr.c_str(),
					FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION,
					&fscStatus,
					FSC_PRIORITY_MAX);
				if (!f)
					return false;
				if (!fsc_isFile(f))
				{
					fsc_close(f);
					return false;
				}
				const uint64_t fileSize = f->fscQueryValueU64(FSC_QUERY_SIZE);
				if (offset > fileSize || static_cast<uint64_t>(len) > (fileSize - offset))
				{
					fsc_close(f);
					return false;
				}
				if (len == 0u)
				{
					fsc_close(f);
					return true;
				}
				f->fscSetSeek(offset);
				out.resize(len);
				uint32_t got = 0u;
				while (got < len)
				{
					const uint32_t step = std::min<uint32_t>(len - got, 32u * 1024u * 1024u);
					const uint32_t n = fsc_readFile(f, out.data() + got, step);
					if (n == 0u)
					{
						out.clear();
						fsc_close(f);
						return false;
					}
					got += n;
				}
				fsc_close(f);
				return true;
			}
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

		// Clean-room fallback for FFLGetAdditionalInfo (USA v304 0x0377DC00) when native FFLManager
		// (*(be32*)0x1044D348) is NULL (no Nintendo FFLRes*.dat in mlc01) and dataSource == 4 (BUFFER).
		// Delegates untouched to native nn_ffl whenever FFLManager != 0.
		smash4_online::HookAction HookFflGetAdditionalInfoFallback(smash4_online::GuestCallContext& ctx, void* user) noexcept
		{
			auto* host = static_cast<ExtensionsHost*>(user);
			if (!host || !ctx.gpr || ctx.gpr[4] != 4u)
				return smash4_online::HookAction::kRunOriginal;

			if (!host->mem().is_accessible(smash4_online::kAddrFflManagerPtr, 4u))
				return smash4_online::HookAction::kRunOriginal;
			const uint32_t fflMgr = host->mem().read_be32(smash4_online::kAddrFflManagerPtr);
			if (fflMgr != 0u)
				return smash4_online::HookAction::kRunOriginal;

			const uint32_t outVa = ctx.gpr[3];
			const uint32_t bufVa = ctx.gpr[5];
			const uint32_t idx = ctx.gpr[6] & 0xFFFFu;
			const uint64_t srcVa64 = static_cast<uint64_t>(bufVa) +
			                         static_cast<uint64_t>(idx) * static_cast<uint64_t>(smash4_online::kFflStoreDataSize);
			if (outVa == 0u || bufVa == 0u || srcVa64 > 0xFFFFFFFFull)
				return smash4_online::HookAction::kRunOriginal;

			std::array<uint8_t, smash4_online::kFflStoreDataSize> ffl{};
			if (!host->mem().read_bytes(static_cast<uint32_t>(srcVa64), ffl.data(), ffl.size()))
				return smash4_online::HookAction::kRunOriginal;

			std::array<uint8_t, smash4_online::kFflAdditionalInfoSize> info{};
			if (!smash4_online::decode_ffl_store_data_to_additional_info(ffl.data(), ffl.size(), info.data(), info.size()))
				return smash4_online::HookAction::kRunOriginal;

			if (!host->mem().write_bytes(outVa, info.data(), info.size()))
				return smash4_online::HookAction::kRunOriginal;

			ctx.gpr[3] = 0u; // FFL_RESULT_OK
			return smash4_online::HookAction::kReturn;
		}

		struct ExtensionsState
		{
			ExtensionsHost host;
			smash4_online::vfs_assets::VfsAssetCache vfsCache;
			smash4_online::plugins::SaveUnlockPlugin saveUnlock;
			smash4_online::plugins::ModRulesetPlugin modRuleset;
			smash4_online::plugins::RankedSssPlugin rankedSss;
			smash4_online::mii_trophy::MiiTrophyFflFallback miiTrophyFallback;
			CleanFflDbFscDevice cleanFflDbDevice;
			std::array<std::filesystem::path, 3> fflDbHostDirs{};
			std::vector<std::string> mountedFflDbPaths;

			std::atomic<bool> armed{ false };
			std::atomic<bool> pendingGpuRelease{ false };
			std::atomic<bool> hasNativeFflRes{ false };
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
				, miiTrophyFallback(host)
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
		{
			std::filesystem::path importedDir;
			auto importedMiis = ScanCustomMiisFromDirs(onlineDir, importedDir);
			const size_t importedCount = importedMiis.size();
			st.saveUnlock.set_imported_miis(std::move(importedMiis));
			if (importedCount > 0u)
			{
				cemuLog_log(LogType::Force,
					"[ForGlory:Ext] Auto-imported {} custom Mii file(s) from {}",
					importedCount, importedDir.string());
			}
		}
		st.modRuleset.set_before_sys_buf_write_callback([&st]() {
			(void)st.saveUnlock.capture_live_baseline_if_needed();
		});
		st.modRuleset.set_overlay_active_changed_callback([&st](bool active) {
			st.saveUnlock.set_mod_ruleset_overlay_active(active);
		});
		(void)st.modRuleset.install_hooks();
		const bool modRulesActive = st.modRuleset.resolve_from_host_context();
		st.saveUnlock.set_mod_ruleset_overlay_active(modRulesActive);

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

		// Install sig4-verified FFLGetAdditionalInfo (0x0377DC00) BYOF fallback hook (no-op when FFLManager != 0).
		if (st.host.verify_sig4(smash4_online::kVaFflGetAdditionalInfo, smash4_online::kSig4FflGetAdditionalInfo))
		{
			(void)st.host.register_hook(
				smash4_online::kVaFflGetAdditionalInfo,
				&HookFflGetAdditionalInfoFallback,
				&st.host,
				0u);
		}

		// Install game-native Smash 4 Trophy Mii FFL fallback (11 sig4-verified hooks strictly gated
		// on *(be32*)0x1044D348 == 0; yields untouched to native nn_ffl whenever NAND FFLRes*.dat exists).
		{
			std::string trophyErr;
			const bool trophyOk = st.miiTrophyFallback.install_hooks(&trophyErr);
			cemuLog_log(LogType::Force,
				"[ForGlory:Ext] MiiTrophyFFL fallback: armed={} detail={}",
				trophyOk ? 1 : 0,
				trophyOk ? "ready (3 official Trophy heads from /vol/content)" : trophyErr);
		}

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
		for (const auto& vfsDb : st.mountedFflDbPaths)
			(void)fsc_unmount(vfsDb, FSC_PRIORITY_PATCH);
		st.mountedFflDbPaths.clear();
		{
			std::lock_guard lk(st.rankedSssMtx);
			st.rankedSss.clear_strike_set();
			st.rankedSss.uninstall_hooks();
		}
		// Never call g_renderer->DeleteTexture() off the Vulkan render thread:
		// defer GPU texture release to ReleaseOverlayGpuResources() on the render thread.
		st.pendingGpuRelease.store(true, std::memory_order_release);
		st.miiTrophyFallback.shutdown();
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
		snapshotSpan(kMiiFightersProtectedSpan.start, kMiiFightersProtectedSpan.end);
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

	bool ReadLocalCssMii(uint32_t cssSlot,
	                     uint8_t fighterId,
	                     bool allowCustomSize,
	                     smash4_online::CustomMiiSyncRecord& outRecord,
	                     std::array<uint8_t, 4>& outSpecials) noexcept
	{
		outRecord = smash4_online::CustomMiiSyncRecord{};
		outSpecials = { 0u, 0u, 0u, 0u };
		if (fighterId < 1u || fighterId > 3u || cssSlot >= 8u)
			return false;
		const uint8_t expectedClass = static_cast<uint8_t>(fighterId - 1u);

		const uint32_t selBase = smash4_online::guest_layout::kAddrLocalCssBlock +
		                         cssSlot * static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssSlotStride) +
		                         static_cast<uint32_t>(smash4_online::guest_layout::kLocalCssFighterSelOff);
		uint32_t miiSlot = 0xFFFFFFFFu;
		if (memory_isAddressRangeAccessible(selBase + smash4_online::kCssSelCustomSpecialsOff, 4u))
		{
			const uint8_t* sp = reinterpret_cast<const uint8_t*>(
				memory_getPointerFromVirtualOffset(selBase + smash4_online::kCssSelCustomSpecialsOff));
			for (size_t i = 0u; i < 4u; ++i)
				outSpecials[i] = (sp[i] <= smash4_online::kMaxMiiSpecialIdx) ? sp[i] : 0u;
		}
		if (memory_isAddressRangeAccessible(selBase + smash4_online::kCssSelMiiSlotOff, 4u))
		{
			const uint8_t* p = reinterpret_cast<const uint8_t*>(
				memory_getPointerFromVirtualOffset(selBase + smash4_online::kCssSelMiiSlotOff));
			miiSlot = (static_cast<uint32_t>(p[0]) << 24u) |
			          (static_cast<uint32_t>(p[1]) << 16u) |
			          (static_cast<uint32_t>(p[2]) << 8u) |
			          static_cast<uint32_t>(p[3]);
		}

		// Try extracting from live SaveData Mii table if a valid slot is selected.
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
		if (miiSlot < smash4_online::kMiiFighterSlotCount &&
		    readBe32(smash4_online::plugins::save_layout::kSaveManagerPtrVa, saveMgr) &&
		    saveMgr >= 0x10000000u && readBe32(saveMgr, sysVa) && sysVa >= 0x10000000u &&
		    memory_isAddressRangeAccessible(sysVa, smash4_online::plugins::save_layout::kSystemDataSize))
		{
			const uint8_t* sysBuf = reinterpret_cast<const uint8_t*>(memory_getPointerFromVirtualOffset(sysVa));
			std::array<uint8_t, 4> entrySpecials{ 0u, 0u, 0u, 0u };
			smash4_online::CustomMiiSyncRecord rec{};
			if (smash4_online::extract_mii_from_system_data_slot(
			        sysBuf, smash4_online::plugins::save_layout::kSystemDataSize,
			        miiSlot, rec, entrySpecials) &&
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
		for (uint8_t slot = 0u; slot < 8u; ++slot)
		{
			if (!active[slot] || fighterIds[slot] < 1u || fighterIds[slot] > 3u)
				continue;
			const uint32_t idx = static_cast<uint32_t>(slot) + 1u;
			if (idx >= maxSlots)
				continue;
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
} // namespace ForGloryOnline::Extensions
