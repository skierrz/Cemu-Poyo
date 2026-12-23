#pragma once

// Thin, self-contained Cemu-Poyo host adapters implementing smash4_online::IVfsHost
// and smash4_online::IOverlayHost for shared libs/smash4_online plugins
// (including smash4_online::plugins::RankedSssPlugin).
//
// Design invariants:
//   - Zero edits to protected G2.1 upstream Cemu core paths.
//   - CemuVfsHost reads Cemu's mounted game + graphic-pack / SDCafiine mod overlays
//     via existing fsc_open/fsc_readFile APIs (FSC_PRIORITY_MAX) and bridges GX2
//     tiled surfaces onto existing LatteAddrLib coordinate math.
//   - CemuOverlayHost enforces Cemu's two-phase Vulkan-safe texture contract:
//       * create_rgba_texture() is permitted STRICTLY inside BeginPreparePhase()..EndPreparePhase()
//         (outside any active Vulkan/ImGui render pass).
//       * destroy_texture() outside Prepare/Release phases is queued into a deferred
//         deletion list drained safely on the next render-thread Prepare/Release call.
//       * draw_textured_quad / draw_filled_rect / draw_rect_outline / draw_text submit
//         onto ImDrawList STRICTLY inside BeginRenderPhase()..EndRenderPhase().
//   - Both classes accept optional injectable backend function tables so headless unit
//     tests can verify path sanitization, GX2 parameter guards, two-phase Vulkan
//     sequencing, and ImGui AddImage quad submission without a live GPU or Wii U title.

#include "smash4_online/host.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

struct ImDrawList;

namespace ForGloryOnline::HostAdapter
{
	// Validates and normalizes a Wii U VFS path for safe read-only access.
	// - Rejects empty paths, embedded NUL, control characters, and ".." traversal segments.
	// - Normalizes backslashes to forward slashes and collapses repeated slashes.
	// - Preserves absolute "/vol/..." paths; prefixes relative paths with "/vol/content/".
	bool NormalizeAndValidateVfsPath(std::string_view rawPath, std::string& outPath);

	// Validates Gx2DetileParams dimensions, bpp, tile mode, and buffer sizes (fail-closed).
	bool ValidateGx2DetileParams(const smash4_online::Gx2DetileParams& params,
	                             const uint8_t* tiledData,
	                             size_t tiledBytes,
	                             uint8_t* outLinear,
	                             size_t outLinearBytes,
	                             uint32_t& outEffPitch,
	                             uint32_t& outAlignedHeight,
	                             uint32_t& outElemBytes) noexcept;

	// Extracts Wii U Latte pipe/bank swizzle fields from GX2 surface swizzle register value.
	inline constexpr uint32_t ExtractLattePipeSwizzle(uint32_t swizzle) noexcept
	{
		return (swizzle >> 8u) & 1u;
	}

	inline constexpr uint32_t ExtractLatteBankSwizzle(uint32_t swizzle) noexcept
	{
		return (swizzle >> 9u) & 3u;
	}

	// Converts straight 0xRRGGBBAA color packing to ImGui ABGR (IM_COL32) packing.
	inline constexpr uint32_t RgbaToImU32(uint32_t rgba) noexcept
	{
		const uint32_t r = (rgba >> 24u) & 0xFFu;
		const uint32_t g = (rgba >> 16u) & 0xFFu;
		const uint32_t b = (rgba >> 8u) & 0xFFu;
		const uint32_t a = rgba & 0xFFu;
		return (a << 24u) | (b << 16u) | (g << 8u) | r;
	}

	// Optional injectable backend ops for CemuVfsHost (defaults to live Cemu FSC + LatteAddrLib).
	struct VfsBackendOps
	{
		bool (*readWhole)(void* user, std::string_view normalizedVfsPath,
		                  std::vector<uint8_t>& out, size_t maxBytes) = nullptr;
		bool (*readSlice)(void* user, std::string_view normalizedVfsPath,
		                  uint64_t offset, uint32_t size, std::vector<uint8_t>& out) = nullptr;
		bool (*detileGx2)(void* user, const smash4_online::Gx2DetileParams& params,
		                  const uint8_t* tiledData, size_t tiledBytes,
		                  uint8_t* outLinear, size_t outLinearBytes) noexcept = nullptr;
		void* user = nullptr;
	};

	class CemuVfsHost final : public smash4_online::IVfsHost
	{
	public:
		static constexpr size_t kMaxReadWholeBytes = 64u << 20; // 64 MiB safety ceiling

		CemuVfsHost() = default;
		explicit CemuVfsHost(VfsBackendOps customOps) noexcept
			: m_ops(customOps)
		{
		}

		// Binds this instance to Cemu's live FSC VFS and LatteAddrLib GX2 detiler.
		// Implemented in ForGlorySmash4HostAdapter.cpp (compiled in CemuCafe).
		void BindCemuRuntimeDefaults() noexcept;

		void SetBackendOps(VfsBackendOps ops) noexcept { m_ops = ops; }

		void ConfigurePaths(std::filesystem::path onlineDir,
		                    std::filesystem::path replayDir = {},
		                    std::filesystem::path fontAssetsDir = {});

		// ---- smash4_online::IVfsHost ----
		bool read_whole(std::string_view vfs_path,
		                std::vector<uint8_t>& out,
		                size_t max_bytes = kMaxReadWholeBytes) const override;

		bool read_slice(std::string_view vfs_path,
		                uint64_t offset,
		                uint32_t size,
		                std::vector<uint8_t>& out) const override;

		bool detile_gx2_surface(const smash4_online::Gx2DetileParams& params,
		                        const uint8_t* tiled_data,
		                        size_t tiled_bytes,
		                        uint8_t* out_linear,
		                        size_t out_linear_bytes) const noexcept override;

		std::filesystem::path online_dir() const override;
		std::filesystem::path replay_dir() const override;
		std::filesystem::path font_assets_dir() const override;
		void set_save_sandbox(bool active) noexcept override;

		bool IsSaveSandboxActive() const noexcept
		{
			return m_saveSandboxActive.load(std::memory_order_acquire);
		}

	private:
		VfsBackendOps m_ops{};
		mutable std::mutex m_pathMtx;
		std::filesystem::path m_onlineDir;
		std::filesystem::path m_replayDir;
		std::filesystem::path m_fontAssetsDir;
		std::atomic<bool> m_saveSandboxActive{ false };
	};

	// Optional injectable GPU texture ops for CemuOverlayHost (defaults to live g_renderer).
	struct OverlayGpuOps
	{
		smash4_online::OverlayTextureId (*createRgbaTexture)(
			void* user, uint32_t width, uint32_t height, const uint8_t* straightRgba8) = nullptr;
		void (*destroyTexture)(void* user, smash4_online::OverlayTextureId tex) = nullptr;
		void* user = nullptr;
	};

	enum class OverlayPhase : uint8_t
	{
		Idle = 0,
		Prepare = 1, // Outside Vulkan render pass (texture upload/delete permitted)
		Render = 2,  // Inside ImGui/Vulkan render pass (draw submission only; ZERO create/delete)
	};

	class CemuOverlayHost final : public smash4_online::IOverlayHost
	{
	public:
		static constexpr uint32_t kMaxTextureDim = 4096u;

		CemuOverlayHost() = default;
		explicit CemuOverlayHost(OverlayGpuOps customOps) noexcept
			: m_ops(customOps)
		{
		}

		// Binds this instance to Cemu's live g_renderer (VulkanRenderer / OpenGLRenderer).
		// Implemented in ForGlorySmash4HostAdapter.cpp (compiled in CemuCafe).
		void BindCemuRuntimeDefaults() noexcept;

		void SetGpuOps(OverlayGpuOps ops) noexcept { m_ops = ops; }

		// Two-phase Vulkan-safe render-thread framing.
		void BeginPreparePhase();
		void EndPreparePhase() noexcept;

		void BeginRenderPhase(ImDrawList* bgList, ImDrawList* fgList) noexcept;
		void EndRenderPhase() noexcept;

		struct ScopedPreparePhase
		{
			CemuOverlayHost& host;
			explicit ScopedPreparePhase(CemuOverlayHost& h) : host(h) { host.BeginPreparePhase(); }
			~ScopedPreparePhase() noexcept { host.EndPreparePhase(); }
			ScopedPreparePhase(const ScopedPreparePhase&) = delete;
			ScopedPreparePhase& operator=(const ScopedPreparePhase&) = delete;
		};

		struct ScopedRenderPhase
		{
			CemuOverlayHost& host;
			ScopedRenderPhase(CemuOverlayHost& h, ImDrawList* bgList, ImDrawList* fgList) noexcept
				: host(h)
			{
				host.BeginRenderPhase(bgList, fgList);
			}
			~ScopedRenderPhase() noexcept { host.EndRenderPhase(); }
			ScopedRenderPhase(const ScopedRenderPhase&) = delete;
			ScopedRenderPhase& operator=(const ScopedRenderPhase&) = delete;
		};

		// Thread-safe shutdown hook (callable from CPU thread): schedules all tracked live
		// textures for deferred deletion on the next render-thread Prepare/Release call.
		void RequestDeferredReleaseAll();

		// Render-thread GPU teardown (callable strictly outside active Vulkan render pass).
		void ReleaseAllGpuResources();

		void SetHostMenuCapturesInput(bool captures) noexcept
		{
			m_hostMenuCapturesInput.store(captures, std::memory_order_release);
		}

		// ---- smash4_online::IOverlayHost ----
		smash4_online::OverlayTextureId create_rgba_texture(
			uint32_t width, uint32_t height, const uint8_t* straight_rgba8) override;

		void destroy_texture(smash4_online::OverlayTextureId tex) override;

		bool host_menu_captures_input() const noexcept override
		{
			return m_hostMenuCapturesInput.load(std::memory_order_acquire);
		}

		void draw_textured_quad(smash4_online::OverlayTextureId tex,
		                        float x,
		                        float y,
		                        float w,
		                        float h,
		                        uint32_t tint_rgba = 0xFFFFFFFFu,
		                        smash4_online::OverlayLayer layer = smash4_online::OverlayLayer::kForeground) override;

		void draw_filled_rect(float x,
		                      float y,
		                      float w,
		                      float h,
		                      uint32_t fill_rgba,
		                      float rounding = 0.0f,
		                      smash4_online::OverlayLayer layer = smash4_online::OverlayLayer::kForeground) override;

		void draw_rect_outline(float x,
		                       float y,
		                       float w,
		                       float h,
		                       uint32_t stroke_rgba,
		                       float thickness = 1.5f,
		                       float rounding = 0.0f,
		                       smash4_online::OverlayLayer layer = smash4_online::OverlayLayer::kForeground) override;

		void draw_text(float x,
		               float y,
		               std::string_view text,
		               float font_size_px,
		               uint32_t text_rgba,
		               smash4_online::OverlayLayer layer = smash4_online::OverlayLayer::kForeground) override;

		// ---- Diagnostics & contract verification counters ----
		OverlayPhase CurrentPhase() const noexcept
		{
			return static_cast<OverlayPhase>(m_phase.load(std::memory_order_acquire));
		}
		size_t LiveTextureCount() const;
		size_t DeferredDeleteCount() const;
		uint64_t RenderPassCreateRejects() const noexcept
		{
			return m_renderPassCreateRejects.load(std::memory_order_acquire);
		}
		uint64_t OutOfPhaseDrawRejects() const noexcept
		{
			return m_outOfPhaseDrawRejects.load(std::memory_order_acquire);
		}
		uint32_t DrawSubmissionsThisFrame() const noexcept
		{
			return m_drawSubmissionsThisFrame.load(std::memory_order_acquire);
		}

	private:
		void DrainDeferredDeletionsLocked(std::vector<smash4_online::OverlayTextureId>& toDestroy);
		ImDrawList* SelectDrawList(smash4_online::OverlayLayer layer) const noexcept;

		OverlayGpuOps m_ops{};
		std::atomic<uint8_t> m_phase{ static_cast<uint8_t>(OverlayPhase::Idle) };
		std::atomic<bool> m_hostMenuCapturesInput{ false };
		ImDrawList* m_bgList = nullptr;
		ImDrawList* m_fgList = nullptr;

		mutable std::mutex m_texMtx;
		std::unordered_set<smash4_online::OverlayTextureId> m_liveTextures;
		std::vector<smash4_online::OverlayTextureId> m_deferredDestroy;

		std::atomic<uint64_t> m_renderPassCreateRejects{ 0u };
		std::atomic<uint64_t> m_outOfPhaseDrawRejects{ 0u };
		std::atomic<uint32_t> m_drawSubmissionsThisFrame{ 0u };
	};

	// Inline pure helpers usable both by CemuCafe and standalone headless unit tests.
	inline bool NormalizeAndValidateVfsPathImpl(std::string_view rawPath, std::string& outPath)
	{
		outPath.clear();
		if (rawPath.empty() || rawPath.size() > 1024u)
			return false;
		std::string norm;
		norm.reserve(rawPath.size() + 16u);
		bool prevSlash = false;
		for (char c : rawPath)
		{
			const unsigned char uc = static_cast<unsigned char>(c);
			if (uc < 0x20u || uc == 0x7Fu)
				return false;
			if (c == '\\')
				c = '/';
			if (c == '/')
			{
				if (prevSlash)
					continue;
				prevSlash = true;
			}
			else
			{
				prevSlash = false;
			}
			norm.push_back(c);
		}
		if (norm.empty())
			return false;

		// Reject any ".." path traversal segment cleanly.
		size_t pos = 0u;
		while (pos < norm.size())
		{
			const size_t next = norm.find('/', pos);
			const size_t segLen = (next == std::string::npos) ? (norm.size() - pos) : (next - pos);
			if (segLen == 2u && norm[pos] == '.' && norm[pos + 1u] == '.')
				return false;
			if (next == std::string::npos)
				break;
			pos = next + 1u;
		}

		if (norm[0] != '/')
		{
			outPath = "/vol/content/" + norm;
			return true;
		}
		if (norm.rfind("/vol/", 0) != 0)
			return false;
		outPath = std::move(norm);
		return true;
	}

	inline bool ValidateGx2DetileParamsImpl(const smash4_online::Gx2DetileParams& params,
	                                        const uint8_t* tiledData,
	                                        size_t tiledBytes,
	                                        uint8_t* outLinear,
	                                        size_t outLinearBytes,
	                                        uint32_t& outEffPitch,
	                                        uint32_t& outAlignedHeight,
	                                        uint32_t& outElemBytes) noexcept
	{
		outEffPitch = 0u;
		outAlignedHeight = 0u;
		outElemBytes = 0u;
		if (!tiledData || !outLinear || tiledBytes == 0u || outLinearBytes == 0u)
			return false;
		if (params.width_elems == 0u || params.height_elems == 0u ||
		    params.width_elems > 8192u || params.height_elems > 8192u)
			return false;
		if (params.tile_mode > 16u)
			return false;
		if (params.bpp != 8u && params.bpp != 16u && params.bpp != 32u &&
		    params.bpp != 64u && params.bpp != 128u)
			return false;

		const uint32_t elemBytes = params.bpp / 8u;
		const uint32_t effPitch = (params.pitch_elems >= params.width_elems)
			? params.pitch_elems
			: params.width_elems;
		const uint32_t alignedH = (params.aligned_height_elems >= params.height_elems)
			? params.aligned_height_elems
			: params.height_elems;
		if (effPitch > 8192u || alignedH > 8192u)
			return false;

		const uint64_t dstNeeded =
			static_cast<uint64_t>(params.width_elems) *
			static_cast<uint64_t>(params.height_elems) *
			static_cast<uint64_t>(elemBytes);
		if (dstNeeded == 0ull || dstNeeded > static_cast<uint64_t>(outLinearBytes))
			return false;

		outEffPitch = effPitch;
		outAlignedHeight = alignedH;
		outElemBytes = elemBytes;
		return true;
	}
} // namespace ForGloryOnline::HostAdapter
