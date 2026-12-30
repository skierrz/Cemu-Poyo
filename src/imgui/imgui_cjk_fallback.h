#pragma once

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace ImGuiCjkFallback
{
	inline constexpr int kMaxCjkAtlasDim = 4096;
	inline constexpr float kMaxFullJapaneseFontSizePx = 30.0f;
	inline constexpr uint64_t kFullJapaneseApproxGlyphs = 3500ULL;
	inline constexpr uint64_t kCompactKanaApproxGlyphs = 530ULL;
	inline constexpr uint64_t kFullJapanesePixelBudget = 9'500'000ULL;
	inline constexpr uint64_t kCompactKanaPixelBudget = 12'500'000ULL;

	struct DiscoveredOsFont
	{
		std::filesystem::path path;
		int fontNo = 0;
	};

	inline uint32_t ReadBe32(const uint8_t* p) noexcept
	{
		return (static_cast<uint32_t>(p[0]) << 24u) |
		       (static_cast<uint32_t>(p[1]) << 16u) |
		       (static_cast<uint32_t>(p[2]) << 8u) |
		       static_cast<uint32_t>(p[3]);
	}

	inline bool IsSupportedSfntTag(const uint8_t* p) noexcept
	{
		return (p[0] == 0x00u && p[1] == 0x01u && p[2] == 0x00u && p[3] == 0x00u) ||
		       (p[0] == 'O' && p[1] == 'T' && p[2] == 'T' && p[3] == 'O') ||
		       (p[0] == 't' && p[1] == 'r' && p[2] == 'u' && p[3] == 'e') ||
		       (p[0] == 't' && p[1] == 'y' && p[2] == 'p' && p[3] == '1');
	}

	// Validates a TTF/OTF or TTC collection buffer and confirms `fontNo` resolves to a valid
	// sfnt table inside the file so stb_truetype never asserts on corrupt or out-of-range FontNo.
	inline bool ValidateFontCollectionBuffer(const uint8_t* data, size_t size, int fontNo) noexcept
	{
		if (!data || size < 12u || fontNo < 0)
			return false;
		if (data[0] == 't' && data[1] == 't' && data[2] == 'c' && data[3] == 'f')
		{
			const uint32_t numFonts = ReadBe32(data + 8u);
			if (numFonts == 0u || static_cast<uint32_t>(fontNo) >= numFonts)
				return false;
			const size_t entryOff = 12u + static_cast<size_t>(fontNo) * 4u;
			if (entryOff + 4u > size)
				return false;
			const uint32_t sfntOff = ReadBe32(data + entryOff);
			if (static_cast<size_t>(sfntOff) + 12u > size)
				return false;
			return IsSupportedSfntTag(data + sfntOff);
		}
		if (fontNo != 0)
			return false;
		return IsSupportedSfntTag(data);
	}

	inline std::vector<DiscoveredOsFont> BuildCandidateOsJapaneseFonts()
	{
		std::vector<DiscoveredOsFont> out;
#if defined(_WIN32)
		std::filesystem::path fontsDir;
		if (const char* windir = std::getenv("WINDIR"); windir && windir[0] != '\0')
			fontsDir = std::filesystem::path(windir) / "Fonts";
		else
			fontsDir = std::filesystem::path("C:\\Windows\\Fonts");

		static constexpr const char* kWinNames[] = {
			"YuGothM.ttc",
			"YuGothR.ttc",
			"meiryo.ttc",
			"msgothic.ttc",
			"YuGothB.ttc",
			"msmincho.ttc",
		};
		for (const char* name : kWinNames)
			out.push_back({ fontsDir / name, 0 });
#elif defined(__APPLE__)
		static constexpr const char* kMacPaths[] = {
			"/System/Library/Fonts/\xE3\x83\x92\xE3\x83\xA9\xE3\x82\xAE\xE3\x83\x8E\xE8\xA7\x92\xE3\x82\xB4\xE3\x82\xB7\xE3\x83\x83\xE3\x82\xAF W3.ttc",
			"/System/Library/Fonts/Hiragino Sans GB.ttc",
			"/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
			"/Library/Fonts/Arial Unicode.ttf",
		};
		for (const char* p : kMacPaths)
			out.push_back({ std::filesystem::path(p), 0 });
#else
		static constexpr const char* kLinuxPaths[] = {
			"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
			"/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
			"/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
			"/usr/share/fonts/truetype/vlgothic/VL-Gothic-Regular.ttf",
			"/usr/share/fonts/opentype/ipafont-gothic/ipag.ttf",
			"/usr/share/fonts/truetype/takao-gothic/TakaoPGothic.ttf",
			"/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
		};
		for (const char* p : kLinuxPaths)
			out.push_back({ std::filesystem::path(p), 0 });
#endif
		return out;
	}

	inline bool DiscoverOsJapaneseFont(DiscoveredOsFont& out)
	{
		for (const auto& cand : BuildCandidateOsJapaneseFonts())
		{
			std::error_code ec;
			if (!std::filesystem::is_regular_file(cand.path, ec) || ec)
				continue;
			const uintmax_t fsize = std::filesystem::file_size(cand.path, ec);
			if (ec || fsize < 12u || fsize > (64u << 20))
				continue;
			std::ifstream f(cand.path, std::ios::in | std::ios::binary);
			if (!f.is_open())
				continue;
			uint8_t hdr[256]{};
			f.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
			const size_t got = static_cast<size_t>(f.gcount());
			if (got < 12u)
				continue;
			if (hdr[0] == 't' && hdr[1] == 't' && hdr[2] == 'c' && hdr[3] == 'f')
			{
				const uint32_t numFonts = ReadBe32(hdr + 8u);
				if (numFonts == 0u || static_cast<uint32_t>(cand.fontNo) >= numFonts)
					continue;
				const size_t entryOff = 12u + static_cast<size_t>(cand.fontNo) * 4u;
				if (entryOff + 4u > got)
					continue;
				const uint32_t sfntOff = ReadBe32(hdr + entryOff);
				if (static_cast<uintmax_t>(sfntOff) + 12u > fsize)
					continue;
			}
			else if (!IsSupportedSfntTag(hdr))
			{
				continue;
			}
			out = cand;
			return true;
		}
		return false;
	}

	// Non-Latin Japanese ranges derived from ImFontAtlas::GetGlyphRangesJapanese():
	// skips leading [0x0020..0x00FF] so MergeMode never shadows Cemu/Smash4 Latin glyphs.
	inline const ImWchar* GetJapaneseFallbackRangesNoLatin(ImFontAtlas* atlas) noexcept
	{
		if (!atlas)
			return nullptr;
		const ImWchar* full = atlas->GetGlyphRangesJapanese();
		if (!full)
			return nullptr;
		if (full[0] == 0x0020u && full[1] == 0x00FFu)
			return full + 2;
		return full;
	}

	// Compact Kana + CJK punctuation + Fullwidth fallback used if an atlas already holds many
	// dynamic font sizes so texture dimensions stay strictly <= 4096x4096.
	inline const ImWchar* GetCompactJapaneseKanaRanges() noexcept
	{
		static const ImWchar kRanges[] = {
			0x3000, 0x30FF, // CJK Symbols and Punctuation, Hiragana, Katakana
			0x31F0, 0x31FF, // Katakana Phonetic Extensions
			0xFF00, 0xFFEF, // Halfwidth and Fullwidth Forms
			0
		};
		return kRanges;
	}

	struct CachedOsJapaneseFont
	{
		std::mutex mtx;
		bool probed = false;
		bool available = false;
		int fontNo = 0;
		std::filesystem::path path;
		std::vector<uint8_t> bytes;
	};

	inline CachedOsJapaneseFont& GlobalOsJapaneseFontCache() noexcept
	{
		static CachedOsJapaneseFont s_cache;
		return s_cache;
	}

	inline bool LoadCachedOsJapaneseFont(const uint8_t*& outData, int& outSize, int& outFontNo)
	{
		auto& cache = GlobalOsJapaneseFontCache();
		std::lock_guard lk(cache.mtx);
		if (!cache.probed)
		{
			cache.probed = true;
			DiscoveredOsFont found{};
			if (DiscoverOsJapaneseFont(found))
			{
				std::ifstream f(found.path, std::ios::in | std::ios::binary | std::ios::ate);
				if (f.is_open())
				{
					const std::streamoff sz = f.tellg();
					if (sz >= 12 && sz <= (64LL << 20))
					{
						std::vector<uint8_t> buf(static_cast<size_t>(sz));
						f.seekg(0, std::ios::beg);
						if (f.read(reinterpret_cast<char*>(buf.data()), sz) &&
						    ValidateFontCollectionBuffer(buf.data(), buf.size(), found.fontNo))
						{
							cache.bytes = std::move(buf);
							cache.path = found.path;
							cache.fontNo = found.fontNo;
							cache.available = true;
						}
					}
				}
			}
		}
		if (!cache.available || cache.bytes.empty())
			return false;
		outData = cache.bytes.data();
		outSize = static_cast<int>(cache.bytes.size());
		outFontNo = cache.fontNo;
		return true;
	}

	inline uint64_t EstimateExistingCjkAtlasPixels(const ImFontAtlas* atlas,
	                                               const ImWchar* fullJpRanges,
	                                               const ImWchar* compactKanaRanges) noexcept
	{
		if (!atlas)
			return 0ULL;
		uint64_t usedPx = 0ULL;
		for (int i = 0; i < atlas->ConfigData.Size; ++i)
		{
			const ImFontConfig& c = atlas->ConfigData[i];
			if (!c.MergeMode || !c.GlyphRanges)
				continue;
			const uint64_t sz = static_cast<uint64_t>(std::max(1.0f, std::ceil(c.SizePixels)));
			if (c.GlyphRanges == fullJpRanges)
				usedPx += kFullJapaneseApproxGlyphs * sz * sz;
			else if (c.GlyphRanges == compactKanaRanges)
				usedPx += kCompactKanaApproxGlyphs * sz * sz;
		}
		return usedPx;
	}

	// Merges the OS-installed Japanese font into the most recently added font in `atlas`
	// via MergeMode=true while capping atlas dimensions <= 4096x4096 (Vulkan-safe).
	inline bool MergeJapaneseFallbackIntoAtlas(ImFontAtlas* atlas, float sizePx)
	{
		if (!atlas || atlas->Fonts.empty() || !std::isfinite(sizePx) || sizePx <= 0.0f)
			return false;
		const uint8_t* fontData = nullptr;
		int fontSize = 0;
		int fontNo = 0;
		if (!LoadCachedOsJapaneseFont(fontData, fontSize, fontNo))
			return false;

		const ImWchar* fullJpRanges = GetJapaneseFallbackRangesNoLatin(atlas);
		const ImWchar* compactKanaRanges = GetCompactJapaneseKanaRanges();
		if (!fullJpRanges)
			return false;

		const float clampedSize = std::clamp(sizePx, 8.0f, 64.0f);
		const uint64_t sz = static_cast<uint64_t>(std::max(1.0f, std::ceil(clampedSize)));
		const uint64_t usedPx = EstimateExistingCjkAtlasPixels(atlas, fullJpRanges, compactKanaRanges);
		const uint64_t fullCost = kFullJapaneseApproxGlyphs * sz * sz;
		const uint64_t compactCost = kCompactKanaApproxGlyphs * sz * sz;

		const ImWchar* chosenRanges = nullptr;
		if (clampedSize <= kMaxFullJapaneseFontSizePx && usedPx + fullCost <= kFullJapanesePixelBudget)
			chosenRanges = fullJpRanges;
		else if (usedPx + compactCost <= kCompactKanaPixelBudget)
			chosenRanges = compactKanaRanges;
		else
			return false;

		if (atlas->TexDesiredWidth < kMaxCjkAtlasDim)
			atlas->TexDesiredWidth = kMaxCjkAtlasDim;

		ImFontConfig cfg{};
		cfg.FontDataOwnedByAtlas = false;
		cfg.MergeMode = true;
		cfg.FontNo = fontNo;
		cfg.OversampleH = 1;
		cfg.OversampleV = 1;
		cfg.PixelSnapH = true;

		return atlas->AddFontFromMemoryTTF(
			const_cast<uint8_t*>(fontData), fontSize, clampedSize, &cfg, chosenRanges) != nullptr;
	}
} // namespace ImGuiCjkFallback
