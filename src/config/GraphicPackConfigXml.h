#pragma once

#include <filesystem>
#include <string>

namespace CemuConfigGraphicPackXml
{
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
