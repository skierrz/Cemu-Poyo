#include "Cafe/Online/Smash4/Smash4Theme.h"

#include "Cafe/Filesystem/fsc.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"
#include "Common/CafeString.h"
#include "config/ActiveSettings.h"
#include "imgui/imgui_extension.h"
#include "util/helpers/helpers.h"

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Smash4Theme
{
namespace
{
	// ---- Small binary helpers ----
	uint16_t ReadLE16(const uint8_t* p) noexcept { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
	int16_t ReadLES16(const uint8_t* p) noexcept { return static_cast<int16_t>(ReadLE16(p)); }
	uint32_t ReadLE32(const uint8_t* p) noexcept
	{
		return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
		       (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
	}
	uint16_t ReadBE16(const uint8_t* p) noexcept { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
	int16_t ReadBES16(const uint8_t* p) noexcept { return static_cast<int16_t>(ReadBE16(p)); }
	uint32_t ReadBE32(const uint8_t* p) noexcept
	{
		return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
		       (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
	}

	uint32_t LsCrc32(std::string_view s) noexcept
	{
		uint32_t c = 0;
		for (unsigned char b : s)
		{
			c ^= b;
			for (int i = 0; i < 8; ++i)
				c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
		}
		return c ^ 0xFFFFFFFFu;
	}

	bool InflateZlib(const uint8_t* src, size_t srcLen, size_t expectedSize, std::vector<uint8_t>& out)
	{
		if (srcLen < 2 || src[0] != 0x78)
			return false;
		out.resize(expectedSize > 0 ? expectedSize : srcLen * 4);
		z_stream zs{};
		zs.next_in = const_cast<Bytef*>(src);
		zs.avail_in = static_cast<uInt>(srcLen);
		if (inflateInit(&zs) != Z_OK)
			return false;
		int rc = Z_OK;
		for (;;)
		{
			if (zs.total_out >= out.size())
				out.resize(out.size() * 2 + 1024);
			zs.next_out = out.data() + zs.total_out;
			zs.avail_out = static_cast<uInt>(out.size() - zs.total_out);
			rc = inflate(&zs, Z_NO_FLUSH);
			if (rc == Z_STREAM_END)
				break;
			if (rc != Z_OK)
			{
				inflateEnd(&zs);
				return false;
			}
		}
		out.resize(zs.total_out);
		inflateEnd(&zs);
		return true;
	}

	bool ReadFscSlice(const char* path, uint32_t offset, uint32_t size, std::vector<uint8_t>& out)
	{
		sint32 status = FSC_STATUS_FILE_NOT_FOUND;
		FSCVirtualFile* f = fsc_open(path, FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION, &status);
		if (!f)
			return false;
		const uint32_t total = fsc_getFileSize(f);
		if (offset >= total || size > total - offset)
		{
			fsc_close(f);
			return false;
		}
		out.resize(size);
		fsc_setFileSeek(f, offset);
		const uint32_t got = fsc_readFile(f, out.data(), size);
		fsc_close(f);
		return got == size;
	}

	struct LsEntry
	{
		uint32_t offset = 0;
		uint32_t size = 0;
		uint16_t dtIndex = 0;
	};

	struct ResEntry
	{
		uint32_t offset = 0;
		uint32_t csize = 0;
		uint32_t dsize = 0;
	};

	// ---- Minimal GX2 TM4 deswizzler + BC4 (0x34) / BC5 (0x35) decoder for Smash 4 .nut fonts ----
	uint32_t PixelIdxMicro(uint32_t x, uint32_t y, uint32_t bpp) noexcept
	{
		if (bpp == 64)
			return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
			       (((x >> 1) & 1u) << 2) | ((y & 1u) << 1) | (x & 1u);
		if (bpp == 128)
			return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
			       (((x >> 1) & 1u) << 2) | ((x & 1u) << 1) | (y & 1u);
		return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
		       ((y & 1u) << 2) | (((x >> 1) & 1u) << 1) | (x & 1u);
	}

	void DecodeBcAlphaBlock(const uint8_t blk[8], uint8_t out[16]) noexcept
	{
		const int a0 = blk[0];
		const int a1 = blk[1];
		uint8_t lut[8];
		lut[0] = static_cast<uint8_t>(a0);
		lut[1] = static_cast<uint8_t>(a1);
		if (a0 > a1)
		{
			for (int i = 0; i < 6; ++i)
				lut[2 + i] = static_cast<uint8_t>(((6 - i) * a0 + (1 + i) * a1) / 7);
		}
		else
		{
			for (int i = 0; i < 4; ++i)
				lut[2 + i] = static_cast<uint8_t>(((4 - i) * a0 + (1 + i) * a1) / 5);
			lut[6] = 0;
			lut[7] = 255;
		}
		uint64_t bits = 0;
		for (int i = 0; i < 6; ++i)
			bits |= static_cast<uint64_t>(blk[2 + i]) << (8 * i);
		for (int i = 0; i < 16; ++i)
			out[i] = lut[(bits >> (3 * i)) & 7u];
	}

	struct DecodedImage
	{
		uint32_t w = 0;
		uint32_t h = 0;
		std::vector<uint8_t> rgba;
	};

	bool DecodeFontNut(const std::vector<uint8_t>& nut, bool stripOutlineToTintable, DecodedImage& out)
	{
		if (nut.size() < 0x80)
			return false;
		const uint32_t dataOff = 0x10u + ReadBE32(nut.data() + 0x10 + 8 * 4);
		const uint32_t gx2Off = 0x10u + ReadBE32(nut.data() + 0x10 + 10 * 4);
		if (gx2Off + 64 > nut.size() || dataOff >= nut.size())
			return false;
		const uint32_t w = ReadBE32(nut.data() + gx2Off + 1 * 4);
		const uint32_t h = ReadBE32(nut.data() + gx2Off + 2 * 4);
		const uint32_t fmt = ReadBE32(nut.data() + gx2Off + 5 * 4);
		const uint32_t imgSz = ReadBE32(nut.data() + gx2Off + 8 * 4);
		const uint32_t tileMode = ReadBE32(nut.data() + gx2Off + 12 * 4);
		const uint32_t swizzle = ReadBE32(nut.data() + gx2Off + 13 * 4);
		const uint32_t pitch = ReadBE32(nut.data() + gx2Off + 15 * 4);
		if (w == 0 || h == 0 || w > 8192 || h > 4096 || (fmt != 0x34u && fmt != 0x35u))
			return false;
		if (dataOff + imgSz > nut.size())
			return false;

		const uint8_t* raw = nut.data() + dataOff;
		const uint32_t bw = (w + 3u) / 4u;
		const uint32_t bh = (h + 3u) / 4u;
		const uint32_t bpp = (fmt == 0x35u) ? 128u : 64u;
		const uint32_t bsize = bpp / 8u;

		std::vector<uint8_t> lin(static_cast<size_t>(bw) * bh * bsize, 0);
		if (tileMode == 4u)
		{
			const uint32_t ps = (swizzle >> 8) & 1u;
			const uint32_t bs = (swizzle >> 9) & 3u;
			constexpr uint32_t macroW = 32u;
			constexpr uint32_t macroH = 16u;
			const uint32_t macroTilesPerRow = std::max(1u, pitch / macroW);
			const uint32_t macroTileBytes = (bpp * macroW * macroH) >> 3;
			for (uint32_t y = 0; y < bh; ++y)
			{
				const uint32_t ym = (y / macroH) * macroTilesPerRow;
				const uint32_t bn = (y >> 4) & 3u;
				const uint32_t bnSw = (bn >> 1) | ((bn & 1u) << 1);
				for (uint32_t x = 0; x < bw; ++x)
				{
					const uint32_t elemOffset = (PixelIdxMicro(x, y, bpp) * bpp) >> 3;
					uint32_t pipe = ((y >> 3) ^ (x >> 3)) & 1u;
					uint32_t bank = (bnSw ^ (x >> 3)) & 3u;
					const uint32_t bp = ((pipe + 2u * bank) ^ (ps + 2u * bs)) & 7u;
					pipe = bp & 1u;
					bank = bp >> 1;
					const uint32_t mto = ((x / macroW) + ym) * macroTileBytes;
					const uint32_t tot = elemOffset + (mto >> 3);
					const uint32_t addr = ((tot & ~0xFFu) << 3) | (bank << 9) | (pipe << 8) | (tot & 0xFFu);
					if (addr + bsize <= imgSz)
						std::memcpy(lin.data() + (static_cast<size_t>(y) * bw + x) * bsize, raw + addr, bsize);
				}
			}
		}
		else
		{
			const size_t copySz = std::min<size_t>(lin.size(), imgSz);
			std::memcpy(lin.data(), raw, copySz);
		}

		out.w = w;
		out.h = h;
		out.rgba.resize(static_cast<size_t>(w) * h * 4);
		uint8_t rVals[16];
		uint8_t aVals[16];
		for (uint32_t by = 0; by < bh; ++by)
		{
			for (uint32_t bx = 0; bx < bw; ++bx)
			{
				const uint8_t* blk = lin.data() + (static_cast<size_t>(by) * bw + bx) * bsize;
				if (fmt == 0x34u)
				{
					DecodeBcAlphaBlock(blk, aVals);
					std::memset(rVals, 255, sizeof(rVals));
				}
				else
				{
					DecodeBcAlphaBlock(blk, rVals);
					DecodeBcAlphaBlock(blk + 8, aVals);
				}
				for (uint32_t py = 0; py < 4; ++py)
				{
					const uint32_t iy = by * 4 + py;
					if (iy >= h) continue;
					for (uint32_t px = 0; px < 4; ++px)
					{
						const uint32_t ix = bx * 4 + px;
						if (ix >= w) continue;
						const uint32_t si = py * 4 + px;
						uint8_t* d = out.rgba.data() + (static_cast<size_t>(iy) * w + ix) * 4;
						if (stripOutlineToTintable)
						{
							const uint8_t fa = (fmt == 0x35u)
								? static_cast<uint8_t>((static_cast<uint32_t>(rVals[si]) * aVals[si]) / 255u)
								: aVals[si];
							d[0] = 255;
							d[1] = 255;
							d[2] = 255;
							d[3] = fa;
						}
						else
						{
							d[0] = rVals[si];
							d[1] = rVals[si];
							d[2] = rVals[si];
							d[3] = aVals[si];
						}
					}
				}
			}
		}
		return true;
	}

	// ---- Extracted bitmap font storage ----
	// ImFontAtlasBuildPackCustomRects packs AddCustomRectFontGlyph rects with 0px padding
	// (TexGlyphPadding does not apply to CustomRects). Reserve a 2px transparent moat on
	// all 4 sides of every custom glyph so Vulkan bilinear filtering never bleeds opaque
	// texels from adjacent glyphs across U0/V0/U1/V1.
	constexpr int kGlyphAtlasPad = 2;

	struct PackedGlyph
	{
		ImWchar cp = 0;
		int w = 0;
		int h = 0;
		float bearX = 0.0f;
		float bearY = 0.0f;
		float advance = 0.0f;
		std::vector<uint8_t> rgba; // w * h * 4
		int customRectIdx = -1;
	};

	struct ExtractedBitmapFont
	{
		float em = 64.0f;
		float targetSize = 32.0f;
		float ascent = 28.0f;
		float descent = -4.0f;
		float spaceAdvance = 10.0f;
		bool isTintableWhiteMask = true;
		std::vector<PackedGlyph> glyphs;
		ImFont* imFont = nullptr;
	};

	void DownsampleGlyphRgba(const DecodedImage& src, int sx, int sy, int sw, int sh,
	                         int dw, int dh, bool whiteTransparentBg, std::vector<uint8_t>& outRgba)
	{
		outRgba.assign(static_cast<size_t>(dw) * dh * 4, 0);
		if (whiteTransparentBg)
		{
			for (size_t i = 0; i < outRgba.size(); i += 4)
			{
				outRgba[i + 0] = 255;
				outRgba[i + 1] = 255;
				outRgba[i + 2] = 255;
				outRgba[i + 3] = 0;
			}
		}
		if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 ||
		    src.w == 0 || src.h == 0 ||
		    src.rgba.size() < static_cast<size_t>(src.w) * src.h * 4)
			return;
		const float xRatio = static_cast<float>(sw) / static_cast<float>(dw);
		const float yRatio = static_cast<float>(sh) / static_cast<float>(dh);
		for (int dy = 0; dy < dh; ++dy)
		{
			const float fy0 = static_cast<float>(dy) * yRatio;
			const float fy1 = fy0 + yRatio;
			const int iy0 = std::clamp(static_cast<int>(std::floor(fy0)), 0, sh);
			const int iy1 = std::clamp(static_cast<int>(std::ceil(fy1)), 0, sh);
			for (int dx = 0; dx < dw; ++dx)
			{
				const float fx0 = static_cast<float>(dx) * xRatio;
				const float fx1 = fx0 + xRatio;
				const int ix0 = std::clamp(static_cast<int>(std::floor(fx0)), 0, sw);
				const int ix1 = std::clamp(static_cast<int>(std::ceil(fx1)), 0, sw);

				double sumA = 0.0, sumR = 0.0, sumG = 0.0, sumB = 0.0, sumW = 0.0;
				for (int iy = iy0; iy < iy1; ++iy)
				{
					const int py = sy + iy;
					if (py < 0 || py >= static_cast<int>(src.h)) continue;
					const float wy = std::min(static_cast<float>(iy + 1), fy1) - std::max(static_cast<float>(iy), fy0);
					for (int ix = ix0; ix < ix1; ++ix)
					{
						const int px = sx + ix;
						if (px < 0 || px >= static_cast<int>(src.w)) continue;
						const float wx = std::min(static_cast<float>(ix + 1), fx1) - std::max(static_cast<float>(ix), fx0);
						const float w = wx * wy;
						if (w <= 0.0f) continue;
						const uint8_t* p = src.rgba.data() + (static_cast<size_t>(py) * src.w + px) * 4;
						const double a = static_cast<double>(p[3]) / 255.0;
						sumW += w;
						sumA += w * a;
						sumR += w * a * p[0];
						sumG += w * a * p[1];
						sumB += w * a * p[2];
					}
				}
				uint8_t* dst = outRgba.data() + (static_cast<size_t>(dy) * dw + dx) * 4;
				if (sumW > 0.0 && sumA > 0.0)
				{
					const double outA = std::clamp(sumA / sumW, 0.0, 1.0);
					dst[0] = static_cast<uint8_t>(std::clamp(sumR / sumA + 0.5, 0.0, 255.0));
					dst[1] = static_cast<uint8_t>(std::clamp(sumG / sumA + 0.5, 0.0, 255.0));
					dst[2] = static_cast<uint8_t>(std::clamp(sumB / sumA + 0.5, 0.0, 255.0));
					dst[3] = static_cast<uint8_t>(std::clamp(outA * 255.0 + 0.5, 0.0, 255.0));
				}
			}
		}
	}

	bool ShouldIncludeGlyph(ImWchar cp, bool isExtraIcons) noexcept
	{
		if (isExtraIcons)
		{
			return (cp >= 0xE300u && cp <= 0xE306u) ||
			       (cp >= 0xE3A3u && cp <= 0xE3A5u) ||
			       cp == 0xE345u || cp == 0xE346u;
		}
		if (cp >= 0x21u && cp <= 0x7Eu) return true;
		if (cp >= 0xA0u && cp <= 0xFFu) return true;
		switch (cp)
		{
		case 0x2013u: case 0x2014u: case 0x2018u: case 0x2019u:
		case 0x201Cu: case 0x201Du: case 0x2022u: case 0x2026u:
		case 0x2190u: case 0x2191u: case 0x2192u: case 0x2193u:
			return true;
		default:
			return false;
		}
	}

	bool BuildExtractedFont(const std::vector<uint8_t>& fgb, const DecodedImage& atlas,
	                        float targetSize, bool isExtraIcons, bool condenseWideHyphen,
	                        ExtractedBitmapFont& out)
	{
		if (fgb.size() < 16 || std::memcmp(fgb.data(), "FGB", 3) != 0)
			return false;
		const float em = std::max(1.0f, static_cast<float>(ReadLE16(fgb.data() + 4)));
		const uint16_t count = ReadLE16(fgb.data() + 8);
		const float asc = static_cast<float>(ReadLE16(fgb.data() + 10));
		const float scale = targetSize / em;

		out = {};
		out.em = em;
		out.targetSize = targetSize;
		out.ascent = asc * scale;
		out.descent = -(em - asc) * scale;
		out.spaceAdvance = em * 0.28f * scale;
		out.isTintableWhiteMask = !isExtraIcons;

		for (uint32_t i = 0; i < count; ++i)
		{
			const size_t o = 16 + static_cast<size_t>(i) * 32;
			if (o + 26 > fgb.size())
				break;
			const ImWchar cp = ReadBE16(fgb.data() + o + 24);
			if (!ShouldIncludeGlyph(cp, isExtraIcons))
				continue;
			const int gx = ReadLE16(fgb.data() + o + 4);
			const int gy = ReadLE16(fgb.data() + o + 6);
			const int bearX = ReadLES16(fgb.data() + o + 8);
			const int bearY = ReadLES16(fgb.data() + o + 10);
			const float adv = static_cast<float>(ReadLE16(fgb.data() + o + 12));
			const int gw = ReadLE16(fgb.data() + o + 20);
			const int gh = ReadLE16(fgb.data() + o + 22);
			if (gw <= 0 || gh <= 0)
				continue;
			int dw = std::max(1, static_cast<int>(std::lround(static_cast<float>(gw) * scale)));
			const int dh = std::max(1, static_cast<int>(std::lround(static_cast<float>(gh) * scale)));
			float finalAdv = adv * scale;
			// Nintendo's Japanese Folk display font draws ASCII '-' (0x2D) at en-dash width.
			// Condense only Folk's wide '-' horizontally to crisp standard ASCII hyphen proportions.
			if (!isExtraIcons && condenseWideHyphen && cp == 0x2Du && static_cast<float>(dw) > targetSize * 0.36f)
			{
				dw = std::max(2, static_cast<int>(std::lround(static_cast<float>(dw) * 0.52f)));
				finalAdv = std::max(static_cast<float>(dw) + std::max(2.0f, static_cast<float>(bearX) * scale * 2.0f),
					finalAdv * 0.56f);
			}
			PackedGlyph pg;
			pg.cp = cp;
			pg.w = dw;
			pg.h = dh;
			pg.bearX = static_cast<float>(bearX) * scale;
			pg.bearY = static_cast<float>(bearY) * scale;
			pg.advance = finalAdv;
			DownsampleGlyphRgba(atlas, gx, gy, gw, gh, dw, dh, out.isTintableWhiteMask, pg.rgba);
			out.glyphs.push_back(std::move(pg));
		}
		return !out.glyphs.empty();
	}

	// ---- RF06 resource(us_en) parser ----
	bool ParseResourceIndex(const std::vector<uint8_t>& raw, std::unordered_map<std::string, ResEntry>& out)
	{
		if (raw.size() < 0x80)
			return false;
		const uint32_t h1 = ReadLE32(raw.data() + 1 * 4);
		const uint32_t h8 = ReadLE32(raw.data() + 8 * 4);
		const uint32_t num = ReadLE32(raw.data() + 10 * 4);
		std::vector<uint8_t> res;
		if (!InflateZlib(raw.data() + 0x80, raw.size() - 0x80, 0, res))
			return false;
		if (h8 < h1 || h8 - h1 + 4 > res.size())
			return false;
		const uint32_t sso = h8 - h1;
		const uint32_t nch = ReadLE32(res.data() + sso);
		const size_t base = static_cast<size_t>(sso) + 4;
		const size_t etp = base + static_cast<size_t>(nch) * 0x2000;
		if (etp + 4 > res.size())
			return false;
		const uint32_t ec = ReadLE32(res.data() + etp);
		if (etp + 4 + static_cast<size_t>(ec) * 4 > res.size())
			return false;
		std::vector<std::string> exts;
		exts.reserve(ec);
		for (uint32_t i = 0; i < ec; ++i)
		{
			const size_t eo = base + ReadLE32(res.data() + etp + 4 + i * 4);
			if (eo >= res.size())
			{
				exts.emplace_back();
				continue;
			}
			const char* s = reinterpret_cast<const char*>(res.data() + eo);
			const size_t maxLen = res.size() - eo;
			exts.emplace_back(s, ::strnlen(s, maxLen));
		}

		auto readName = [&](uint32_t ne) -> std::string {
			const size_t p = base + (ne & 0x7FFFFFu);
			if (p >= res.size())
				return {};
			if (ne & 0x800000u)
			{
				if (p + 2 >= res.size())
					return {};
				const uint8_t b0 = res[p];
				const uint8_t b1 = res[p + 1];
				const size_t rl = (b0 & 0x3Fu) + 4u;
				const size_t back = ((static_cast<size_t>(b0 & 0xC0u) << 2) | b1);
				std::string head;
				if (back <= p && p - back + rl <= res.size())
				{
					bool printable = true;
					for (size_t k = 0; k < rl; ++k)
					{
						const uint8_t ch = res[p - back + k];
						if (ch < 32 || ch >= 127) { printable = false; break; }
					}
					if (printable)
						head.assign(reinterpret_cast<const char*>(res.data() + p - back), rl);
				}
				const char* tail = reinterpret_cast<const char*>(res.data() + p + 2);
				head.append(tail, ::strnlen(tail, res.size() - (p + 2)));
				return head;
			}
			const char* s = reinterpret_cast<const char*>(res.data() + p);
			return std::string(s, ::strnlen(s, res.size() - p));
		};

		std::string stack[32];
		for (uint32_t i = 0; i < num; ++i)
		{
			const size_t eo = static_cast<size_t>(i) * 24;
			if (eo + 24 > res.size())
				break;
			const uint32_t off = ReadLE32(res.data() + eo);
			const uint32_t ne = ReadLE32(res.data() + eo + 4);
			const uint32_t csz = ReadLE32(res.data() + eo + 8);
			const uint32_t dsz = ReadLE32(res.data() + eo + 12);
			const uint32_t fl = ReadLE32(res.data() + eo + 20);
			const uint32_t d = fl & 0xFFu;
			if (d >= 32)
				continue;
			const uint32_t ei = (ne >> 24) & 0xFFu;
			stack[d] = readName(ne) + (ei < exts.size() ? exts[ei] : std::string{});
			std::string full;
			for (uint32_t k = 0; k <= d; ++k)
			{
				std::string_view part = stack[k];
				while (!part.empty() && part.front() == '/') part.remove_prefix(1);
				while (!part.empty() && part.back() == '/') part.remove_suffix(1);
				if (!part.empty())
				{
					full.push_back('/');
					full.append(part);
				}
			}
			if (!full.empty())
				out[std::move(full)] = ResEntry{ off, csz, dsz };
		}
		return !out.empty();
	}

	bool ReadResourceBlob(const std::unordered_map<std::string, ResEntry>& resMap,
	                      const std::unordered_map<uint32_t, LsEntry>& lsMap,
	                      const std::string& path,
	                      const std::string& packKeyHint,
	                      std::vector<uint8_t>& cachedPack,
	                      std::string& cachedPackKey,
	                      std::vector<uint8_t>& out)
	{
		const auto it = resMap.find(path);
		if (it == resMap.end())
			return false;
		std::string packKey = packKeyHint;
		auto lsIt = lsMap.find(LsCrc32(packKey));
		if (lsIt == lsMap.end())
		{
			// Walk up parent folders to match Smash 4's nearest 'packed' archive rule.
			const size_t lastSlash = path.rfind('/');
			std::string folder = (lastSlash != std::string::npos) ? path.substr(0, lastSlash) : std::string{};
			while (!folder.empty())
			{
				const std::string candidate = "data" + folder + "/packed";
				if (auto it2 = lsMap.find(LsCrc32(candidate)); it2 != lsMap.end())
				{
					packKey = candidate;
					lsIt = it2;
					break;
				}
				const size_t s = folder.rfind('/');
				if (s == std::string::npos) break;
				folder.resize(s);
			}
		}
		if (lsIt == lsMap.end())
			return false;
		if (cachedPackKey != packKey)
		{
			char dtPath[32];
			std::snprintf(dtPath, sizeof(dtPath), "/vol/content/dt0%u", static_cast<unsigned>(lsIt->second.dtIndex));
			if (!ReadFscSlice(dtPath, lsIt->second.offset, lsIt->second.size, cachedPack))
				return false;
			cachedPackKey = packKey;
		}
		const ResEntry& re = it->second;
		if (re.offset >= cachedPack.size() || re.csize > cachedPack.size() - re.offset)
			return false;
		const uint8_t* ptr = cachedPack.data() + re.offset;
		if (re.csize != re.dsize && re.csize >= 2 && ptr[0] == 0x78)
			return InflateZlib(ptr, re.csize, re.dsize, out);
		out.assign(ptr, ptr + re.csize);
		return true;
	}

	// ---- Lumen kTagColors (0xF002) palette sampling ----
	bool ExtractLmColors(const std::vector<uint8_t>& lm, std::vector<ImU32>& outColors)
	{
		outColors.clear();
		size_t p = 0;
		for (size_t start : { size_t{0x40}, size_t{0x38}, size_t{0x30} })
		{
			if (start + 8 <= lm.size())
			{
				const uint32_t tag = ReadBE32(lm.data() + start);
				if (tag >= 0xF000u && tag <= 0xF110u)
				{
					p = start;
					break;
				}
			}
		}
		if (p == 0)
			return false;
		while (p + 8 <= lm.size())
		{
			const uint32_t tag = ReadBE32(lm.data() + p);
			const uint32_t nwords = ReadBE32(lm.data() + p + 4);
			if (tag == 0xF002u && nwords > 0 && p + 12 <= lm.size())
			{
				const uint32_t n = std::min<uint32_t>(ReadBE32(lm.data() + p + 8), 256u);
				for (uint32_t i = 0; i < n && p + 12 + (i + 1) * 8 <= lm.size(); ++i)
				{
					const uint8_t* c = lm.data() + p + 12 + i * 8;
					const int r = std::clamp<int>(ReadBES16(c), 0, 255);
					const int g = std::clamp<int>(ReadBES16(c + 2), 0, 255);
					const int b = std::clamp<int>(ReadBES16(c + 4), 0, 255);
					const int a = std::clamp<int>(ReadBES16(c + 6), 0, 255);
					outColors.push_back(IM_COL32(r, g, b, a));
				}
				return !outColors.empty();
			}
			if (tag < 0xF000u || tag > 0xFFFFu || nwords > 200000u)
				break;
			p += 8 + static_cast<size_t>(nwords) * 4;
		}
		return false;
	}

	bool ParseCharaLmFromRawOrPacked(const std::vector<uint8_t>& raw, Smash4Online::CssHeaderLayoutMetrics& out)
	{
		if (Smash4Online::ParseCharaLmHeaderMetricsFromBlob(raw.data(), raw.size(), out))
			return true;
		for (size_t i = 0u; i + 8u < raw.size(); ++i)
		{
			if (raw[i] == 0x78u && (raw[i + 1u] == 0x01u || raw[i + 1u] == 0x5Eu || raw[i + 1u] == 0x9Cu || raw[i + 1u] == 0xDAu))
			{
				std::vector<uint8_t> dec;
				if (InflateZlib(raw.data() + i, raw.size() - i, 0u, dec) &&
				    Smash4Online::ParseCharaLmHeaderMetrics(dec.data(), dec.size(), out))
				{
					return true;
				}
			}
		}
		return false;
	}

	ImU32 FindFirstColor(const std::vector<ImU32>& cols, auto pred, ImU32 fallback)
	{
		for (ImU32 c : cols)
		{
			const int r = (c >> IM_COL32_R_SHIFT) & 0xFF;
			const int g = (c >> IM_COL32_G_SHIFT) & 0xFF;
			const int b = (c >> IM_COL32_B_SHIFT) & 0xFF;
			const int a = (c >> IM_COL32_A_SHIFT) & 0xFF;
			if (a >= 200 && pred(r, g, b))
				return IM_COL32(r, g, b, 255);
		}
		return fallback;
	}

	// ---- Module state ----
	std::mutex g_mtx;
	std::mutex g_probeMtx;
	Palette g_palette{};
	Smash4Online::CssHeaderLayoutMetrics g_cssHeaderMetrics{};
	Smash4Online::CssChromePlan g_cssChromePlan{};
	std::array<uint8_t, 256> g_uiCharDbCostumeCounts{};
	std::atomic<bool> g_uiCharDbProbed{ false };
	std::atomic<uint64_t> g_uiCharDbPackSig{ UINT64_MAX };
	std::atomic<bool> g_cssMetricsProbed{ false };
	std::atomic<bool> g_cssMetricsFromPatch{ false };
	std::atomic<uint64_t> g_cssMetricsPackSig{ UINT64_MAX };
	ExtractedBitmapFont g_folkDisplay;
	ExtractedBitmapFont g_folkSmall;
	ExtractedBitmapFont g_gothicBody;
	ExtractedBitmapFont g_gothicSmall;
	ExtractedBitmapFont g_extraIcons;
	std::atomic<int> g_loadState{ 0 }; // 0=idle, 1=loading, 2=ready, 3=failed
	std::atomic<bool> g_hookRegistered{ false };
	std::atomic<bool> g_fontsRegisteredInAtlas{ false };
	std::thread g_loaderThread;

	uint64_t ComputeActiveGraphicPackSig() noexcept
	{
		const auto& packs = GraphicPack2::GetActiveGraphicPacks();
		uint64_t h = 14695981039346656037ULL ^ static_cast<uint64_t>(packs.size());
		for (const auto& p : packs)
		{
			if (!p)
				continue;
			const std::string& name = p->GetName();
			for (unsigned char c : name)
			{
				h ^= c;
				h *= 1099511628211ULL;
			}
			h ^= 0xFFu;
			h *= 1099511628211ULL;
		}
		return h;
	}

	void ProbeCharaLmHeaderMetrics(const std::unordered_map<std::string, ResEntry>* resMap,
	                               const std::unordered_map<uint32_t, LsEntry>* lsMap)
	{
		std::lock_guard probeLk(g_probeMtx);
		const uint64_t packSig = ComputeActiveGraphicPackSig();
		if (g_cssMetricsProbed.load(std::memory_order_acquire) &&
		    g_cssMetricsPackSig.load(std::memory_order_acquire) == packSig &&
		    (resMap == nullptr || g_cssMetricsFromPatch.load(std::memory_order_acquire)))
			return;
		Smash4Online::CssHeaderLayoutMetrics metrics{};
		bool parsed = false;
		bool fromPatch = false;
		const char* sourceTag = "fallback-vanilla";

		// Priority 1: Active mod/patch overrides in FSC (US localized data(us_en) overrides generic data).
		static constexpr const char* kPatchCandidates[] = {
			"/vol/content/patch/data(us_en)/ui/lumen/chara/chara.lm",
			"/vol/content/patch/data(us_en)/ui/lumen/chara/packed",
			"/vol/content/patch/data/ui/lumen/chara/chara.lm",
			"/vol/content/patch/data/ui/lumen/chara/packed",
		};
		for (const char* path : kPatchCandidates)
		{
			if (!fsc_doesFileExist(path))
				continue;
			auto blob = fsc_extractFile(path);
			if (blob && !blob->empty() && ParseCharaLmFromRawOrPacked(*blob, metrics))
			{
				parsed = true;
				fromPatch = true;
				sourceTag = path;
				break;
			}
		}

		// Priority 2: Base retail dt00/dt01 packed archive via resMap/lsMap.
		if (!parsed && resMap && lsMap)
		{
			std::vector<uint8_t> pack;
			std::string packKey;
			std::vector<uint8_t> lm;
			if (ReadResourceBlob(*resMap, *lsMap, "/ui/lumen/chara/chara.lm",
			                     "data/ui/lumen/chara/packed", pack, packKey, lm) &&
			    Smash4Online::ParseCharaLmHeaderMetricsFromBlob(lm.data(), lm.size(), metrics))
			{
				parsed = true;
				sourceTag = "base:/ui/lumen/chara/chara.lm";
			}
		}

		const Smash4Online::CssChromePlan plan = Smash4Online::ResolveModAgnosticCssChromePlan(metrics);

		{
			std::lock_guard lk(g_mtx);
			g_cssHeaderMetrics = metrics;
			g_cssChromePlan = plan;
		}
		g_cssMetricsPackSig.store(packSig, std::memory_order_release);
		g_cssMetricsFromPatch.store(fromPatch, std::memory_order_release);
		g_cssMetricsProbed.store(true, std::memory_order_release);

		cemuLog_log(LogType::Force,
			"[Smash4Theme] CSS header layout ({}, parsed={}, packs={}): mode={} btn08Bg={}x{}(ng={}) line1={}x{} line2={}x{} rightMargin={:.3f}",
			sourceTag, parsed ? 1 : 0, GraphicPack2::GetActiveGraphicPacks().size(), static_cast<unsigned>(plan.mode),
			static_cast<int>(metrics.Btn08BgWidth()), static_cast<int>(metrics.Btn08BgHeight()),
			metrics.btn08BgGraphicCount,
			static_cast<int>(metrics.btn08Line1W), static_cast<int>(metrics.btn08Line1H),
			static_cast<int>(metrics.btn08Line2W), static_cast<int>(metrics.btn08Line2H),
			metrics.RightMarginNorm());
	}

	bool ParseUiCharacterDbCostumeCounts(const std::vector<uint8_t>& raw, std::array<uint8_t, 256>& out) noexcept
	{
		if (raw.size() < 16u || raw[0] != 0xFFu || raw[1] != 0xFFu || raw[8] != 0x20u)
			return false;
		const uint32_t gCnt = ReadBE32(raw.data() + 9u);
		if (gCnt < 10u || gCnt > 256u)
			return false;
		size_t off = 13u;
		std::vector<uint32_t> vals;
		vals.reserve(static_cast<size_t>(gCnt) * 53u);
		while (off < raw.size())
		{
			const uint8_t t = raw[off++];
			if (t == 1u || t == 2u)
			{
				if (off + 1u > raw.size()) break;
				vals.push_back(raw[off]);
				off += 1u;
			}
			else if (t == 3u || t == 4u)
			{
				if (off + 2u > raw.size()) break;
				vals.push_back(ReadBE16(raw.data() + off));
				off += 2u;
			}
			else if (t == 5u || t == 6u || t == 7u)
			{
				if (off + 4u > raw.size()) break;
				vals.push_back(ReadBE32(raw.data() + off));
				off += 4u;
			}
			else if (t == 8u)
			{
				if (off + 4u > raw.size()) break;
				const uint32_t slen = ReadBE32(raw.data() + off);
				off += 4u;
				if (slen > raw.size() - off) break;
				off += slen;
				vals.push_back(0u);
			}
			else
			{
				break;
			}
		}
		if (vals.empty() || (vals.size() % gCnt) != 0u)
			return false;
		const size_t pe = vals.size() / gCnt;
		if (pe < 8u)
			return false;
		out.fill(0u);
		bool anyValid = false;
		for (uint32_t e = 0u; e < gCnt; ++e)
		{
			const uint32_t cid = vals[static_cast<size_t>(e) * pe + 0u];
			const uint32_t colorNum = vals[static_cast<size_t>(e) * pe + 7u];
			if (cid < 256u && colorNum >= 1u && colorNum <= 254u)
			{
				out[cid] = static_cast<uint8_t>(colorNum);
				anyValid = true;
			}
		}
		return anyValid;
	}

	void ProbeUiCharacterDbCostumeCounts(const std::unordered_map<std::string, ResEntry>* resMap,
	                                     const std::unordered_map<uint32_t, LsEntry>* lsMap)
	{
		std::lock_guard probeLk(g_probeMtx);
		const uint64_t packSig = ComputeActiveGraphicPackSig();
		if (g_uiCharDbProbed.load(std::memory_order_acquire) &&
		    g_uiCharDbPackSig.load(std::memory_order_acquire) == packSig &&
		    resMap == nullptr)
			return;

		std::array<uint8_t, 256> parsedCounts{};
		bool ok = false;
		static constexpr const char* kLooseCandidates[] = {
			"/vol/content/patch/data(us_en)/param/ui/ui_character_db.bin",
			"/vol/content/patch/data/param/ui/ui_character_db.bin",
		};
		for (const char* path : kLooseCandidates)
		{
			if (!fsc_doesFileExist(path))
				continue;
			auto blob = fsc_extractFile(path);
			if (blob && !blob->empty() && ParseUiCharacterDbCostumeCounts(*blob, parsedCounts))
			{
				ok = true;
				break;
			}
		}
		if (!ok && resMap && lsMap)
		{
			std::vector<uint8_t> pack;
			std::string packKey;
			std::vector<uint8_t> db;
			if (ReadResourceBlob(*resMap, *lsMap, "/param/ui/ui_character_db.bin",
			                     "data/param/packed", pack, packKey, db) &&
			    ParseUiCharacterDbCostumeCounts(db, parsedCounts))
			{
				ok = true;
			}
		}
		if (ok)
		{
			std::lock_guard lk(g_mtx);
			g_uiCharDbCostumeCounts = parsedCounts;
		}
		g_uiCharDbPackSig.store(packSig, std::memory_order_release);
		g_uiCharDbProbed.store(true, std::memory_order_release);
	}

	void ExtractPaletteFromGame(const std::unordered_map<std::string, ResEntry>& resMap,
	                            const std::unordered_map<uint32_t, LsEntry>& lsMap,
	                            Palette& pal)
	{
		std::vector<uint8_t> pack;
		std::string packKey;
		std::vector<uint8_t> lm;
		std::vector<ImU32> cols;
		bool anyExtracted = false;

		if (ReadResourceBlob(resMap, lsMap, "/ui/lumen/chara_base/chara_base.lm",
		                     "data/ui/lumen/chara_base/packed", pack, packKey, lm) &&
		    ExtractLmColors(lm, cols))
		{
			// Exact P1-P4 saturated port colors from Smash 4 CSS panel layout
			pal.portColors[0] = FindFirstColor(cols, [](int r, int g, int b) { return r > 180 && g < 60 && b < 60; }, pal.portColors[0]);
			pal.portColors[1] = FindFirstColor(cols, [](int r, int g, int b) { return b > 180 && g > 60 && r < 90; }, pal.portColors[1]);
			pal.portColors[2] = FindFirstColor(cols, [](int r, int g, int b) { return r > 180 && g > 140 && b < 60; }, pal.portColors[2]);
			pal.portColors[3] = FindFirstColor(cols, [](int r, int g, int b) { return g > 150 && r < 60 && b < 60; }, pal.portColors[3]);
			anyExtracted = true;
		}
		if (ReadResourceBlob(resMap, lsMap, "/ui/lumen/com_hdr/com_hdr.lm",
		                     "data/ui/lumen/com_hdr/packed", pack, packKey, lm) &&
		    ExtractLmColors(lm, cols))
		{
			const ImU32 dark = FindFirstColor(cols, [](int r, int g, int b) { return r >= 16 && r <= 48 && std::abs(r - g) < 6 && std::abs(g - b) < 6; }, pal.cardFill);
			const ImU32 light = FindFirstColor(cols, [](int r, int g, int b) { return r >= 220 && r <= 248 && std::abs(r - g) < 6 && std::abs(g - b) < 6; }, pal.textPrimary);
			pal.cardFill = (dark & ~IM_COL32_A_MASK) | (240u << IM_COL32_A_SHIFT);
			pal.cardFillSoft = (dark & ~IM_COL32_A_MASK) | (222u << IM_COL32_A_SHIFT);
			pal.textPrimary = light;
			anyExtracted = true;
		}
		if (ReadResourceBlob(resMap, lsMap, "/ui/lumen/popup2/popup2.lm",
		                     "data/ui/lumen/popup2/packed", pack, packKey, lm) &&
		    ExtractLmColors(lm, cols))
		{
			const ImU32 hdr = FindFirstColor(cols, [](int r, int g, int b) { return r >= 20 && r <= 48 && std::abs(r - g) < 6; }, pal.cardHeaderFill);
			const ImU32 bev = FindFirstColor(cols, [](int r, int g, int b) { return r >= 75 && r <= 115 && std::abs(r - g) < 6; }, pal.cardBevel);
			const ImU32 crim = FindFirstColor(cols, [](int r, int g, int b) { return r > 200 && g < 30 && b < 30; }, pal.accentRed);
			const ImU32 coral = FindFirstColor(cols, [](int r, int g, int b) { return r > 220 && g > 120 && g < 180 && b > 120 && b < 180; }, pal.accentCoral);
			pal.cardHeaderFill = (hdr & ~IM_COL32_A_MASK) | (248u << IM_COL32_A_SHIFT);
			pal.cardBevel = (bev & ~IM_COL32_A_MASK) | (170u << IM_COL32_A_SHIFT);
			pal.accentRed = crim;
			pal.accentCoral = coral;
			anyExtracted = true;
		}
		if (ReadResourceBlob(resMap, lsMap, "/ui/lumen/chara_ready/chara_ready.lm",
		                     "data/ui/lumen/chara_ready/packed", pack, packKey, lm) &&
		    ExtractLmColors(lm, cols))
		{
			pal.accentRanked = FindFirstColor(cols, [](int r, int g, int b) { return r > 235 && g < 40 && b < 40; }, pal.accentRanked);
			pal.accentUnranked = FindFirstColor(cols, [](int r, int g, int b) { return g > 175 && r < 80 && b < 80; }, pal.accentUnranked);
			anyExtracted = true;
		}
		pal.extractedFromGame = anyExtracted;
	}

	// ---- Vanilla 58-fighter stock_90 VFS cache extraction (#285) ----
	struct VanillaStockSpec
	{
		const char* charKey;
		const char* prefix;
		bool isMii;
	};

	constexpr VanillaStockSpec kVanillaStockSpecs[58] = {
		{ "mario", "mario", false },
		{ "luigi", "luigi", false },
		{ "peach", "peach", false },
		{ "bowser", "koopa", false },
		{ "yoshi", "yoshi", false },
		{ "rosalina", "rosetta", false },
		{ "bowser_jr", "koopajr", false },
		{ "wario", "wario", false },
		{ "donkey_kong", "donkey", false },
		{ "diddy_kong", "diddy", false },
		{ "mr_game_and_watch", "gamewatch", false },
		{ "little_mac", "littlemac", false },
		{ "link", "link", false },
		{ "zelda", "zelda", false },
		{ "sheik", "sheik", false },
		{ "ganondorf", "ganon", false },
		{ "toon_link", "toonlink", false },
		{ "samus", "samus", false },
		{ "zero_suit_samus", "szerosuit", false },
		{ "pit", "pit", false },
		{ "palutena", "palutena", false },
		{ "marth", "marth", false },
		{ "ike", "ike", false },
		{ "robin", "reflet", false },
		{ "duck_hunt", "duckhunt", false },
		{ "kirby", "kirby", false },
		{ "king_dedede", "dedede", false },
		{ "meta_knight", "metaknight", false },
		{ "fox", "fox", false },
		{ "falco", "falco", false },
		{ "pikachu", "pikachu", false },
		{ "charizard", "lizardon", false },
		{ "lucario", "lucario", false },
		{ "jigglypuff", "purin", false },
		{ "greninja", "gekkouga", false },
		{ "rob", "robot", false },
		{ "ness", "ness", false },
		{ "captain_falcon", "captain", false },
		{ "villager", "murabito", false },
		{ "olimar", "pikmin", false },
		{ "wii_fit_trainer", "wiifit", false },
		{ "shulk", "shulk", false },
		{ "dr_mario", "drmario", false },
		{ "dark_pit", "pitb", false },
		{ "lucina", "lucina", false },
		{ "pac_man", "pacman", false },
		{ "mega_man", "rockman", false },
		{ "sonic", "sonic", false },
		{ "mewtwo", "mewtwo", false },
		{ "lucas", "lucas", false },
		{ "roy", "roy", false },
		{ "ryu", "ryu", false },
		{ "cloud", "cloud", false },
		{ "corrin", "kamui", false },
		{ "bayonetta", "bayonetta", false },
		{ "mii_brawler", "miifighter", true },
		{ "mii_swordfighter", "miiswordsman", true },
		{ "mii_gunner", "miigunner", true },
	};

	constexpr size_t kMaxStockNutBytes = 4u * 1024u * 1024u;
	constexpr size_t kMaxStockResourceBytes = 32u * 1024u * 1024u;
	constexpr size_t kMaxStockFilesPerRun = 512u;
	constexpr size_t kMaxStockBytesPerRun = 32u * 1024u * 1024u;

	void DecodeRgb565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b) noexcept
	{
		const uint32_t r5 = (c >> 11u) & 0x1Fu;
		const uint32_t g6 = (c >> 5u) & 0x3Fu;
		const uint32_t b5 = c & 0x1Fu;
		r = static_cast<uint8_t>((r5 << 3u) | (r5 >> 2u));
		g = static_cast<uint8_t>((g6 << 2u) | (g6 >> 4u));
		b = static_cast<uint8_t>((b5 << 3u) | (b5 >> 2u));
	}

	void DecodeBc1Rgba(const uint8_t* blocks, uint32_t w, uint32_t h, uint32_t bw, std::vector<uint8_t>& outRgba)
	{
		outRgba.assign(static_cast<size_t>(w) * h * 4u, 0u);
		const uint32_t bh = (h + 3u) / 4u;
		for (uint32_t by = 0u; by < bh; ++by)
		{
			for (uint32_t bx = 0u; bx < bw; ++bx)
			{
				const uint8_t* blk = blocks + (static_cast<size_t>(by) * bw + bx) * 8u;
				const uint16_t c0 = ReadLE16(blk);
				const uint16_t c1 = ReadLE16(blk + 2u);
				const uint32_t lut = ReadLE32(blk + 4u);
				uint8_t col[4][4]{};
				DecodeRgb565(c0, col[0][0], col[0][1], col[0][2]);
				col[0][3] = 255u;
				DecodeRgb565(c1, col[1][0], col[1][1], col[1][2]);
				col[1][3] = 255u;
				if (c0 > c1)
				{
					for (int ch = 0; ch < 3; ++ch)
					{
						col[2][ch] = static_cast<uint8_t>((2u * col[0][ch] + col[1][ch] + 1u) / 3u);
						col[3][ch] = static_cast<uint8_t>((col[0][ch] + 2u * col[1][ch] + 1u) / 3u);
					}
					col[2][3] = 255u;
					col[3][3] = 255u;
				}
				else
				{
					for (int ch = 0; ch < 3; ++ch)
						col[2][ch] = static_cast<uint8_t>((col[0][ch] + col[1][ch]) >> 1u);
					col[2][3] = 255u;
					col[3][0] = col[3][1] = col[3][2] = col[3][3] = 0u;
				}
				for (uint32_t py = 0u; py < 4u; ++py)
				{
					const uint32_t dy = by * 4u + py;
					if (dy >= h)
						continue;
					for (uint32_t px = 0u; px < 4u; ++px)
					{
						const uint32_t dx = bx * 4u + px;
						if (dx >= w)
							continue;
						const uint32_t idx = (lut >> ((py * 4u + px) * 2u)) & 3u;
						uint8_t* dst = outRgba.data() + (static_cast<size_t>(dy) * w + dx) * 4u;
						std::memcpy(dst, col[idx], 4u);
					}
				}
			}
		}
	}

	void DecodeBc3Rgba(const uint8_t* blocks, uint32_t w, uint32_t h, uint32_t bw, std::vector<uint8_t>& outRgba)
	{
		outRgba.assign(static_cast<size_t>(w) * h * 4u, 0u);
		const uint32_t bh = (h + 3u) / 4u;
		uint8_t aVals[16];
		for (uint32_t by = 0u; by < bh; ++by)
		{
			for (uint32_t bx = 0u; bx < bw; ++bx)
			{
				const uint8_t* blk = blocks + (static_cast<size_t>(by) * bw + bx) * 16u;
				DecodeBcAlphaBlock(blk, aVals);
				const uint16_t c0 = ReadLE16(blk + 8u);
				const uint16_t c1 = ReadLE16(blk + 10u);
				const uint32_t lut = ReadLE32(blk + 12u);
				uint8_t col[4][3]{};
				DecodeRgb565(c0, col[0][0], col[0][1], col[0][2]);
				DecodeRgb565(c1, col[1][0], col[1][1], col[1][2]);
				for (int ch = 0; ch < 3; ++ch)
				{
					col[2][ch] = static_cast<uint8_t>((2u * col[0][ch] + col[1][ch] + 1u) / 3u);
					col[3][ch] = static_cast<uint8_t>((col[0][ch] + 2u * col[1][ch] + 1u) / 3u);
				}
				for (uint32_t py = 0u; py < 4u; ++py)
				{
					const uint32_t dy = by * 4u + py;
					if (dy >= h)
						continue;
					for (uint32_t px = 0u; px < 4u; ++px)
					{
						const uint32_t dx = bx * 4u + px;
						if (dx >= w)
							continue;
						const uint32_t pi = py * 4u + px;
						const uint32_t idx = (lut >> (pi * 2u)) & 3u;
						uint8_t* dst = outRgba.data() + (static_cast<size_t>(dy) * w + dx) * 4u;
						dst[0] = col[idx][0];
						dst[1] = col[idx][1];
						dst[2] = col[idx][2];
						dst[3] = aVals[pi];
					}
				}
			}
		}
	}

	bool DecodeNtwuStockRgbaImpl(const uint8_t* raw, size_t len,
	                             uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba)
	{
		if (!raw || len < 0x80u || len > kMaxStockNutBytes || std::memcmp(raw, "NTWU", 4) != 0)
			return false;
		if (ReadBE16(raw + 6u) == 0u)
			return false;
		const uint32_t dataSize = ReadBE32(raw + 0x18u);
		const uint16_t nutFmt = ReadBE16(raw + 0x22u);
		uint32_t w = ReadBE16(raw + 0x24u);
		uint32_t h = ReadBE16(raw + 0x26u);
		const uint32_t dataRel = ReadBE32(raw + 0x30u);
		const uint32_t gx2Rel = ReadBE32(raw + 0x38u);
		const size_t dataOff = 0x10u + static_cast<size_t>(dataRel);
		const size_t gx2Off = 0x10u + static_cast<size_t>(gx2Rel);
		if (dataOff >= len || dataSize == 0u || dataSize > len - dataOff)
			return false;

		uint32_t gx2Fmt = 0u;
		uint32_t imgSize = dataSize;
		uint32_t tileMode = 0u;
		uint32_t swizzle = 0u;
		uint32_t pitch = w;

		if (gx2Rel > 0u && gx2Off + 0x40u <= len)
		{
			const uint32_t gw = ReadBE32(raw + gx2Off + 0x04u);
			const uint32_t gh = ReadBE32(raw + gx2Off + 0x08u);
			if (gw > 0u && gw <= 2048u && gh > 0u && gh <= 2048u)
			{
				w = gw;
				h = gh;
			}
			gx2Fmt = ReadBE32(raw + gx2Off + 0x14u);
			const uint32_t gx2ImgSz = ReadBE32(raw + gx2Off + 0x20u);
			if (gx2ImgSz > 0u && gx2ImgSz <= len - dataOff)
				imgSize = gx2ImgSz;
			tileMode = ReadBE32(raw + gx2Off + 0x30u);
			swizzle = ReadBE32(raw + gx2Off + 0x34u);
			pitch = ReadBE32(raw + gx2Off + 0x3Cu);
		}
		else
		{
			if (nutFmt == 0u) gx2Fmt = 0x31u;
			else if (nutFmt == 2u) gx2Fmt = 0x33u;
			else if (nutFmt == 14u || nutFmt == 17u) gx2Fmt = 0x1Au;
		}
		if (w == 0u || h == 0u || w > 2048u || h > 2048u)
			return false;

		const uint32_t baseFmt = gx2Fmt & 0xFFu;
		uint32_t bpp = 0u;
		uint32_t elemW = w;
		uint32_t elemH = h;
		if (baseFmt == 0x1Au)
		{
			bpp = 32u;
		}
		else if (baseFmt == 0x31u)
		{
			bpp = 64u;
			elemW = (w + 3u) / 4u;
			elemH = (h + 3u) / 4u;
		}
		else if (baseFmt == 0x33u)
		{
			bpp = 128u;
			elemW = (w + 3u) / 4u;
			elemH = (h + 3u) / 4u;
		}
		else
		{
			return false;
		}

		const uint32_t bsize = bpp >> 3u;
		const size_t linearBytes = static_cast<size_t>(elemW) * elemH * bsize;
		if (linearBytes == 0u || linearBytes > imgSize)
			return false;

		const uint8_t* src = raw + dataOff;
		std::vector<uint8_t> linear(linearBytes, 0u);
		if (tileMode == 4u)
		{
			const uint32_t effPitch = std::max(pitch, elemW);
			const uint32_t ps = (swizzle >> 8u) & 1u;
			const uint32_t bs = (swizzle >> 9u) & 3u;
			constexpr uint32_t macroW = 32u;
			constexpr uint32_t macroH = 16u;
			const uint32_t macroTilesPerRow = std::max(1u, effPitch / macroW);
			const uint32_t macroTileBytes = (bpp * macroW * macroH) >> 3u;
			for (uint32_t y = 0u; y < elemH; ++y)
			{
				const uint32_t ym = (y / macroH) * macroTilesPerRow;
				const uint32_t bn = (y >> 4u) & 3u;
				const uint32_t bnSw = (bn >> 1u) | ((bn & 1u) << 1u);
				for (uint32_t x = 0u; x < elemW; ++x)
				{
					const uint32_t elemOffset = (PixelIdxMicro(x, y, bpp) * bpp) >> 3u;
					uint32_t pipe = ((y >> 3u) ^ (x >> 3u)) & 1u;
					uint32_t bank = (bnSw ^ (x >> 3u)) & 3u;
					const uint32_t bp = ((pipe + 2u * bank) ^ (ps + 2u * bs)) & 7u;
					pipe = bp & 1u;
					bank = bp >> 1u;
					const uint32_t mto = ((x / macroW) + ym) * macroTileBytes;
					const uint32_t tot = elemOffset + (mto >> 3u);
					const uint32_t addr = ((tot & ~0xFFu) << 3u) | (bank << 9u) | (pipe << 8u) | (tot & 0xFFu);
					if (addr + bsize <= imgSize)
						std::memcpy(linear.data() + (static_cast<size_t>(y) * elemW + x) * bsize, src + addr, bsize);
				}
			}
		}
		else if (tileMode <= 1u || tileMode == 16u)
		{
			const uint32_t effPitch = std::max(pitch, elemW);
			const size_t srcStride = static_cast<size_t>(effPitch) * bsize;
			const size_t dstStride = static_cast<size_t>(elemW) * bsize;
			if (srcStride * elemH <= imgSize)
			{
				for (uint32_t y = 0u; y < elemH; ++y)
					std::memcpy(linear.data() + y * dstStride, src + y * srcStride, dstStride);
			}
			else
			{
				std::memcpy(linear.data(), src, linearBytes);
			}
		}
		else
		{
			return false;
		}

		outW = w;
		outH = h;
		if (baseFmt == 0x1Au)
			outRgba = std::move(linear);
		else if (baseFmt == 0x31u)
			DecodeBc1Rgba(linear.data(), w, h, elemW, outRgba);
		else
			DecodeBc3Rgba(linear.data(), w, h, elemW, outRgba);
		return true;
	}

	bool DecodeNtp3StockRgbaImpl(const uint8_t* raw, size_t len,
	                             uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba)
	{
		if (!raw || len < 2u || len > kMaxStockNutBytes)
			return false;
		std::vector<uint8_t> inflated;
		const uint8_t* buf = raw;
		size_t bufLen = len;
		if (raw[0] == 0x78u && (((static_cast<uint32_t>(raw[0]) << 8u) | raw[1]) % 31u) == 0u)
		{
			if (!InflateZlib(raw, len, 0u, inflated) || inflated.size() > kMaxStockNutBytes)
				return false;
			buf = inflated.data();
			bufLen = inflated.size();
		}
		if (bufLen < 0x60u || std::memcmp(buf, "NTP3", 4) != 0)
			return false;
		if (ReadBE16(buf + 6u) == 0u)
			return false;
		const uint32_t dataSize = ReadBE32(buf + 0x18u);
		const uint16_t nutFmt = ReadBE16(buf + 0x22u);
		const uint32_t w = ReadBE16(buf + 0x24u);
		const uint32_t h = ReadBE16(buf + 0x26u);
		if ((nutFmt != 14u && nutFmt != 17u) || w == 0u || h == 0u || w > 512u || h > 512u)
			return false;
		const size_t needed = static_cast<size_t>(w) * h * 4u;
		if (dataSize > 0u && needed > dataSize)
			return false;
		if (bufLen < needed + 0x50u)
			return false;
		const size_t dataOff = bufLen - needed;
		outW = w;
		outH = h;
		outRgba.resize(needed);
		for (size_t i = 0u; i < needed; i += 4u)
		{
			outRgba[i + 0u] = buf[dataOff + i + 1u];
			outRgba[i + 1u] = buf[dataOff + i + 2u];
			outRgba[i + 2u] = buf[dataOff + i + 3u];
			outRgba[i + 3u] = buf[dataOff + i + 0u];
		}
		return true;
	}

	uint32_t PngCrc32(const uint8_t* data, size_t len) noexcept
	{
		uint32_t c = 0xFFFFFFFFu;
		for (size_t i = 0u; i < len; ++i)
		{
			c ^= data[i];
			for (int bit = 0; bit < 8; ++bit)
				c = (c & 1u) ? ((c >> 1u) ^ 0xEDB88320u) : (c >> 1u);
		}
		return c ^ 0xFFFFFFFFu;
	}

	void AppendPngBe32(std::vector<uint8_t>& out, uint32_t v)
	{
		out.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
		out.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
		out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
		out.push_back(static_cast<uint8_t>(v & 0xFFu));
	}

	void AppendPngChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* payload, size_t payloadLen)
	{
		AppendPngBe32(out, static_cast<uint32_t>(payloadLen));
		const size_t typeStart = out.size();
		out.insert(out.end(), reinterpret_cast<const uint8_t*>(type), reinterpret_cast<const uint8_t*>(type) + 4u);
		if (payload && payloadLen > 0u)
			out.insert(out.end(), payload, payload + payloadLen);
		const uint32_t crc = PngCrc32(out.data() + typeStart, 4u + payloadLen);
		AppendPngBe32(out, crc);
	}

	bool EncodePngRgbaImpl(uint32_t w, uint32_t h, const uint8_t* rgba, size_t rgbaLen, std::vector<uint8_t>& outPng)
	{
		if (w == 0u || h == 0u || w > 2048u || h > 2048u || !rgba)
			return false;
		const size_t stride = static_cast<size_t>(w) * 4u;
		if (rgbaLen < stride * h)
			return false;
		std::vector<uint8_t> raw((stride + 1u) * h);
		for (uint32_t y = 0u; y < h; ++y)
		{
			const size_t rowOff = static_cast<size_t>(y) * (stride + 1u);
			raw[rowOff] = 0u; // PNG filter type 0 (None)
			std::memcpy(raw.data() + rowOff + 1u, rgba + static_cast<size_t>(y) * stride, stride);
		}
		uLongf compBound = compressBound(static_cast<uLong>(raw.size()));
		std::vector<uint8_t> idat(compBound);
		if (compress2(idat.data(), &compBound, raw.data(), static_cast<uLong>(raw.size()), 6) != Z_OK)
			return false;
		idat.resize(static_cast<size_t>(compBound));

		static constexpr uint8_t kPngSig[8] = { 137u, 80u, 78u, 71u, 13u, 10u, 26u, 10u };
		outPng.clear();
		outPng.reserve(64u + idat.size());
		outPng.insert(outPng.end(), kPngSig, kPngSig + sizeof(kPngSig));

		uint8_t ihdr[13]{};
		ihdr[0] = static_cast<uint8_t>((w >> 24u) & 0xFFu);
		ihdr[1] = static_cast<uint8_t>((w >> 16u) & 0xFFu);
		ihdr[2] = static_cast<uint8_t>((w >> 8u) & 0xFFu);
		ihdr[3] = static_cast<uint8_t>(w & 0xFFu);
		ihdr[4] = static_cast<uint8_t>((h >> 24u) & 0xFFu);
		ihdr[5] = static_cast<uint8_t>((h >> 16u) & 0xFFu);
		ihdr[6] = static_cast<uint8_t>((h >> 8u) & 0xFFu);
		ihdr[7] = static_cast<uint8_t>(h & 0xFFu);
		ihdr[8] = 8u; // 8-bit
		ihdr[9] = 6u; // RGBA
		AppendPngChunk(outPng, "IHDR", ihdr, sizeof(ihdr));
		AppendPngChunk(outPng, "IDAT", idat.data(), idat.size());
		AppendPngChunk(outPng, "IEND", nullptr, 0u);
		return true;
	}

	std::string AsciiLower(std::string_view s)
	{
		std::string out(s);
		for (char& ch : out)
		{
			if (ch >= 'A' && ch <= 'Z')
				ch = static_cast<char>(ch + ('a' - 'A'));
		}
		return out;
	}

	bool FileExistsNonEmpty(const std::filesystem::path& p) noexcept
	{
		std::error_code ec;
		if (!std::filesystem::is_regular_file(p, ec) || ec)
			return false;
		const auto sz = std::filesystem::file_size(p, ec);
		return !ec && sz >= 64u;
	}

	bool WriteFileAtomic(const std::filesystem::path& dst, const std::vector<uint8_t>& bytes) noexcept
	{
		std::error_code ec;
		std::filesystem::path tmp = dst;
		tmp += ".tmp";
		{
			std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
			if (!ofs.is_open())
				return false;
			ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
			if (!ofs.good())
			{
				ofs.close();
				std::filesystem::remove(tmp, ec);
				return false;
			}
		}
		std::filesystem::rename(tmp, dst, ec);
		if (ec)
		{
			std::filesystem::remove(dst, ec);
			ec.clear();
			std::filesystem::rename(tmp, dst, ec);
			if (ec)
			{
				std::filesystem::remove(tmp, ec);
				return false;
			}
		}
		return true;
	}

	struct Rf06StockEntry
	{
		uint32_t offset = 0u;
		uint32_t compSize = 0u;
		uint32_t decompSize = 0u;
		bool inAppend = false;
	};

	void ExtractVanillaStockIconsToCacheIfMissing(const std::unordered_map<uint32_t, LsEntry>& lsMap)
	{
		const char* envCache = std::getenv("FORGLORY_GAME_ASSETS_CACHE_DIR");
		const char* envOnline = std::getenv("FORGLORY_ONLINE_DIR");
		if (!envOnline || !envOnline[0])
			envOnline = std::getenv("SM4SHNET_ONLINE_DIR");
		const std::string userDataStr = ActiveSettings::GetUserDataPath().string();
		const std::filesystem::path stocksDir = ForGloryOnline::Hygiene::ResolveGameAssetsStocksCacheDir(
			envCache ? std::string_view(envCache) : std::string_view{},
			envOnline ? std::string_view(envOnline) : std::string_view{},
			userDataStr);
		if (stocksDir.empty())
			return;

		// Fast idempotent no-op when all 58 base stock PNGs (+ an alt) are already cached.
		bool allBasePresent = FileExistsNonEmpty(stocksDir / "mario_c1.png");
		if (allBasePresent)
		{
			for (const auto& spec : kVanillaStockSpecs)
			{
				if (!FileExistsNonEmpty(stocksDir / (std::string(spec.charKey) + ".png")))
				{
					allBasePresent = false;
					break;
				}
			}
		}
		if (allBasePresent)
			return;

		std::error_code ec;
		std::filesystem::create_directories(stocksDir, ec);
		if (ec)
			return;

		// Load /vol/content/patch/resource (contains both Base + Update/DLC stock_90 RF06 entries),
		// falling back to base /vol/content/resource or lsMap["resource"] if unpatched.
		std::vector<uint8_t> stockResRaw;
		if (auto opt = fsc_extractFile("/vol/content/patch/resource"); opt && !opt->empty() && opt->size() <= kMaxStockResourceBytes)
		{
			stockResRaw = std::move(*opt);
		}
		else if (auto optBase = fsc_extractFile("/vol/content/resource"); optBase && !optBase->empty() && optBase->size() <= kMaxStockResourceBytes)
		{
			stockResRaw = std::move(*optBase);
		}
		else if (const auto it = lsMap.find(LsCrc32("resource")); it != lsMap.end() && it->second.size <= kMaxStockResourceBytes)
		{
			char dtPath[32];
			std::snprintf(dtPath, sizeof(dtPath), "/vol/content/dt0%u", static_cast<unsigned>(it->second.dtIndex));
			(void)ReadFscSlice(dtPath, it->second.offset, it->second.size, stockResRaw);
		}

		std::unordered_map<std::string, Rf06StockEntry> stockRf;
		if (!stockResRaw.empty())
		{
			std::unordered_map<std::string, ResEntry> fullMap;
			if (ParseResourceIndex(stockResRaw, fullMap))
			{
				for (const auto& [fullPath, re] : fullMap)
				{
					if (re.csize == 0u || re.dsize == 0u || re.dsize > kMaxStockNutBytes)
						continue;
					const size_t slash = fullPath.rfind('/');
					const std::string_view fname = (slash != std::string::npos)
						? std::string_view(fullPath).substr(slash + 1u)
						: std::string_view(fullPath);
					std::string lower = AsciiLower(fname);
					if (lower.rfind("stock_90_", 0u) != 0u)
						continue;
					if (lower.size() > 4u && lower.compare(lower.size() - 4u, 4u, ".nut") == 0)
						lower.resize(lower.size() - 4u);
					if (lower.size() < 12u || lower[lower.size() - 3u] != '_' || lower[lower.size() - 2u] != '0' ||
					    lower.back() < '1' || lower.back() > '8')
						continue;
					const bool inAppend = (fullPath.find("/append/") != std::string::npos);
					auto it = stockRf.find(lower);
					if (it == stockRf.end() || inAppend)
						stockRf[std::move(lower)] = Rf06StockEntry{ re.offset, re.csize, re.dsize, inAppend };
				}
			}
		}

		const auto stockPackIt = lsMap.find(LsCrc32("data/ui/replace/chr/stock_90/packed"));
		const bool hasAppendPack = fsc_doesFileExist("/vol/content/patch/data/ui/replace/append/chr/packed");

		size_t writtenFiles = 0u;
		size_t skippedExisting = 0u;
		size_t writtenBytes = 0u;

		for (const auto& spec : kVanillaStockSpecs)
		{
			const int maxAlts = spec.isMii ? 1 : 8;
			std::string capPrefix(spec.prefix);
			if (!capPrefix.empty() && capPrefix[0] >= 'a' && capPrefix[0] <= 'z')
				capPrefix[0] = static_cast<char>(capPrefix[0] - ('a' - 'A'));

			for (int costume = 0; costume < maxAlts; ++costume)
			{
				if (writtenFiles >= kMaxStockFilesPerRun || writtenBytes >= kMaxStockBytesPerRun)
					break;

				const std::string stockKey = (costume == 0)
					? std::string(spec.charKey)
					: (std::string(spec.charKey) + "_c" + std::to_string(costume));
				const std::filesystem::path outPath = stocksDir / (stockKey + ".png");
				if (FileExistsNonEmpty(outPath))
				{
					++skippedExisting;
					continue;
				}

				char suffix[8];
				std::snprintf(suffix, sizeof(suffix), "_%02d", costume + 1);
				const std::string stem = std::string("stock_90_") + spec.prefix + suffix;
				const std::string capStem = std::string("stock_90_") + capPrefix + suffix;

				std::vector<uint8_t> nutBytes;
				// 1. Loose patch override first (matches smash4_stock_extractor.ts precedence).
				const std::string loose1 = "/vol/content/patch/data/ui/replace/chr/stock_90/" + stem + ".nut";
				const std::string loose2 = "/vol/content/patch/data/ui/replace/chr/stock_90/" + capStem + ".nut";
				if (auto opt = fsc_extractFile(loose1.c_str()); opt && !opt->empty() && opt->size() <= kMaxStockNutBytes)
				{
					nutBytes = std::move(*opt);
				}
				else if (auto opt2 = fsc_extractFile(loose2.c_str()); opt2 && !opt2->empty() && opt2->size() <= kMaxStockNutBytes)
				{
					nutBytes = std::move(*opt2);
				}
				else if (const auto rfIt = stockRf.find(stem); rfIt != stockRf.end())
				{
					const Rf06StockEntry& rf = rfIt->second;
					std::vector<uint8_t> chunk;
					bool gotChunk = false;
					if (rf.inAppend && hasAppendPack)
					{
						gotChunk = ReadFscSlice("/vol/content/patch/data/ui/replace/append/chr/packed",
							rf.offset, rf.compSize, chunk);
					}
					else if (!rf.inAppend && stockPackIt != lsMap.end())
					{
						char dtPath[32];
						std::snprintf(dtPath, sizeof(dtPath), "/vol/content/dt0%u",
							static_cast<unsigned>(stockPackIt->second.dtIndex));
						gotChunk = ReadFscSlice(dtPath, stockPackIt->second.offset + rf.offset, rf.compSize, chunk);
					}
					if (gotChunk && !chunk.empty())
					{
						if (rf.compSize != rf.decompSize && chunk.size() >= 2u && chunk[0] == 0x78u)
						{
							if (!InflateZlib(chunk.data(), chunk.size(), rf.decompSize, nutBytes))
								nutBytes.clear();
						}
						else
						{
							nutBytes = std::move(chunk);
						}
					}
				}
				if (nutBytes.empty() || nutBytes.size() > kMaxStockNutBytes)
					continue;

				uint32_t imgW = 0u, imgH = 0u;
				std::vector<uint8_t> rgba;
				if (!DecodeStockNutRgba(nutBytes.data(), nutBytes.size(), imgW, imgH, rgba))
					continue;

				std::vector<uint8_t> pngBytes;
				if (!EncodePngRgba(imgW, imgH, rgba.data(), rgba.size(), pngBytes))
					continue;
				if (writtenBytes + pngBytes.size() > kMaxStockBytesPerRun)
					break;

				if (WriteFileAtomic(outPath, pngBytes))
				{
					++writtenFiles;
					writtenBytes += pngBytes.size();
				}
			}
		}

		if (writtenFiles > 0u)
		{
			cemuLog_log(LogType::Force,
				"[Smash4Theme] Cached {} Smash 4 stock icons ({} KB) to '{}' (skippedExisting={})",
				writtenFiles, writtenBytes / 1024u, stocksDir.string(), skippedExisting);
		}
	}

	void LoaderWorker()
	{
		if (!fsc_doesFileExist("/vol/content/ls"))
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] /vol/content/ls not found in LoaderWorker");
			g_loadState.store(0, std::memory_order_release);
			return;
		}
		// Probe active patch/mod chara.lm immediately on background thread so CSS never stalls on VFS/zlib.
		ProbeCharaLmHeaderMetrics(nullptr, nullptr);

		auto lsOpt = fsc_extractFile("/vol/content/ls");
		if (!lsOpt || lsOpt->size() < 8)
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] Failed to extract /vol/content/ls (hasOpt={}, sz={})", lsOpt.has_value(), lsOpt ? lsOpt->size() : 0);
			g_loadState.store(3, std::memory_order_release);
			return;
		}
		const uint32_t count = ReadLE32(lsOpt->data() + 4);
		if (8 + static_cast<size_t>(count) * 16 > lsOpt->size())
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] Invalid ls table count={} sz={}", count, lsOpt->size());
			g_loadState.store(3, std::memory_order_release);
			return;
		}
		std::unordered_map<uint32_t, LsEntry> lsMap;
		lsMap.reserve(count);
		for (uint32_t i = 0; i < count; ++i)
		{
			const uint8_t* e = lsOpt->data() + 8 + i * 16;
			lsMap[ReadLE32(e)] = LsEntry{ ReadLE32(e + 4), ReadLE32(e + 8), ReadLE16(e + 12) };
		}

		const auto resLsIt = lsMap.find(LsCrc32("resource(us_en)"));
		if (resLsIt == lsMap.end())
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] 'resource(us_en)' not found in ls (entries={}, crc=0x{:08x})", count, LsCrc32("resource(us_en)"));
			g_loadState.store(3, std::memory_order_release);
			return;
		}
		char resDt[32];
		std::snprintf(resDt, sizeof(resDt), "/vol/content/dt0%u", static_cast<unsigned>(resLsIt->second.dtIndex));
		std::vector<uint8_t> resRaw;
		if (!ReadFscSlice(resDt, resLsIt->second.offset, resLsIt->second.size, resRaw))
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] Failed ReadFscSlice({}, off={}, sz={})", resDt, resLsIt->second.offset, resLsIt->second.size);
			g_loadState.store(3, std::memory_order_release);
			return;
		}
		std::unordered_map<std::string, ResEntry> resMap;
		if (!ParseResourceIndex(resRaw, resMap))
		{
			cemuLog_log(LogType::Force, "[Smash4Theme] Failed ParseResourceIndex(sz={})", resRaw.size());
			g_loadState.store(3, std::memory_order_release);
			return;
		}

		// Extract fonts from data/ui/font/packed (~1.6 MB)
		std::vector<uint8_t> fontPack;
		std::string fontPackKey;
		const std::string kFontPack = "data/ui/font/packed";

		std::vector<uint8_t> fgbBuf, nutBuf;
		DecodedImage img;
		ExtractedBitmapFont folkDisp, folkSmall, gothicBody, gothicSmall, extraIcons;
		bool okFolk = false, okGothic = false, okExtra = false;

		if (ReadResourceBlob(resMap, lsMap, "/ui/font/lumen/static/Folk/Folk.fgb", kFontPack, fontPack, fontPackKey, fgbBuf) &&
		    ReadResourceBlob(resMap, lsMap, "/ui/font/lumen/static/Folk/Folk_00000000.nut", kFontPack, fontPack, fontPackKey, nutBuf) &&
		    DecodeFontNut(nutBuf, true, img))
		{
			okFolk = BuildExtractedFont(fgbBuf, img, 40.0f, false, true, folkDisp) &&
			         BuildExtractedFont(fgbBuf, img, 20.0f, false, true, folkSmall);
		}

		if (ReadResourceBlob(resMap, lsMap, "/ui/font/lumen/static/Gothic/Gothic.fgb", kFontPack, fontPack, fontPackKey, fgbBuf) &&
		    ReadResourceBlob(resMap, lsMap, "/ui/font/lumen/static/Gothic/Gothic_00000000.nut", kFontPack, fontPack, fontPackKey, nutBuf) &&
		    DecodeFontNut(nutBuf, true, img))
		{
			okGothic = BuildExtractedFont(fgbBuf, img, 28.0f, false, false, gothicBody) &&
			           BuildExtractedFont(fgbBuf, img, 18.0f, false, false, gothicSmall);
		}

		if (ReadResourceBlob(resMap, lsMap, "/ui/font/lumen_extra/lumen_extra.fgb", kFontPack, fontPack, fontPackKey, fgbBuf) &&
		    ReadResourceBlob(resMap, lsMap, "/ui/font/lumen_extra/lumen_extra_00000000.nut", kFontPack, fontPack, fontPackKey, nutBuf) &&
		    DecodeFontNut(nutBuf, false, img))
		{
			okExtra = BuildExtractedFont(fgbBuf, img, 24.0f, true, false, extraIcons);
		}

		Palette pal{};
		ExtractPaletteFromGame(resMap, lsMap, pal);
		ProbeCharaLmHeaderMetrics(&resMap, &lsMap);
		ProbeUiCharacterDbCostumeCounts(&resMap, &lsMap);

		size_t nFolk = 0, nFolkSmall = 0, nGothicBody = 0, nGothicSmall = 0, nIcons = 0;
		{
			std::lock_guard lk(g_mtx);
			g_palette = pal;
			if (okFolk)
			{
				g_folkDisplay = std::move(folkDisp);
				g_folkSmall = std::move(folkSmall);
			}
			if (okGothic)
			{
				g_gothicBody = std::move(gothicBody);
				g_gothicSmall = std::move(gothicSmall);
			}
			if (okExtra) g_extraIcons = std::move(extraIcons);
			nFolk = okFolk ? g_folkDisplay.glyphs.size() : 0;
			nFolkSmall = okFolk ? g_folkSmall.glyphs.size() : 0;
			nGothicBody = okGothic ? g_gothicBody.glyphs.size() : 0;
			nGothicSmall = okGothic ? g_gothicSmall.glyphs.size() : 0;
			nIcons = okExtra ? g_extraIcons.glyphs.size() : 0;
		}

		const bool anyFont = okFolk || okGothic || okExtra;
		g_loadState.store(anyFont ? 2 : 3, std::memory_order_release);
		if (anyFont)
			ImGui_MarkCustomAtlasDirty();

		cemuLog_log(LogType::Force,
			"[Smash4Theme] Extracted Smash 4 UI assets (Folk={} [{}g/{}g], Gothic={} [{}g/{}g], Icons={} [{}g], paletteLm={})",
			okFolk ? 1 : 0, nFolk, nFolkSmall,
			okGothic ? 1 : 0, nGothicBody, nGothicSmall,
			okExtra ? 1 : 0, nIcons,
			pal.extractedFromGame ? 1 : 0);

		// Extract 58 Vanilla stock_90 PNGs once from mounted /vol/content VFS into
		// <userData>/game-assets-cache/stocks/ if missing (enables launcher stock icons for
		// encrypted WUP and .wua installs without duplicating crypto in Node, #285).
		// Runs strictly on this background thread AFTER in-game fonts are already published.
		ExtractVanillaStockIconsToCacheIfMissing(lsMap);
	}

	void RegisterOneFont(ImFontAtlas* atlas, void* fallbackTtfData, int fallbackTtfSize, ExtractedBitmapFont& f)
	{
		if (f.glyphs.empty() || f.imFont != nullptr)
			return;
		static const ImWchar kSpaceOnlyRange[] = { 0x0020, 0x0020, 0 };
		ImFontConfig cfg{};
		cfg.FontDataOwnedByAtlas = false;
		cfg.OversampleH = 1;
		cfg.OversampleV = 1;
		f.imFont = atlas->AddFontFromMemoryTTF(fallbackTtfData, fallbackTtfSize, f.targetSize, &cfg, kSpaceOnlyRange);
		if (!f.imFont)
			return;
		for (auto& g : f.glyphs)
		{
			const ImVec2 off(g.bearX, f.ascent - g.bearY);
			g.customRectIdx = atlas->AddCustomRectFontGlyph(
				f.imFont, g.cp, g.w + 2 * kGlyphAtlasPad, g.h + 2 * kGlyphAtlasPad, g.advance, off);
		}
	}

	void FixMetricsAndStampOneFont(ImFontAtlas* atlas, unsigned char* rgbaPixels, int atlasW, int atlasH,
	                               ExtractedBitmapFont& f)
	{
		if (!f.imFont || f.glyphs.empty())
			return;
		f.imFont->Ascent = f.ascent;
		f.imFont->Descent = f.descent;
		if (ImFontGlyph* sp = const_cast<ImFontGlyph*>(f.imFont->FindGlyphNoFallback(0x0020u)))
			sp->AdvanceX = f.spaceAdvance;
		const uint8_t padRgb = f.isTintableWhiteMask ? 255u : 0u;
		for (const auto& g : f.glyphs)
		{
			if (g.customRectIdx < 0 || g.customRectIdx >= atlas->CustomRects.Size)
				continue;
			const ImFontAtlasCustomRect* rect = atlas->GetCustomRectByIndex(g.customRectIdx);
			if (!rect || !rect->IsPacked())
				continue;

			// 1. Clear the entire packed rect (including the 2px moat on all 4 sides) to alpha=0.
			//    Use RGB=255 for tintable white-mask text fonts (matching ImFontAtlas::GetTexDataAsRGBA32)
			//    to avoid dark bilinear fringes, and RGB=0 for black-outlined lumen_extra icons.
			const int rx0 = std::max(0, static_cast<int>(rect->X));
			const int ry0 = std::max(0, static_cast<int>(rect->Y));
			const int rx1 = std::min(atlasW, static_cast<int>(rect->X) + static_cast<int>(rect->Width));
			const int ry1 = std::min(atlasH, static_cast<int>(rect->Y) + static_cast<int>(rect->Height));
			for (int py = ry0; py < ry1; ++py)
			{
				uint8_t* dstRow = rgbaPixels + (static_cast<size_t>(py) * atlasW + rx0) * 4;
				for (int px = rx0; px < rx1; ++px, dstRow += 4)
				{
					dstRow[0] = padRgb;
					dstRow[1] = padRgb;
					dstRow[2] = padRgb;
					dstRow[3] = 0u;
				}
			}

			// 2. Stamp the glyph pixels strictly inside the padded inner sub-rect.
			const int innerX = static_cast<int>(rect->X) + kGlyphAtlasPad;
			const int innerY = static_cast<int>(rect->Y) + kGlyphAtlasPad;
			if (innerX >= 0 && innerX < atlasW && g.w > 0 && g.h > 0 &&
			    g.rgba.size() >= static_cast<size_t>(g.w) * g.h * 4)
			{
				const int copyW = std::min(g.w, atlasW - innerX);
				for (int row = 0; row < g.h; ++row)
				{
					const int dstY = innerY + row;
					if (dstY < 0 || dstY >= atlasH)
						continue;
					std::memcpy(
						rgbaPixels + (static_cast<size_t>(dstY) * atlasW + innerX) * 4,
						g.rgba.data() + static_cast<size_t>(row) * g.w * 4,
						static_cast<size_t>(copyW) * 4);
				}
			}

			// 3. Tighten ImFontGlyph geometry AND UVs strictly to the inner [g.w x g.h] glyph rect.
			if (ImFontGlyph* ig = const_cast<ImFontGlyph*>(f.imFont->FindGlyphNoFallback(g.cp)))
			{
				ig->X0 = g.bearX;
				ig->X1 = g.bearX + static_cast<float>(g.w);
				ig->Y0 = f.ascent - g.bearY;
				ig->Y1 = ig->Y0 + static_cast<float>(g.h);
				ig->U0 = static_cast<float>(innerX) * atlas->TexUvScale.x;
				ig->V0 = static_cast<float>(innerY) * atlas->TexUvScale.y;
				ig->U1 = static_cast<float>(innerX + g.w) * atlas->TexUvScale.x;
				ig->V1 = static_cast<float>(innerY + g.h) * atlas->TexUvScale.y;
				ig->AdvanceX = g.advance;
			}
		}
		f.imFont->BuildLookupTable();
	}
} // namespace

void RequestLoad() noexcept
{
	if (!g_hookRegistered.exchange(true, std::memory_order_acq_rel))
		ImGui_SetCustomAtlasHook(&RegisterAtlasFonts, &StampAtlasPixels, &ClearAtlasRefs);

	int expected = 0;
	if (!g_loadState.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
		return;
	if (!fsc_doesFileExist("/vol/content/ls"))
	{
		static std::atomic<bool> s_loggedMissing{ false };
		if (!s_loggedMissing.exchange(true, std::memory_order_relaxed))
			cemuLog_log(LogType::Force, "[Smash4Theme] RequestLoad: /vol/content/ls not yet mounted");
		g_loadState.store(0, std::memory_order_release);
		return;
	}
	cemuLog_log(LogType::Force, "[Smash4Theme] RequestLoad: starting extraction thread");
	if (g_loaderThread.joinable())
		g_loaderThread.join();
	g_loaderThread = std::thread(&LoaderWorker);
}

const Palette& GetPalette() noexcept
{
	return g_palette;
}

Smash4Online::CssHeaderLayoutMetrics GetCssHeaderLayoutMetrics() noexcept
{
	if (!g_cssMetricsProbed.load(std::memory_order_acquire) ||
	    g_cssMetricsPackSig.load(std::memory_order_acquire) != ComputeActiveGraphicPackSig())
		ProbeCharaLmHeaderMetrics(nullptr, nullptr);
	std::lock_guard lk(g_mtx);
	return g_cssHeaderMetrics;
}

Smash4Online::CssChromePlan GetCssChromePlan() noexcept
{
	if (!g_cssMetricsProbed.load(std::memory_order_acquire) ||
	    g_cssMetricsPackSig.load(std::memory_order_acquire) != ComputeActiveGraphicPackSig())
		ProbeCharaLmHeaderMetrics(nullptr, nullptr);
	std::lock_guard lk(g_mtx);
	return g_cssChromePlan;
}

uint8_t GetFighterCostumeCount(uint8_t fighterId) noexcept
{
	if (!g_uiCharDbProbed.load(std::memory_order_acquire) ||
	    g_uiCharDbPackSig.load(std::memory_order_acquire) != ComputeActiveGraphicPackSig())
		ProbeUiCharacterDbCostumeCounts(nullptr, nullptr);
	uint8_t cnt = 0u;
	{
		std::lock_guard lk(g_mtx);
		cnt = g_uiCharDbCostumeCounts[fighterId];
	}
	if (cnt >= 1u && cnt <= 254u)
		return cnt;
	return (fighterId == 39u) ? 16u : 8u;
}

Fonts GetFonts() noexcept
{
	Fonts out;
	if (!g_fontsRegisteredInAtlas.load(std::memory_order_acquire))
		return out;
	std::lock_guard lk(g_mtx);
	out.display = g_folkDisplay.imFont;
	out.displaySmall = g_folkSmall.imFont;
	out.body = g_gothicBody.imFont;
	out.small = g_gothicSmall.imFont;
	out.icons = g_extraIcons.imFont;
	out.ready = (out.display != nullptr || out.body != nullptr);
	return out;
}

ImWchar ButtonIconCodepoint(const char* label, bool isGc) noexcept
{
	if (!label)
		return 0;
	if (std::strcmp(label, "A") == 0) return 0xE300u;
	if (std::strcmp(label, "B") == 0) return 0xE301u;
	if (std::strcmp(label, "X") == 0) return 0xE302u;
	if (std::strcmp(label, "Y") == 0) return 0xE303u;
	if (std::strcmp(label, "L") == 0) return isGc ? 0xE3A4u : 0xE304u;
	if (std::strcmp(label, "R") == 0) return isGc ? 0xE3A5u : 0xE305u;
	if (std::strcmp(label, "Z") == 0) return isGc ? 0xE3A3u : 0u;
	if (std::strcmp(label, "D-Pad") == 0) return 0xE306u;
	if (std::strcmp(label, "+") == 0) return 0xE345u;
	if (std::strcmp(label, "-") == 0) return 0xE346u;
	return 0;
}

void RegisterAtlasFonts(ImFontAtlas* atlas, void* fallbackTtfData, int fallbackTtfSize)
{
	if (g_loadState.load(std::memory_order_acquire) != 2 || !atlas || !fallbackTtfData || fallbackTtfSize <= 0)
		return;
	std::lock_guard lk(g_mtx);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_folkDisplay);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_folkSmall);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_gothicBody);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_gothicSmall);
	RegisterOneFont(atlas, fallbackTtfData, fallbackTtfSize, g_extraIcons);
	g_fontsRegisteredInAtlas.store(true, std::memory_order_release);
}

void StampAtlasPixels(ImFontAtlas* atlas, unsigned char* rgbaPixels, int atlasW, int atlasH)
{
	if (!g_fontsRegisteredInAtlas.load(std::memory_order_acquire) || !atlas || !rgbaPixels || atlasW <= 0 || atlasH <= 0)
		return;
	std::lock_guard lk(g_mtx);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_folkDisplay);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_folkSmall);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_gothicBody);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_gothicSmall);
	FixMetricsAndStampOneFont(atlas, rgbaPixels, atlasW, atlasH, g_extraIcons);
}

void ClearAtlasRefs()
{
	if (g_loaderThread.joinable())
		g_loaderThread.join();
	std::lock_guard lk(g_mtx);
	g_folkDisplay.imFont = nullptr;
	g_folkSmall.imFont = nullptr;
	g_gothicBody.imFont = nullptr;
	g_gothicSmall.imFont = nullptr;
	g_extraIcons.imFont = nullptr;
	g_fontsRegisteredInAtlas.store(false, std::memory_order_release);
}

bool DecodeStockNutRgba(const uint8_t* data, size_t size,
                        uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba)
{
	if (DecodeNtwuStockRgbaImpl(data, size, outW, outH, outRgba))
		return true;
	return DecodeNtp3StockRgbaImpl(data, size, outW, outH, outRgba);
}

bool EncodePngRgba(uint32_t w, uint32_t h, const uint8_t* rgba, size_t rgbaLen,
                   std::vector<uint8_t>& outPng)
{
	return EncodePngRgbaImpl(w, h, rgba, rgbaLen, outPng);
}

} // namespace Smash4Theme
