#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

namespace LatteBootSplashTga
{
	// Retail Wii U bootTvTex.tga (1280x720x3) is ~2.76 MiB; cap at 64 MiB so corrupt/oversized
	// splash assets or tight pagefile/commit limits never trigger an uncaught std::bad_alloc SIGABRT (#572).
	inline constexpr uint32_t kMaxBootSplashTgaBytes = 64u * 1024u * 1024u;
	inline constexpr uint16_t kMaxBootSplashTgaDim = 8192u;

	inline constexpr bool IsValidBootSplashTgaFileSize(uint32_t fileBytes) noexcept
	{
		return fileBytes > 18u && fileBytes <= kMaxBootSplashTgaBytes;
	}

	inline bool DecodeBootSplashTgaSafe(const std::vector<uint8_t>& buffer,
	                                    uint8_t& outImageTypeCode,
	                                    uint16_t& outWidth,
	                                    uint16_t& outHeight,
	                                    uint8_t& outBitCount,
	                                    std::vector<uint8_t>& outRgb) noexcept
	{
		outImageTypeCode = 0u;
		outWidth = 0u;
		outHeight = 0u;
		outBitCount = 0u;
		outRgb.clear();

		if (buffer.size() <= 18u || buffer.size() > static_cast<size_t>(kMaxBootSplashTgaBytes))
			return false;

		const uint8_t imageTypeCode = buffer[2];
		if (imageTypeCode != 2u && imageTypeCode != 3u)
			return false;

		const uint16_t width = static_cast<uint16_t>(buffer[12]) | (static_cast<uint16_t>(buffer[13]) << 8u);
		const uint16_t height = static_cast<uint16_t>(buffer[14]) | (static_cast<uint16_t>(buffer[15]) << 8u);
		const uint8_t bitCount = buffer[16];
		const uint8_t colorMode = static_cast<uint8_t>(bitCount / 8u);
		if (width == 0u || height == 0u || width > kMaxBootSplashTgaDim || height > kMaxBootSplashTgaDim)
			return false;
		if (colorMode != 3u)
			return false;

		const uint64_t imageSize64 = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * static_cast<uint64_t>(colorMode);
		if (imageSize64 == 0u || imageSize64 > static_cast<uint64_t>(kMaxBootSplashTgaBytes))
			return false;
		const size_t imageSize = static_cast<size_t>(imageSize64);
		if (18u + imageSize > buffer.size())
			return false;

		try
		{
			outRgb.resize(imageSize);
		}
		catch (const std::bad_alloc&)
		{
			outRgb.clear();
			return false;
		}

		std::copy(buffer.data() + 18u, buffer.data() + 18u + imageSize, outRgb.begin());
		for (size_t imageIdx = 0u; imageIdx < imageSize; imageIdx += colorMode)
			std::swap(outRgb[imageIdx], outRgb[imageIdx + 2u]);

		outImageTypeCode = imageTypeCode;
		outWidth = width;
		outHeight = height;
		outBitCount = bitCount;
		return true;
	}

	template <typename ReadFn>
	inline bool ReadAndDecodeBootSplashTgaSafe(uint32_t fileSize,
	                                           ReadFn&& readFn,
	                                           uint8_t& outImageTypeCode,
	                                           uint16_t& outWidth,
	                                           uint16_t& outHeight,
	                                           uint8_t& outBitCount,
	                                           std::vector<uint8_t>& outRgb,
	                                           bool* outOutOfMemory = nullptr) noexcept
	{
		if (outOutOfMemory)
			*outOutOfMemory = false;
		outRgb.clear();
		if (!IsValidBootSplashTgaFileSize(fileSize))
			return false;
		try
		{
			std::vector<uint8_t> tmpData(static_cast<size_t>(fileSize));
			if (!readFn(tmpData.data(), fileSize))
				return false;
			return DecodeBootSplashTgaSafe(tmpData, outImageTypeCode, outWidth, outHeight, outBitCount, outRgb);
		}
		catch (const std::bad_alloc&)
		{
			if (outOutOfMemory)
				*outOutOfMemory = true;
			outRgb.clear();
			return false;
		}
	}
} // namespace LatteBootSplashTga
