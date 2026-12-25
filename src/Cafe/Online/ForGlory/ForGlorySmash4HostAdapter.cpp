#include "Cafe/Online/ForGlory/ForGlorySmash4HostAdapter.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"

#if !defined(FORGLORY_HOST_ADAPTER_STANDALONE)
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/HW/Latte/LatteAddrLib/LatteAddrLib.h"
#include "Cafe/HW/Latte/Renderer/Renderer.h"
#include "config/ActiveSettings.h"
#endif

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace ForGloryOnline::HostAdapter
{
	namespace
	{
		bool IsFiniteCoord(float v) noexcept
		{
			return std::isfinite(v) && v >= -65536.0f && v <= 65536.0f;
		}

		bool CopyLinearGx2(uint32_t widthElems,
		                   uint32_t heightElems,
		                   uint32_t effPitch,
		                   uint32_t elemBytes,
		                   const uint8_t* tiledData,
		                   size_t tiledBytes,
		                   uint8_t* outLinear,
		                   size_t outLinearBytes) noexcept
		{
			const uint64_t dstRowBytes = static_cast<uint64_t>(widthElems) * elemBytes;
			const uint64_t srcRowBytes = static_cast<uint64_t>(effPitch) * elemBytes;
			const uint64_t dstTotal = dstRowBytes * heightElems;
			const uint64_t srcTotal = srcRowBytes * heightElems;
			if (dstTotal > static_cast<uint64_t>(outLinearBytes))
				return false;
			if (srcTotal <= static_cast<uint64_t>(tiledBytes))
			{
				for (uint32_t y = 0u; y < heightElems; ++y)
				{
					std::memcpy(outLinear + static_cast<size_t>(y) * static_cast<size_t>(dstRowBytes),
					            tiledData + static_cast<size_t>(y) * static_cast<size_t>(srcRowBytes),
					            static_cast<size_t>(dstRowBytes));
				}
				return true;
			}
			if (dstTotal <= static_cast<uint64_t>(tiledBytes))
			{
				std::memcpy(outLinear, tiledData, static_cast<size_t>(dstTotal));
				return true;
			}
			return false;
		}

#if !defined(FORGLORY_HOST_ADAPTER_STANDALONE)
		bool CemuFscReadWhole(void*, std::string_view normalizedVfsPath,
		                      std::vector<uint8_t>& out, size_t maxBytes)
		{
			out.clear();
			const std::string pathStr(normalizedVfsPath);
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

		bool CemuFscReadSlice(void*, std::string_view normalizedVfsPath,
		                      uint64_t offset, uint32_t size, std::vector<uint8_t>& out)
		{
			out.clear();
			const std::string pathStr(normalizedVfsPath);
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
			if (offset > fileSize || static_cast<uint64_t>(size) > (fileSize - offset))
			{
				fsc_close(f);
				return false;
			}
			if (size == 0u)
			{
				fsc_close(f);
				return true;
			}
			f->fscSetSeek(offset);
			out.resize(size);
			uint32_t got = 0u;
			while (got < size)
			{
				const uint32_t step = std::min<uint32_t>(size - got, 32u * 1024u * 1024u);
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

		bool CemuLatteDetileGx2(void*,
		                        const smash4_online::Gx2DetileParams& params,
		                        const uint8_t* tiledData,
		                        size_t tiledBytes,
		                        uint8_t* outLinear,
		                        size_t outLinearBytes) noexcept
		{
			uint32_t effPitch = 0u;
			uint32_t alignedH = 0u;
			uint32_t elemBytes = 0u;
			if (!ValidateGx2DetileParams(params, tiledData, tiledBytes, outLinear, outLinearBytes,
			                             effPitch, alignedH, elemBytes))
			{
				return false;
			}

			// Linear tile modes (0 = LINEAR_GENERAL, 1 = LINEAR_ALIGNED, 16 = LINEAR_SPECIAL).
			if (params.tile_mode <= 1u || params.tile_mode == 16u)
			{
				return CopyLinearGx2(params.width_elems, params.height_elems, effPitch, elemBytes,
				                     tiledData, tiledBytes, outLinear, outLinearBytes);
			}

			const auto hwTileMode = static_cast<Latte::E_HWTILEMODE>(params.tile_mode);
			const uint32_t pipeSwizzle = ExtractLattePipeSwizzle(params.swizzle);
			const uint32_t bankSwizzle = ExtractLatteBankSwizzle(params.swizzle);
			const size_t dstRowBytes = static_cast<size_t>(params.width_elems) * elemBytes;

			// 1D micro-tiled modes (2 = 1D_TILED_THIN1, 3 = 1D_TILED_THICK).
			if (hwTileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THIN1 ||
			    hwTileMode == Latte::E_HWTILEMODE::TM_1D_TILED_THICK)
			{
				if (effPitch < 8u)
					return false;
				for (uint32_t y = 0u; y < params.height_elems; ++y)
				{
					uint8_t* dstRow = outLinear + static_cast<size_t>(y) * dstRowBytes;
					for (uint32_t x = 0u; x < params.width_elems; ++x)
					{
						const uint32_t srcOff = LatteAddrLib::ComputeSurfaceAddrFromCoordMicroTiled(
							x, y, 0u, params.bpp, effPitch, alignedH, hwTileMode, false);
						if (static_cast<uint64_t>(srcOff) + elemBytes > static_cast<uint64_t>(tiledBytes))
							return false;
						std::memcpy(dstRow + static_cast<size_t>(x) * elemBytes,
						            tiledData + srcOff,
						            elemBytes);
					}
				}
				return true;
			}

			// Macro-tiled modes (4..15).
			// Guard against degenerate zero macroTilePitch/macroTileHeight divisions inside AddrLib.
			const uint32_t minMacroPitch =
				(hwTileMode == Latte::E_HWTILEMODE::TM_2D_TILED_THIN4 ||
				 hwTileMode == Latte::E_HWTILEMODE::TM_2B_TILED_THIN4)
					? 8u
					: ((hwTileMode == Latte::E_HWTILEMODE::TM_2D_TILED_THIN2 ||
					    hwTileMode == Latte::E_HWTILEMODE::TM_2B_TILED_THIN2)
						   ? 16u
						   : 32u);
			if (effPitch < minMacroPitch)
				return false;

			LatteAddrLib::CachedSurfaceAddrInfo cachedInfo{};
			LatteAddrLib::SetupCachedSurfaceAddrInfo(
				&cachedInfo,
				0u, // slice
				0u, // sample
				params.bpp,
				effPitch,
				alignedH,
				1u, // depth
				1u, // numSamples
				hwTileMode,
				0,  // isDepth
				pipeSwizzle,
				bankSwizzle);
			if (Latte::TM_IsBankSwapped(hwTileMode) && cachedInfo.bankSwapWidth == 0u)
				return false;

			const bool fastTm04 = (hwTileMode == Latte::E_HWTILEMODE::TM_2D_TILED_THIN1);
			for (uint32_t y = 0u; y < params.height_elems; ++y)
			{
				uint8_t* dstRow = outLinear + static_cast<size_t>(y) * dstRowBytes;
				for (uint32_t x = 0u; x < params.width_elems; ++x)
				{
					const uint32_t srcOff = fastTm04
						? LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached_tm04_sample1(x, y, &cachedInfo)
						: LatteAddrLib::ComputeSurfaceAddrFromCoordMacroTiledCached(x, y, &cachedInfo);
					if (static_cast<uint64_t>(srcOff) + elemBytes > static_cast<uint64_t>(tiledBytes))
						return false;
					std::memcpy(dstRow + static_cast<size_t>(x) * elemBytes,
					            tiledData + srcOff,
					            elemBytes);
				}
			}
			return true;
		}

		smash4_online::OverlayTextureId CemuRendererCreateRgbaTexture(
			void*, uint32_t width, uint32_t height, const uint8_t* straightRgba8)
		{
			if (!g_renderer || !straightRgba8 || width == 0u || height == 0u)
				return nullptr;
			const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
			std::vector<uint8> rgba(straightRgba8, straightRgba8 + bytes);
			return reinterpret_cast<smash4_online::OverlayTextureId>(
				g_renderer->GenerateTextureRGBA(rgba, Vector2i{ static_cast<int>(width), static_cast<int>(height) }));
		}

		void CemuRendererDestroyTexture(void*, smash4_online::OverlayTextureId tex)
		{
			if (!tex || !g_renderer)
				return;
			g_renderer->DeleteTexture(reinterpret_cast<ImTextureID>(tex));
		}
#endif
	} // namespace

	bool NormalizeAndValidateVfsPath(std::string_view rawPath, std::string& outPath)
	{
		return NormalizeAndValidateVfsPathImpl(rawPath, outPath);
	}

	bool ValidateGx2DetileParams(const smash4_online::Gx2DetileParams& params,
	                             const uint8_t* tiledData,
	                             size_t tiledBytes,
	                             uint8_t* outLinear,
	                             size_t outLinearBytes,
	                             uint32_t& outEffPitch,
	                             uint32_t& outAlignedHeight,
	                             uint32_t& outElemBytes) noexcept
	{
		return ValidateGx2DetileParamsImpl(
			params, tiledData, tiledBytes, outLinear, outLinearBytes,
			outEffPitch, outAlignedHeight, outElemBytes);
	}

	// ---- CemuVfsHost ----
	void CemuVfsHost::BindCemuRuntimeDefaults() noexcept
	{
#if !defined(FORGLORY_HOST_ADAPTER_STANDALONE)
		m_ops.readWhole = &CemuFscReadWhole;
		m_ops.readSlice = &CemuFscReadSlice;
		m_ops.detileGx2 = &CemuLatteDetileGx2;
		m_ops.user = nullptr;
#endif
	}

	void CemuVfsHost::ConfigurePaths(std::filesystem::path onlineDir,
	                                 std::filesystem::path replayDir,
	                                 std::filesystem::path fontAssetsDir)
	{
		std::lock_guard lk(m_pathMtx);
		m_onlineDir = std::move(onlineDir);
		const char* envReplayDir = std::getenv("FORGLORY_REPLAY_DIR");
		if (!envReplayDir || !envReplayDir[0])
			envReplayDir = std::getenv("SM4SHNET_REPLAY_DIR");
		m_replayDir = ForGloryOnline::Hygiene::ResolveReplayDirectory(
			m_onlineDir, replayDir, envReplayDir);

		if (!fontAssetsDir.empty())
		{
			m_fontAssetsDir = std::move(fontAssetsDir);
		}
		else
		{
#if !defined(FORGLORY_HOST_ADAPTER_STANDALONE)
			m_fontAssetsDir = ActiveSettings::GetUserDataPath("4glory/fonts");
#else
			m_fontAssetsDir.clear();
#endif
		}
	}

	bool CemuVfsHost::read_whole(std::string_view vfs_path,
	                             std::vector<uint8_t>& out,
	                             size_t max_bytes) const
	{
		out.clear();
		if (max_bytes == 0u || max_bytes > kMaxReadWholeBytes || !m_ops.readWhole)
			return false;
		std::string normalized;
		if (!NormalizeAndValidateVfsPath(vfs_path, normalized))
			return false;
		return m_ops.readWhole(m_ops.user, normalized, out, max_bytes);
	}

	bool CemuVfsHost::read_slice(std::string_view vfs_path,
	                             uint64_t offset,
	                             uint32_t size,
	                             std::vector<uint8_t>& out) const
	{
		out.clear();
		if (!m_ops.readSlice)
			return false;
		if (offset > (UINT64_MAX - static_cast<uint64_t>(size)))
			return false;
		std::string normalized;
		if (!NormalizeAndValidateVfsPath(vfs_path, normalized))
			return false;
		return m_ops.readSlice(m_ops.user, normalized, offset, size, out);
	}

	bool CemuVfsHost::detile_gx2_surface(const smash4_online::Gx2DetileParams& params,
	                                     const uint8_t* tiled_data,
	                                     size_t tiled_bytes,
	                                     uint8_t* out_linear,
	                                     size_t out_linear_bytes) const noexcept
	{
		uint32_t effPitch = 0u;
		uint32_t alignedH = 0u;
		uint32_t elemBytes = 0u;
		if (!ValidateGx2DetileParams(params, tiled_data, tiled_bytes, out_linear, out_linear_bytes,
		                             effPitch, alignedH, elemBytes))
		{
			return false;
		}
		if (m_ops.detileGx2)
			return m_ops.detileGx2(m_ops.user, params, tiled_data, tiled_bytes, out_linear, out_linear_bytes);
		// Standalone linear fallback when no custom detile hook is bound.
		if (params.tile_mode <= 1u || params.tile_mode == 16u)
		{
			return CopyLinearGx2(params.width_elems, params.height_elems, effPitch, elemBytes,
			                     tiled_data, tiled_bytes, out_linear, out_linear_bytes);
		}
		return false;
	}

	std::filesystem::path CemuVfsHost::online_dir() const
	{
		std::lock_guard lk(m_pathMtx);
		return m_onlineDir;
	}

	std::filesystem::path CemuVfsHost::replay_dir() const
	{
		std::lock_guard lk(m_pathMtx);
		return m_replayDir;
	}

	std::filesystem::path CemuVfsHost::font_assets_dir() const
	{
		std::lock_guard lk(m_pathMtx);
		return m_fontAssetsDir;
	}

	void CemuVfsHost::set_save_sandbox(bool active) noexcept
	{
		m_saveSandboxActive.store(active, std::memory_order_release);
	}

	// ---- CemuOverlayHost ----
	void CemuOverlayHost::BindCemuRuntimeDefaults() noexcept
	{
#if !defined(FORGLORY_HOST_ADAPTER_STANDALONE)
		m_ops.createRgbaTexture = &CemuRendererCreateRgbaTexture;
		m_ops.destroyTexture = &CemuRendererDestroyTexture;
		m_ops.user = nullptr;
#endif
	}

	void CemuOverlayHost::DrainDeferredDeletionsLocked(std::vector<smash4_online::OverlayTextureId>& toDestroy)
	{
		toDestroy.swap(m_deferredDestroy);
		for (auto tex : toDestroy)
			m_liveTextures.erase(tex);
	}

	void CemuOverlayHost::BeginPreparePhase()
	{
		m_phase.store(static_cast<uint8_t>(OverlayPhase::Prepare), std::memory_order_release);
		std::vector<smash4_online::OverlayTextureId> toDestroy;
		{
			std::lock_guard lk(m_texMtx);
			DrainDeferredDeletionsLocked(toDestroy);
		}
		if (m_ops.destroyTexture)
		{
			for (auto tex : toDestroy)
			{
				if (tex)
					m_ops.destroyTexture(m_ops.user, tex);
			}
		}
	}

	void CemuOverlayHost::EndPreparePhase() noexcept
	{
		m_phase.store(static_cast<uint8_t>(OverlayPhase::Idle), std::memory_order_release);
	}

	void CemuOverlayHost::BeginRenderPhase(ImDrawList* bgList, ImDrawList* fgList) noexcept
	{
		m_bgList = bgList;
		m_fgList = fgList;
		m_drawSubmissionsThisFrame.store(0u, std::memory_order_relaxed);
		m_phase.store(static_cast<uint8_t>(OverlayPhase::Render), std::memory_order_release);
	}

	void CemuOverlayHost::EndRenderPhase() noexcept
	{
		m_phase.store(static_cast<uint8_t>(OverlayPhase::Idle), std::memory_order_release);
		m_bgList = nullptr;
		m_fgList = nullptr;
	}

	void CemuOverlayHost::RequestDeferredReleaseAll()
	{
		std::lock_guard lk(m_texMtx);
		for (auto tex : m_liveTextures)
		{
			if (tex && std::find(m_deferredDestroy.begin(), m_deferredDestroy.end(), tex) == m_deferredDestroy.end())
				m_deferredDestroy.push_back(tex);
		}
		m_liveTextures.clear();
	}

	void CemuOverlayHost::ReleaseAllGpuResources()
	{
		// Must only be called on the render thread outside an active Vulkan render pass.
		std::vector<smash4_online::OverlayTextureId> toDestroy;
		{
			std::lock_guard lk(m_texMtx);
			toDestroy.swap(m_deferredDestroy);
			for (auto tex : m_liveTextures)
			{
				if (tex && std::find(toDestroy.begin(), toDestroy.end(), tex) == toDestroy.end())
					toDestroy.push_back(tex);
			}
			m_liveTextures.clear();
		}
		if (m_ops.destroyTexture)
		{
			for (auto tex : toDestroy)
			{
				if (tex)
					m_ops.destroyTexture(m_ops.user, tex);
			}
		}
	}

	smash4_online::OverlayTextureId CemuOverlayHost::create_rgba_texture(
		uint32_t width, uint32_t height, const uint8_t* straight_rgba8)
	{
		if (CurrentPhase() != OverlayPhase::Prepare)
		{
			m_renderPassCreateRejects.fetch_add(1u, std::memory_order_relaxed);
			return nullptr;
		}
		if (!m_ops.createRgbaTexture || !straight_rgba8 ||
		    width == 0u || height == 0u || width > kMaxTextureDim || height > kMaxTextureDim)
		{
			return nullptr;
		}
		smash4_online::OverlayTextureId tex =
			m_ops.createRgbaTexture(m_ops.user, width, height, straight_rgba8);
		if (tex)
		{
			std::lock_guard lk(m_texMtx);
			m_liveTextures.insert(tex);
		}
		return tex;
	}

	void CemuOverlayHost::destroy_texture(smash4_online::OverlayTextureId tex)
	{
		if (!tex)
			return;
		if (CurrentPhase() == OverlayPhase::Prepare)
		{
			{
				std::lock_guard lk(m_texMtx);
				m_liveTextures.erase(tex);
				m_deferredDestroy.erase(
					std::remove(m_deferredDestroy.begin(), m_deferredDestroy.end(), tex),
					m_deferredDestroy.end());
			}
			if (m_ops.destroyTexture)
				m_ops.destroyTexture(m_ops.user, tex);
			return;
		}

		// Outside Prepare phase (including inside Vulkan render pass or off-thread shutdown):
		// defer destruction strictly to the next render-thread Prepare / Release pass.
		std::lock_guard lk(m_texMtx);
		m_liveTextures.erase(tex);
		if (std::find(m_deferredDestroy.begin(), m_deferredDestroy.end(), tex) == m_deferredDestroy.end())
			m_deferredDestroy.push_back(tex);
	}

	ImDrawList* CemuOverlayHost::SelectDrawList(smash4_online::OverlayLayer layer) const noexcept
	{
		if (layer == smash4_online::OverlayLayer::kBackground)
			return m_bgList ? m_bgList : m_fgList;
		return m_fgList ? m_fgList : m_bgList;
	}

	void CemuOverlayHost::draw_textured_quad(smash4_online::OverlayTextureId tex,
	                                         float x,
	                                         float y,
	                                         float w,
	                                         float h,
	                                         uint32_t tint_rgba,
	                                         smash4_online::OverlayLayer layer)
	{
		if (CurrentPhase() != OverlayPhase::Render)
		{
			m_outOfPhaseDrawRejects.fetch_add(1u, std::memory_order_relaxed);
			return;
		}
		ImDrawList* dl = SelectDrawList(layer);
		if (!dl || !tex || !IsFiniteCoord(x) || !IsFiniteCoord(y) ||
		    !IsFiniteCoord(w) || !IsFiniteCoord(h) || w <= 0.0f || h <= 0.0f)
		{
			return;
		}
		dl->AddImage(
			reinterpret_cast<ImTextureID>(tex),
			ImVec2(x, y),
			ImVec2(x + w, y + h),
			ImVec2(0.0f, 0.0f),
			ImVec2(1.0f, 1.0f),
			RgbaToImU32(tint_rgba));
		m_drawSubmissionsThisFrame.fetch_add(1u, std::memory_order_relaxed);
	}

	void CemuOverlayHost::draw_filled_rect(float x,
	                                       float y,
	                                       float w,
	                                       float h,
	                                       uint32_t fill_rgba,
	                                       float rounding,
	                                       smash4_online::OverlayLayer layer)
	{
		if (CurrentPhase() != OverlayPhase::Render)
		{
			m_outOfPhaseDrawRejects.fetch_add(1u, std::memory_order_relaxed);
			return;
		}
		ImDrawList* dl = SelectDrawList(layer);
		if (!dl || !IsFiniteCoord(x) || !IsFiniteCoord(y) ||
		    !IsFiniteCoord(w) || !IsFiniteCoord(h) || w <= 0.0f || h <= 0.0f)
		{
			return;
		}
		const float safeRound = (std::isfinite(rounding) && rounding > 0.0f) ? rounding : 0.0f;
		dl->AddRectFilled(
			ImVec2(x, y),
			ImVec2(x + w, y + h),
			RgbaToImU32(fill_rgba),
			safeRound);
		m_drawSubmissionsThisFrame.fetch_add(1u, std::memory_order_relaxed);
	}

	void CemuOverlayHost::draw_rect_outline(float x,
	                                        float y,
	                                        float w,
	                                        float h,
	                                        uint32_t stroke_rgba,
	                                        float thickness,
	                                        float rounding,
	                                        smash4_online::OverlayLayer layer)
	{
		if (CurrentPhase() != OverlayPhase::Render)
		{
			m_outOfPhaseDrawRejects.fetch_add(1u, std::memory_order_relaxed);
			return;
		}
		ImDrawList* dl = SelectDrawList(layer);
		if (!dl || !IsFiniteCoord(x) || !IsFiniteCoord(y) ||
		    !IsFiniteCoord(w) || !IsFiniteCoord(h) || w <= 0.0f || h <= 0.0f)
		{
			return;
		}
		const float safeThick = (std::isfinite(thickness) && thickness > 0.0f) ? thickness : 1.0f;
		const float safeRound = (std::isfinite(rounding) && rounding > 0.0f) ? rounding : 0.0f;
		dl->AddRect(
			ImVec2(x, y),
			ImVec2(x + w, y + h),
			RgbaToImU32(stroke_rgba),
			safeRound,
			0,
			safeThick);
		m_drawSubmissionsThisFrame.fetch_add(1u, std::memory_order_relaxed);
	}

	void CemuOverlayHost::draw_text(float x,
	                                float y,
	                                std::string_view text,
	                                float font_size_px,
	                                uint32_t text_rgba,
	                                smash4_online::OverlayLayer layer)
	{
		if (CurrentPhase() != OverlayPhase::Render)
		{
			m_outOfPhaseDrawRejects.fetch_add(1u, std::memory_order_relaxed);
			return;
		}
		ImDrawList* dl = SelectDrawList(layer);
		if (!dl || text.empty() || !IsFiniteCoord(x) || !IsFiniteCoord(y))
			return;
		const float safeSize = (std::isfinite(font_size_px) && font_size_px > 0.0f)
			? std::clamp(font_size_px, 4.0f, 256.0f)
			: 16.0f;
		ImFont* font = ImGui::GetCurrentContext() ? ImGui::GetFont() : nullptr;
		if (font)
		{
			dl->AddText(font, safeSize, ImVec2(x, y), RgbaToImU32(text_rgba),
			            text.data(), text.data() + text.size());
		}
		else
		{
			dl->AddText(ImVec2(x, y), RgbaToImU32(text_rgba),
			            text.data(), text.data() + text.size());
		}
		m_drawSubmissionsThisFrame.fetch_add(1u, std::memory_order_relaxed);
	}

	size_t CemuOverlayHost::LiveTextureCount() const
	{
		std::lock_guard lk(m_texMtx);
		return m_liveTextures.size();
	}

	size_t CemuOverlayHost::DeferredDeleteCount() const
	{
		std::lock_guard lk(m_texMtx);
		return m_deferredDestroy.size();
	}
} // namespace ForGloryOnline::HostAdapter
