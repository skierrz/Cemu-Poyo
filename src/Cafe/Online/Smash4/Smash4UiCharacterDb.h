#pragma once

// Pure, bounded Smash 4 Wii U RF06 resource(us_en) / resource index parser and
// packed ui_character_db.bin extractor shared by Smash4Theme and unit tests.
// Zero CemuCafe / FSC / ImGui dependencies.

#include "Cafe/Online/Smash4/Smash4StockNutDecoder.h"
#include "smash4_online/random_fighter_pool.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Smash4Theme::UiCharDbCodec
{
	inline constexpr size_t kMaxUiCharDbBytes = StockCodec::kMaxStockNutBytes;
	inline constexpr size_t kMaxResourceIndexBytes = StockCodec::kMaxStockResourceBytes;

	struct Rf06Entry
	{
		uint32_t offset = 0u;
		uint32_t csize = 0u;
		uint32_t dsize = 0u;
	};

	// Parses a Smash 4 Wii U RF05/RF06 resource / resource(us_en) file into a map of
	// normalized leading-slash paths ("/param/ui/ui_character_db.bin") -> Rf06Entry.
	inline bool ParseRf06ResourceIndex(std::span<const uint8_t> raw,
	                                   std::unordered_map<std::string, Rf06Entry>& out)
	{
		out.clear();
		if (raw.size() < 0x80u || raw.size() > kMaxResourceIndexBytes)
			return false;
		const uint32_t h1 = StockCodec::ReadLE32(raw.data() + 1u * 4u);
		const uint32_t h8 = StockCodec::ReadLE32(raw.data() + 8u * 4u);
		const uint32_t num = StockCodec::ReadLE32(raw.data() + 10u * 4u);
		std::vector<uint8_t> res;
		if (!StockCodec::InflateZlibBounded(
		        raw.data() + 0x80u, raw.size() - 0x80u, 0u, kMaxResourceIndexBytes, res))
			return false;
		if (h8 < h1 || static_cast<size_t>(h8 - h1) + 4u > res.size())
			return false;
		const uint32_t sso = h8 - h1;
		const uint32_t nch = StockCodec::ReadLE32(res.data() + sso);
		const size_t base = static_cast<size_t>(sso) + 4u;
		if (static_cast<uint64_t>(nch) * 0x2000ull > res.size() || base > res.size() - static_cast<size_t>(nch) * 0x2000u)
			return false;
		const size_t etp = base + static_cast<size_t>(nch) * 0x2000u;
		if (etp + 4u > res.size())
			return false;
		const uint32_t ec = StockCodec::ReadLE32(res.data() + etp);
		if (static_cast<uint64_t>(ec) * 4ull > res.size() - (etp + 4u))
			return false;

		std::vector<std::string> exts;
		exts.reserve(ec);
		for (uint32_t i = 0u; i < ec; ++i)
		{
			const size_t eo = base + StockCodec::ReadLE32(res.data() + etp + 4u + static_cast<size_t>(i) * 4u);
			if (eo >= res.size())
			{
				exts.emplace_back();
				continue;
			}
			const char* s = reinterpret_cast<const char*>(res.data() + eo);
			exts.emplace_back(s, ::strnlen(s, res.size() - eo));
		}

		auto readName = [&](uint32_t ne) -> std::string {
			const size_t p = base + (ne & 0x7FFFFFu);
			if (p >= res.size())
				return {};
			if ((ne & 0x800000u) != 0u)
			{
				if (p + 2u >= res.size())
					return {};
				const uint8_t b0 = res[p];
				const uint8_t b1 = res[p + 1u];
				const size_t rl = (b0 & 0x3Fu) + 4u;
				const size_t back = ((static_cast<size_t>(b0 & 0xC0u) << 2u) | b1);
				std::string head;
				if (back <= p && p - back + rl <= res.size())
				{
					bool printable = true;
					for (size_t k = 0u; k < rl; ++k)
					{
						const uint8_t ch = res[p - back + k];
						if (ch < 32u || ch >= 127u)
						{
							printable = false;
							break;
						}
					}
					if (printable)
						head.assign(reinterpret_cast<const char*>(res.data() + p - back), rl);
				}
				const char* tail = reinterpret_cast<const char*>(res.data() + p + 2u);
				head.append(tail, ::strnlen(tail, res.size() - (p + 2u)));
				return head;
			}
			const char* s = reinterpret_cast<const char*>(res.data() + p);
			return std::string(s, ::strnlen(s, res.size() - p));
		};

		std::string stack[32];
		for (uint32_t i = 0u; i < num; ++i)
		{
			const size_t eo = static_cast<size_t>(i) * 24u;
			if (eo + 24u > res.size())
				break;
			const uint32_t off = StockCodec::ReadLE32(res.data() + eo);
			const uint32_t ne = StockCodec::ReadLE32(res.data() + eo + 4u);
			const uint32_t csz = StockCodec::ReadLE32(res.data() + eo + 8u);
			const uint32_t dsz = StockCodec::ReadLE32(res.data() + eo + 12u);
			const uint32_t fl = StockCodec::ReadLE32(res.data() + eo + 20u);
			const uint32_t d = fl & 0xFFu;
			if (d >= 32u)
				continue;
			const uint32_t ei = (ne >> 24u) & 0xFFu;
			stack[d] = readName(ne) + (ei < exts.size() ? exts[ei] : std::string{});
			std::string full;
			for (uint32_t k = 0u; k <= d; ++k)
			{
				std::string_view part = stack[k];
				while (!part.empty() && part.front() == '/') part.remove_prefix(1u);
				while (!part.empty() && part.back() == '/') part.remove_suffix(1u);
				if (!part.empty())
				{
					full.push_back('/');
					full.append(part);
				}
			}
			if (!full.empty())
				out[std::move(full)] = Rf06Entry{ off, csz, dsz };
		}
		return !out.empty();
	}

	inline bool EndsWithAsciiCaseInsensitive(std::string_view str, std::string_view suffix) noexcept
	{
		if (str.size() < suffix.size())
			return false;
		const size_t start = str.size() - suffix.size();
		for (size_t i = 0u; i < suffix.size(); ++i)
		{
			const unsigned char a = static_cast<unsigned char>(str[start + i]);
			const unsigned char b = static_cast<unsigned char>(suffix[i]);
			const unsigned char la = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a - 'A' + 'a') : a;
			const unsigned char lb = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b - 'A' + 'a') : b;
			if (la != lb)
				return false;
		}
		return true;
	}

	inline bool FindUiCharacterDbEntry(const std::unordered_map<std::string, Rf06Entry>& resMap,
	                                   Rf06Entry& outEntry)
	{
		constexpr std::string_view kSuffix = "/param/ui/ui_character_db.bin";
		if (const auto it = resMap.find(std::string(kSuffix)); it != resMap.end())
		{
			outEntry = it->second;
			return true;
		}
		const std::string* bestPath = nullptr;
		Rf06Entry bestEntry{};
		for (const auto& [path, entry] : resMap)
		{
			if (!EndsWithAsciiCaseInsensitive(path, kSuffix))
				continue;
			if (bestPath == nullptr || path < *bestPath)
			{
				bestPath = &path;
				bestEntry = entry;
			}
		}
		if (bestPath != nullptr)
		{
			outEntry = bestEntry;
			return true;
		}
		return false;
	}

	// Extracts and inflates /param/ui/ui_character_db.bin from a patch RF06 resource index
	// and its companion packed archive via a slice reader callback:
	//   bool readPackedSlice(uint32_t offset, uint32_t size, std::vector<uint8_t>& outChunk)
	template <typename SliceReaderFn>
	inline bool ExtractUiCharacterDbFromRf06PackedViaReader(
		std::span<const uint8_t> resourceRaw,
		SliceReaderFn&& readPackedSlice,
		std::vector<uint8_t>& outDb)
	{
		outDb.clear();
		std::unordered_map<std::string, Rf06Entry> resMap;
		if (!ParseRf06ResourceIndex(resourceRaw, resMap))
			return false;
		Rf06Entry re{};
		if (!FindUiCharacterDbEntry(resMap, re))
			return false;
		if (re.csize == 0u || re.csize > kMaxUiCharDbBytes || re.dsize > kMaxUiCharDbBytes)
			return false;

		std::vector<uint8_t> chunk;
		if (!readPackedSlice(re.offset, re.csize, chunk) || chunk.size() != re.csize)
			return false;
		if (re.csize != re.dsize && chunk.size() >= 2u && chunk[0] == 0x78u)
		{
			return StockCodec::InflateZlibBounded(
				chunk.data(), chunk.size(), re.dsize, kMaxUiCharDbBytes, outDb);
		}
		outDb = std::move(chunk);
		return !outDb.empty();
	}

	// In-memory convenience wrapper for ExtractUiCharacterDbFromRf06PackedViaReader (unit tests).
	inline bool ExtractUiCharacterDbFromRf06Packed(
		std::span<const uint8_t> resourceRaw,
		std::span<const uint8_t> packedRaw,
		std::vector<uint8_t>& outDb)
	{
		return ExtractUiCharacterDbFromRf06PackedViaReader(
			resourceRaw,
			[packedRaw](uint32_t offset, uint32_t size, std::vector<uint8_t>& outChunk) -> bool {
				if (offset >= packedRaw.size() || size > packedRaw.size() - offset)
					return false;
				outChunk.assign(packedRaw.data() + offset, packedRaw.data() + offset + size);
				return true;
			},
			outDb);
	}

	// Selects the playable non-Mii Random roster (sorted ascending) from a parsed ui_character_db,
	// falling back to canonical 55-fighter (+DLC) or 48-fighter (No-DLC) roster if unprobed/empty.
	inline void SelectEligibleRandomFightersFromDb(
		const smash4_online::ParsedUiCharacterDb& db,
		bool hasParsedDb,
		bool includeDlc,
		std::vector<uint8_t>& out)
	{
		if (hasParsedDb)
		{
			const auto& src = includeDlc ? db.full_non_mii_fighters : db.base_non_mii_fighters;
			if (!src.empty())
			{
				out = src;
				return;
			}
		}
		const auto fallback = smash4_online::eligible_random_fighter_roster(includeDlc);
		out.assign(fallback.begin(), fallback.end());
	}
} // namespace Smash4Theme::UiCharDbCodec
