#pragma once

#include <cwctype>
#include <filesystem>
#include <string>

namespace CemuConfigGraphicPackXml
{
	inline std::wstring NormalizeGraphicPackPathKeyLower(const std::filesystem::path& p)
	{
		std::wstring generic = p.lexically_normal().generic_wstring();
		for (wchar_t& ch : generic)
		{
			if (ch == L'\\')
				ch = L'/';
			else
				ch = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
		}
		return generic;
	}

#if defined(_WIN32)
	inline constexpr bool kDefaultCaseInsensitiveGraphicPackLookup = true;
#else
	inline constexpr bool kDefaultCaseInsensitiveGraphicPackLookup = false;
#endif

	// Resolves a graphic pack config entry from CemuConfig::graphic_pack_entries.
	// Tries exact normalized absolute path first (legacy compatibility), then exact
	// normalized relative path, and on Windows (or when caseInsensitiveFallback=true)
	// falls back to a case-insensitive normalized path comparison so NTFS directory
	// casing mismatches never silently leave a mod graphic pack disabled (#527).
	template <typename EntryMap>
	typename EntryMap::const_iterator FindGraphicPackEntry(
		const EntryMap& config_entries,
		const std::filesystem::path& absRulesPath,
		const std::filesystem::path& relRulesPath,
		bool caseInsensitiveFallback = kDefaultCaseInsensitiveGraphicPackLookup)
	{
		const std::filesystem::path absNorm = absRulesPath.lexically_normal();
		auto it = config_entries.find(absNorm);
		if (it != config_entries.cend())
			return it;

		const std::filesystem::path relNorm = relRulesPath.lexically_normal();
		it = config_entries.find(relNorm);
		if (it != config_entries.cend())
			return it;

		if (!caseInsensitiveFallback)
			return config_entries.cend();

		const std::wstring relLower = NormalizeGraphicPackPathKeyLower(relNorm);
		const std::wstring absLower = NormalizeGraphicPackPathKeyLower(absNorm);
		auto absMatch = config_entries.cend();
		for (auto cur = config_entries.cbegin(); cur != config_entries.cend(); ++cur)
		{
			const std::wstring keyLower = NormalizeGraphicPackPathKeyLower(cur->first);
			if (!relLower.empty() && keyLower == relLower)
				return cur;
			if (absMatch == config_entries.cend() && !absLower.empty() && keyLower == absLower)
				absMatch = cur;
		}
		return absMatch;
	}

	// Parses <GraphicPack><Entry ...> elements from either XMLConfigParser or a
	// lightweight test adapter into CemuConfig::graphic_pack_entries.
	// Honors disabled="true" (attribute or legacy child element) on BOTH modern
	// attribute syntax (<Entry filename="..." disabled="true">) and legacy
	// child-element syntax (<Entry disabled="true"><filename>...</filename></Entry>).
	template <typename GraphicPackParser, typename EntryMap>
	void LoadGraphicPackEntriesFromXml(GraphicPackParser& graphic_pack_parser, EntryMap& graphic_pack_entries)
	{
		graphic_pack_entries.clear();
		for (auto element = graphic_pack_parser.get("Entry"); element.valid(); element = graphic_pack_parser.get("Entry", element))
		{
			std::string filename = element.get_attribute("filename", std::string{});
			if (filename.empty()) // legacy loading
			{
				filename = element.get("filename", std::string{});
				if (filename.empty())
					continue;
				std::filesystem::path path = std::filesystem::path(filename).lexically_normal();
				graphic_pack_entries.try_emplace(path);

				const bool disabled = element.get_attribute("disabled", false) ||
				                      element.get("disabled", false);
				if (disabled)
				{
					graphic_pack_entries[path].try_emplace("_disabled", "true");
				}

				const std::string category = element.get("category", std::string{});
				const std::string preset = element.get("preset", std::string{});
				if (!category.empty() || !preset.empty())
				{
					graphic_pack_entries[path].try_emplace(category, preset);
				}

				for (auto presetEl = element.get("Preset"); presetEl.valid(); presetEl = element.get("Preset", presetEl))
				{
					const std::string pCat = presetEl.get("category", std::string{});
					const std::string pVal = presetEl.get("preset", std::string{});
					graphic_pack_entries[path].try_emplace(pCat, pVal);
				}
			}
			else
			{
				std::filesystem::path path = std::filesystem::path(filename).lexically_normal();
				graphic_pack_entries.try_emplace(path);

				const bool disabled = element.get_attribute("disabled", false);
				if (disabled)
				{
					graphic_pack_entries[path].try_emplace("_disabled", "true");
				}

				for (auto preset = element.get("Preset"); preset.valid(); preset = element.get("Preset", preset))
				{
					const std::string category = preset.get("category", std::string{});
					const std::string active_preset = preset.get("preset", std::string{});
					graphic_pack_entries[path].try_emplace(category, active_preset);
				}
			}
		}
	}
} // namespace CemuConfigGraphicPackXml
