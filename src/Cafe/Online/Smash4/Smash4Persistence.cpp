#include "Cafe/Online/Smash4/Smash4Persistence.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"

#include <picojson.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include <utility>

namespace Smash4Persistence
{
    namespace
    {
        constexpr std::uintmax_t kMaxFileBytes = 4u * 1024u * 1024u;

        std::string SanitizeUid(const std::string& uid)
        {
            std::string out;
            out.reserve(uid.size());
            for (const unsigned char ch : uid)
            {
                if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')
                {
                    out.push_back(static_cast<char>(ch));
                }
            }
            return out.empty() ? std::string("local") : out;
        }

        std::string NormalizeCode(const std::string& code)
        {
            std::string out;
            out.reserve(code.size());
            for (size_t i = 0; i < code.size(); ++i)
            {
                const uint8_t c = static_cast<uint8_t>(code[i]);
                // Full-width ASCII forms (U+FF01..U+FF5E, UTF-8 EF BC 81 .. EF BD 9E) -> ASCII.
                if (c == 0xEF && i + 2 < code.size())
                {
                    const uint32_t cp = ((static_cast<uint32_t>(c) & 0x0Fu) << 12) |
                                        ((static_cast<uint32_t>(static_cast<uint8_t>(code[i + 1])) & 0x3Fu) << 6) |
                                        (static_cast<uint32_t>(static_cast<uint8_t>(code[i + 2])) & 0x3Fu);
                    if (cp >= 0xFF01u && cp <= 0xFF5Eu)
                    {
                        out.push_back(static_cast<char>(cp - 0xFF01u + 0x21u));
                        i += 2;
                        continue;
                    }
                }
                if (c >= 0x80u || c <= static_cast<uint8_t>(' '))
                    continue;
                out.push_back(static_cast<char>((c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c));
            }
            return out;
        }

        std::filesystem::path FilePathFor(const std::string& onlineDir, const std::string& uid,
                                          const char* fileName)
        {
            if (onlineDir.empty())
                return {};
            return std::filesystem::path(onlineDir) / SanitizeUid(uid) / fileName;
        }

        bool ReadFileToString(const std::filesystem::path& path, std::string& out)
        {
            out.clear();
            if (path.empty())
                return false;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec) || ec)
                return false;
            const auto sz = std::filesystem::file_size(path, ec);
            if (ec || sz > kMaxFileBytes)
                return false;
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs.is_open())
                return false;
            out.resize(static_cast<size_t>(sz));
            if (sz > 0)
            {
                ifs.read(out.data(), static_cast<std::streamsize>(sz));
                if (!ifs.good())
                    return false;
            }
            return true;
        }

        bool WriteFileAtomic(const std::filesystem::path& path, const std::string& content)
        {
            if (path.empty())
                return false;
            std::error_code ec;
            const auto parent = path.parent_path();
            if (!parent.empty())
            {
                std::filesystem::create_directories(parent, ec);
                if (ec)
                    return false;
            }

            std::filesystem::path tmpPath = path;
            tmpPath += ".tmp";

            {
                std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
                if (!ofs.is_open())
                    return false;
                if (!content.empty())
                    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
                ofs.flush();
                if (!ofs.good())
                {
                    ofs.close();
                    std::error_code rmEc;
                    std::filesystem::remove(tmpPath, rmEc);
                    return false;
                }
                ofs.close();
                if (ofs.fail())
                {
                    std::error_code rmEc;
                    std::filesystem::remove(tmpPath, rmEc);
                    return false;
                }
            }

            std::filesystem::rename(tmpPath, path, ec);
            if (ec)
            {
                std::error_code rmEc;
                std::filesystem::remove(tmpPath, rmEc);
                return false;
            }
            return true;
        }

        bool ParseByteField(const picojson::object& obj, const char* key, bool required, uint8_t& out)
        {
            const auto it = obj.find(key);
            if (it == obj.end())
                return !required;
            if (!it->second.is<double>())
                return false;
            const double val = it->second.get<double>();
            if (!std::isfinite(val) || std::floor(val) != val || val < 0.0 || val > 255.0)
                return false;
            out = static_cast<uint8_t>(val);
            return true;
        }
    } // namespace

    bool LoadCssPick(const std::string& onlineDir, const std::string& uid, SavedCssPick& out)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "css-picks.json");
            std::string contents;
            if (!ReadFileToString(path, contents))
                return false;

            picojson::value root;
            if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(contents) ||
                !picojson::parse(root, contents).empty() || !root.is<picojson::object>())
                return false;

            const auto& obj = root.get<picojson::object>();
            SavedCssPick parsed{};
            if (!ParseByteField(obj, "fighterId", true, parsed.fighterId))
                return false;
            if (!ParseByteField(obj, "costumeId", false, parsed.costumeId))
                return false;
            if (!ParseByteField(obj, "slotColor", false, parsed.slotColor))
                return false;

            out = parsed;
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool SaveCssPick(const std::string& onlineDir, const std::string& uid, const SavedCssPick& pick)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "css-picks.json");
            if (path.empty())
                return false;

            picojson::object obj;
            obj["fighterId"] = picojson::value(static_cast<double>(pick.fighterId));
            obj["costumeId"] = picojson::value(static_cast<double>(pick.costumeId));
            obj["slotColor"] = picojson::value(static_cast<double>(pick.slotColor));
            return WriteFileAtomic(path, picojson::value(obj).serialize());
        }
        catch (...)
        {
            return false;
        }
    }

    namespace
    {
        TagSelectionMode ParseTagSelectionMode(const std::string& s) noexcept
        {
            if (s == "pinned")
                return TagSelectionMode::Pinned;
            if (s == "none")
                return TagSelectionMode::None;
            return TagSelectionMode::Last;
        }

        const char* TagSelectionModeToString(TagSelectionMode mode) noexcept
        {
            switch (mode)
            {
            case TagSelectionMode::Pinned: return "pinned";
            case TagSelectionMode::None: return "none";
            case TagSelectionMode::Last:
            default: return "last";
            }
        }

        std::string ClampTagUtf8(const std::string& raw)
        {
            // Smash 4 nametags are <= 10 UTF-16 BMP code units (at most 30 UTF-8 bytes), no ASCII controls.
            std::string out;
            out.reserve(std::min<size_t>(raw.size(), 30u));
            size_t utf16Units = 0u;
            size_t i = 0u;
            while (i < raw.size() && utf16Units < 10u)
            {
                const uint8_t b0 = static_cast<uint8_t>(raw[i]);
                if (b0 < 0x80u)
                {
                    if (b0 >= 0x20u && b0 != 0x7Fu)
                    {
                        out.push_back(static_cast<char>(b0));
                        ++utf16Units;
                    }
                    ++i;
                }
                else if ((b0 & 0xE0u) == 0xC0u && i + 1u < raw.size() &&
                         (static_cast<uint8_t>(raw[i + 1u]) & 0xC0u) == 0x80u)
                {
                    out.append(raw, i, 2u);
                    ++utf16Units;
                    i += 2u;
                }
                else if ((b0 & 0xF0u) == 0xE0u && i + 2u < raw.size() &&
                         (static_cast<uint8_t>(raw[i + 1u]) & 0xC0u) == 0x80u &&
                         (static_cast<uint8_t>(raw[i + 2u]) & 0xC0u) == 0x80u)
                {
                    out.append(raw, i, 3u);
                    ++utf16Units;
                    i += 3u;
                }
                else
                {
                    ++i;
                }
            }
            return out;
        }
    } // namespace

    bool LoadTagSelection(const std::string& onlineDir, const std::string& uid, SavedTagSelection& out)
    {
        try
        {
            const auto primaryPath = FilePathFor(onlineDir, uid, "tag-selection.json");
            std::string contents;
            if (ReadFileToString(primaryPath, contents))
            {
                picojson::value root;
                if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(contents) ||
                    !picojson::parse(root, contents).empty() || !root.is<picojson::object>())
                    return false;
                const auto& obj = root.get<picojson::object>();
                SavedTagSelection parsed{};
                if (auto it = obj.find("version"); it != obj.end() && it->second.is<double>())
                {
                    int64_t v = 1;
                    if (ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(it->second.get<double>(), v) && v >= 1 && v <= 100)
                        parsed.version = static_cast<int>(v);
                }
                if (auto it = obj.find("mode"); it != obj.end() && it->second.is<std::string>())
                    parsed.mode = ParseTagSelectionMode(it->second.get<std::string>());
                if (auto it = obj.find("pinnedTag"); it != obj.end() && it->second.is<std::string>())
                    parsed.pinnedTag = ClampTagUtf8(it->second.get<std::string>());
                if (auto it = obj.find("lastTag"); it != obj.end() && it->second.is<std::string>())
                    parsed.lastTag = ClampTagUtf8(it->second.get<std::string>());
                else if (auto itTag = obj.find("tag"); itTag != obj.end() && itTag->second.is<std::string>())
                    parsed.lastTag = ClampTagUtf8(itTag->second.get<std::string>());
                if (auto it = obj.find("updatedAtMs"); it != obj.end() && it->second.is<double>())
                    (void)ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(it->second.get<double>(), parsed.updatedAtMs);
                out = std::move(parsed);
                return true;
            }

            // Backward-compatible reader for legacy <onlineDir>/<uid>/last-tag.json {"tag": "..."}
            const auto legacyPath = FilePathFor(onlineDir, uid, "last-tag.json");
            if (ReadFileToString(legacyPath, contents))
            {
                picojson::value root;
                if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(contents) ||
                    !picojson::parse(root, contents).empty() || !root.is<picojson::object>())
                    return false;
                const auto& obj = root.get<picojson::object>();
                SavedTagSelection parsed{};
                if (auto it = obj.find("tag"); it != obj.end() && it->second.is<std::string>())
                    parsed.lastTag = ClampTagUtf8(it->second.get<std::string>());
                out = std::move(parsed);
                return true;
            }
            return false;
        }
        catch (...)
        {
            return false;
        }
    }

    bool SaveTagSelection(const std::string& onlineDir, const std::string& uid, const SavedTagSelection& sel)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "tag-selection.json");
            if (path.empty())
                return false;
            const int64_t nowMs = (sel.updatedAtMs > 0)
                ? sel.updatedAtMs
                : std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count();
            picojson::object obj;
            obj["version"] = picojson::value(static_cast<double>(sel.version > 0 ? sel.version : 1));
            obj["mode"] = picojson::value(std::string(TagSelectionModeToString(sel.mode)));
            obj["pinnedTag"] = picojson::value(ClampTagUtf8(sel.pinnedTag));
            obj["lastTag"] = picojson::value(ClampTagUtf8(sel.lastTag));
            obj["updatedAtMs"] = picojson::value(static_cast<double>(nowMs));
            return WriteFileAtomic(path, picojson::value(obj).serialize());
        }
        catch (...)
        {
            return false;
        }
    }

    bool UpdateLastTagSelection(const std::string& onlineDir, const std::string& uid, const std::string& lastTag)
    {
        SavedTagSelection sel{};
        (void)LoadTagSelection(onlineDir, uid, sel);
        sel.lastTag = ClampTagUtf8(lastTag);
        sel.updatedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
        return SaveTagSelection(onlineDir, uid, sel);
    }

    bool TouchControlsDirtySignal(const std::string& onlineDir, const std::string& uid)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "controls-dirty.signal");
            if (path.empty())
                return false;
            const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count();
            return WriteFileAtomic(path, std::to_string(nowMs) + "\n");
        }
        catch (...)
        {
            return false;
        }
    }

    std::vector<std::string> LoadDirectCodes(const std::string& onlineDir, const std::string& uid)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "direct-codes.json");
            std::string contents;
            if (!ReadFileToString(path, contents))
                return {};

            picojson::value root;
            if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(contents) ||
                !picojson::parse(root, contents).empty() || !root.is<picojson::array>())
                return {};

            struct Entry
            {
                std::string code;
                int64_t lastPlayed = 0;
            };
            std::vector<Entry> entries;
            for (const auto& item : root.get<picojson::array>())
            {
                if (!item.is<picojson::object>())
                    continue;
                const auto& o = item.get<picojson::object>();
                auto field = [&o](const char* a, const char* b) -> const picojson::value* {
                    if (auto it = o.find(a); it != o.end())
                        return &it->second;
                    if (auto it = o.find(b); it != o.end())
                        return &it->second;
                    return nullptr;
                };
                const picojson::value* codeVal = field("connectCode", "connect_code");
                const picojson::value* timeVal = field("lastPlayed", "last_played");
                if (!codeVal || !codeVal->is<std::string>())
                    continue;
                Entry e;
                e.code = NormalizeCode(codeVal->get<std::string>());
                if (e.code.empty())
                    continue;
                if (timeVal && timeVal->is<double>())
                    (void)ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(timeVal->get<double>(), e.lastPlayed);
                entries.push_back(std::move(e));
            }

            std::stable_sort(entries.begin(), entries.end(),
                             [](const Entry& a, const Entry& b) { return a.lastPlayed > b.lastPlayed; });

            std::vector<std::string> out;
            std::unordered_set<std::string> seen;
            out.reserve(entries.size());
            for (auto& e : entries)
            {
                if (seen.insert(e.code).second)
                    out.push_back(std::move(e.code));
            }
            return out;
        }
        catch (...)
        {
            return {};
        }
    }

    bool SaveDirectCodes(const std::string& onlineDir, const std::string& uid,
                         const std::vector<std::string>& codes)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "direct-codes.json");
            if (path.empty())
                return false;

            const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count();

            picojson::array arr;
            std::unordered_set<std::string> seen;
            int64_t offset = 0;
            for (const auto& raw : codes)
            {
                std::string code = NormalizeCode(raw);
                if (code.empty() || !seen.insert(code).second)
                    continue;
                picojson::object o;
                o["connectCode"] = picojson::value(std::move(code));
                o["lastPlayed"] = picojson::value(static_cast<double>(now - offset));
                arr.emplace_back(std::move(o));
                ++offset;
            }
            return WriteFileAtomic(path, picojson::value(arr).serialize());
        }
        catch (...)
        {
            return false;
        }
    }
} // namespace Smash4Persistence
