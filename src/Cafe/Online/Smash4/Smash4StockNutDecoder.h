#pragma once

// Pure, bounded Smash 4 Wii U stock icon (.nut NTWU/NTP3) decoder, bounded zlib
// inflater, and minimal RGBA8 PNG encoder shared by Smash4Theme::LoaderWorker (#285)
// and unit/fuzz tests. Zero CemuCafe/ImGui dependencies.

#include <zlib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace Smash4Theme::StockCodec
{
	inline constexpr size_t kMaxStockNutBytes = 4u * 1024u * 1024u;
	inline constexpr size_t kMaxStockResourceBytes = 32u * 1024u * 1024u;
	inline constexpr uint32_t kMaxStockPitch = 4096u;

	inline uint16_t ReadLE16(const uint8_t* p) noexcept { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
	inline uint32_t ReadLE32(const uint8_t* p) noexcept
	{
		return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
		       (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
	}
	inline uint16_t ReadBE16(const uint8_t* p) noexcept { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
	inline uint32_t ReadBE32(const uint8_t* p) noexcept
	{
		return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
		       (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
	}

	inline uint32_t PixelIdxMicro(uint32_t x, uint32_t y, uint32_t bpp) noexcept
	{
		if (bpp == 64u)
			return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
			       (((x >> 1) & 1u) << 2) | ((y & 1u) << 1) | (x & 1u);
		if (bpp == 128u)
			return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
			       (((x >> 1) & 1u) << 2) | ((x & 1u) << 1) | (y & 1u);
		return (((y >> 2) & 1u) << 5) | (((y >> 1) & 1u) << 4) | (((x >> 2) & 1u) << 3) |
		       ((y & 1u) << 2) | (((x >> 1) & 1u) << 1) | (x & 1u);
	}

	inline void DecodeBcAlphaBlock(const uint8_t blk[8], uint8_t out[16]) noexcept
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
			lut[6] = 0u;
			lut[7] = 255u;
		}
		uint64_t bits = 0u;
		for (int i = 0; i < 6; ++i)
			bits |= static_cast<uint64_t>(blk[2 + i]) << (8 * i);
		for (int i = 0; i < 16; ++i)
			out[i] = lut[(bits >> (3 * i)) & 7u];
	}

	// Strictly bounded zlib inflate: NEVER allocates past maxOutputBytes and rejects
	// decompression bombs inside the inflate() loop BEFORE growing out.
	inline bool InflateZlibBounded(const uint8_t* src, size_t srcLen, size_t expectedSize,
	                               size_t maxOutputBytes, std::vector<uint8_t>& out)
	{
		out.clear();
		if (!src || srcLen < 2u || src[0] != 0x78u || maxOutputBytes == 0u)
			return false;
		if (expectedSize > maxOutputBytes)
			return false;
		const size_t initialCap = (expectedSize > 0u)
			? expectedSize
			: std::min<size_t>(std::max<size_t>(srcLen <= (maxOutputBytes / 4u) ? (srcLen * 4u) : maxOutputBytes, 256u),
			                   maxOutputBytes);
		out.resize(initialCap);

		z_stream zs{};
		zs.next_in = const_cast<Bytef*>(src);
		zs.avail_in = static_cast<uInt>(std::min<size_t>(srcLen, static_cast<size_t>(UINT32_MAX)));
		if (inflateInit(&zs) != Z_OK)
		{
			out.clear();
			return false;
		}
		size_t totalOut = 0u;
		for (;;)
		{
			if (totalOut >= out.size())
			{
				if (out.size() >= maxOutputBytes)
				{
					// Output reached maxOutputBytes without Z_STREAM_END: probe up to 1 byte on stack
					// to distinguish exact-cap stream termination (trailing adler32) from >cap bomb.
					uint8_t probeByte = 0u;
					zs.next_out = &probeByte;
					zs.avail_out = 1u;
					const int prc = inflate(&zs, Z_NO_FLUSH);
					const bool producedExtra = (zs.avail_out == 0u);
					inflateEnd(&zs);
					if (prc == Z_STREAM_END && !producedExtra)
					{
						out.resize(totalOut);
						return true;
					}
					out.clear();
					return false;
				}
				const size_t doubled = (out.size() <= (maxOutputBytes / 2u))
					? (out.size() * 2u)
					: maxOutputBytes;
				const size_t grown = std::min<size_t>(maxOutputBytes, std::max<size_t>(doubled, out.size() + 1024u));
				out.resize(grown);
			}
			const size_t avail = std::min<size_t>(out.size() - totalOut, static_cast<size_t>(UINT32_MAX));
			zs.next_out = out.data() + totalOut;
			zs.avail_out = static_cast<uInt>(avail);
			const int rc = inflate(&zs, Z_NO_FLUSH);
			totalOut += (avail - static_cast<size_t>(zs.avail_out));
			if (totalOut > maxOutputBytes)
			{
				inflateEnd(&zs);
				out.clear();
				return false;
			}
			if (rc == Z_STREAM_END)
				break;
			if (rc != Z_OK)
			{
				inflateEnd(&zs);
				out.clear();
				return false;
			}
		}
		out.resize(totalOut);
		inflateEnd(&zs);
		return true;
	}

	inline void DecodeRgb565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b) noexcept
	{
		const uint32_t r5 = (c >> 11u) & 0x1Fu;
		const uint32_t g6 = (c >> 5u) & 0x3Fu;
		const uint32_t b5 = c & 0x1Fu;
		r = static_cast<uint8_t>((r5 << 3u) | (r5 >> 2u));
		g = static_cast<uint8_t>((g6 << 2u) | (g6 >> 4u));
		b = static_cast<uint8_t>((b5 << 3u) | (b5 >> 2u));
	}

	inline void DecodeBc1Rgba(const uint8_t* blocks, uint32_t w, uint32_t h, uint32_t bw, std::vector<uint8_t>& outRgba)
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

	inline void DecodeBc3Rgba(const uint8_t* blocks, uint32_t w, uint32_t h, uint32_t bw, std::vector<uint8_t>& outRgba)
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

	inline bool DecodeNtwuStockRgbaImpl(const uint8_t* raw, size_t len,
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
		if (w == 0u || h == 0u || w > 2048u || h > 2048u || pitch > kMaxStockPitch)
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
			const uint64_t effPitch = std::max<uint64_t>(pitch, elemW);
			const uint64_t ps = (swizzle >> 8u) & 1u;
			const uint64_t bs = (swizzle >> 9u) & 3u;
			constexpr uint64_t macroW = 32u;
			constexpr uint64_t macroH = 16u;
			const uint64_t macroTilesPerRow = std::max<uint64_t>(1u, effPitch / macroW);
			const uint64_t macroTileBytes = (static_cast<uint64_t>(bpp) * macroW * macroH) >> 3u;
			const uint64_t imgSz64 = static_cast<uint64_t>(imgSize);
			for (uint32_t y = 0u; y < elemH; ++y)
			{
				const uint64_t ym = (static_cast<uint64_t>(y) / macroH) * macroTilesPerRow;
				const uint64_t bn = (y >> 4u) & 3u;
				const uint64_t bnSw = (bn >> 1u) | ((bn & 1u) << 1u);
				for (uint32_t x = 0u; x < elemW; ++x)
				{
					const uint64_t elemOffset = (static_cast<uint64_t>(PixelIdxMicro(x, y, bpp)) * bpp) >> 3u;
					uint64_t pipe = ((y >> 3u) ^ (x >> 3u)) & 1u;
					uint64_t bank = (bnSw ^ (x >> 3u)) & 3u;
					const uint64_t bp = ((pipe + 2u * bank) ^ (ps + 2u * bs)) & 7u;
					pipe = bp & 1u;
					bank = bp >> 1u;
					const uint64_t mto = ((static_cast<uint64_t>(x) / macroW) + ym) * macroTileBytes;
					const uint64_t tot = elemOffset + (mto >> 3u);
					const uint64_t addr = ((tot & ~0xFFull) << 3u) | (bank << 9u) | (pipe << 8u) | (tot & 0xFFull);
					if (addr <= imgSz64 && static_cast<uint64_t>(bsize) <= imgSz64 - addr)
						std::memcpy(linear.data() + (static_cast<size_t>(y) * elemW + x) * bsize, src + addr, bsize);
				}
			}
		}
		else if (tileMode <= 1u || tileMode == 16u)
		{
			const uint64_t effPitch = std::max<uint64_t>(pitch, elemW);
			const uint64_t srcStride = effPitch * bsize;
			const size_t dstStride = static_cast<size_t>(elemW) * bsize;
			if (srcStride <= static_cast<uint64_t>(imgSize) &&
			    srcStride * static_cast<uint64_t>(elemH) <= static_cast<uint64_t>(imgSize))
			{
				for (uint32_t y = 0u; y < elemH; ++y)
					std::memcpy(linear.data() + y * dstStride, src + static_cast<size_t>(y * srcStride), dstStride);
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

	inline bool DecodeNtp3StockRgbaImpl(const uint8_t* raw, size_t len,
	                                    uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba)
	{
		if (!raw || len < 2u || len > kMaxStockNutBytes)
			return false;
		std::vector<uint8_t> inflated;
		const uint8_t* buf = raw;
		size_t bufLen = len;
		if (raw[0] == 0x78u && (((static_cast<uint32_t>(raw[0]) << 8u) | raw[1]) % 31u) == 0u)
		{
			if (!InflateZlibBounded(raw, len, 0u, kMaxStockNutBytes, inflated))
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

	inline bool DecodeStockNutRgba(const uint8_t* data, size_t size,
	                               uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba)
	{
		if (DecodeNtwuStockRgbaImpl(data, size, outW, outH, outRgba))
			return true;
		return DecodeNtp3StockRgbaImpl(data, size, outW, outH, outRgba);
	}

	inline uint32_t PngCrc32(const uint8_t* data, size_t len) noexcept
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

	inline void AppendPngBe32(std::vector<uint8_t>& out, uint32_t v)
	{
		out.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
		out.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
		out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
		out.push_back(static_cast<uint8_t>(v & 0xFFu));
	}

	inline void AppendPngChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* payload, size_t payloadLen)
	{
		AppendPngBe32(out, static_cast<uint32_t>(payloadLen));
		const size_t typeStart = out.size();
		out.insert(out.end(), reinterpret_cast<const uint8_t*>(type), reinterpret_cast<const uint8_t*>(type) + 4u);
		if (payload && payloadLen > 0u)
			out.insert(out.end(), payload, payload + payloadLen);
		const uint32_t crc = PngCrc32(out.data() + typeStart, 4u + payloadLen);
		AppendPngBe32(out, crc);
	}

	inline bool EncodePngRgba(uint32_t w, uint32_t h, const uint8_t* rgba, size_t rgbaLen, std::vector<uint8_t>& outPng)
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
} // namespace Smash4Theme::StockCodec
