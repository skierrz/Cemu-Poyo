#include "Cafe/Online/Smash4/Smash4Persistence.h"
#include "Cafe/Online/ForGlory/OnlineHygiene.h"

#include <picojson.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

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

        bool PathExistsOnDisk(const std::filesystem::path& path) noexcept
        {
            if (path.empty())
                return false;
            std::error_code ec;
            return std::filesystem::exists(path, ec) && !ec;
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

            static std::atomic<uint64_t> s_tmpSeq{ 0u };
            const uint64_t seq = s_tmpSeq.fetch_add(1u, std::memory_order_relaxed) + 1u;
#if defined(_WIN32)
            const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
#else
            const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
            std::filesystem::path tmpPath = path;
            tmpPath += ".tmp.";
            tmpPath += std::to_string(pid);
            tmpPath += ".";
            tmpPath += std::to_string(seq);

            if (std::filesystem::is_symlink(tmpPath, ec))
                return false;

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

#if defined(_WIN32)
            if (::MoveFileExW(tmpPath.c_str(), path.c_str(),
                              MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0)
            {
                std::error_code rmEc;
                std::filesystem::remove(tmpPath, rmEc);
                return false;
            }
#else
            std::filesystem::rename(tmpPath, path, ec);
            if (ec)
            {
                std::error_code rmEc;
                std::filesystem::remove(tmpPath, rmEc);
                return false;
            }
#endif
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

    bool LoadHideRoomCodePref(const std::string& onlineDir, const std::string& uid, bool& outHidden)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "ui-prefs.json");
            std::string contents;
            if (!ReadFileToString(path, contents))
                return false;

            picojson::value root;
            if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(contents) ||
                !picojson::parse(root, contents).empty() || !root.is<picojson::object>())
                return false;

            const auto& obj = root.get<picojson::object>();
            const auto it = obj.find("hideRoomCode");
            if (it == obj.end() || !it->second.is<bool>())
                return false;

            outHidden = it->second.get<bool>();
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool SaveHideRoomCodePref(const std::string& onlineDir, const std::string& uid, bool hidden)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "ui-prefs.json");
            if (path.empty())
                return false;

            picojson::object obj;
            // Preserve any sibling keys already stored in ui-prefs.json.
            std::string existing;
            if (ReadFileToString(path, existing))
            {
                picojson::value prev;
                if (ForGloryOnline::Hygiene::ValidateJsonNestingDepth(existing) &&
                    picojson::parse(prev, existing).empty() && prev.is<picojson::object>())
                {
                    obj = prev.get<picojson::object>();
                }
            }
            obj["version"] = picojson::value(1.0);
            obj["hideRoomCode"] = picojson::value(hidden);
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

        bool IsDisallowedTagCodePoint(uint32_t cp) noexcept
        {
            if (cp < 0x20u || cp == 0x7Fu || cp > 0xFFFFu)
                return true;
            if (cp >= 0xD800u && cp <= 0xDFFFu)
                return true;
            if (cp == 0x200Eu || cp == 0x200Fu || cp == 0xFEFFu)
                return true;
            if (cp >= 0x202Au && cp <= 0x202Eu)
                return true;
            if (cp >= 0x2066u && cp <= 0x2069u)
                return true;
            return false;
        }

        void AppendBmpUtf8(std::string& out, uint32_t cp)
        {
            if (cp <= 0x7Fu)
            {
                out.push_back(static_cast<char>(cp));
            }
            else if (cp <= 0x7FFu)
            {
                out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
            else if (cp <= 0xFFFFu && !(cp >= 0xD800u && cp <= 0xDFFFu))
            {
                out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        }

        bool ParseTagSelectionContents(std::string contents, bool legacyOnly, SavedTagSelection& out)
        {
            if (contents.size() >= 3u &&
                static_cast<uint8_t>(contents[0]) == 0xEFu &&
                static_cast<uint8_t>(contents[1]) == 0xBBu &&
                static_cast<uint8_t>(contents[2]) == 0xBFu)
            {
                contents.erase(0u, 3u);
            }
            picojson::value root;
            if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(contents) ||
                !picojson::parse(root, contents).empty() || !root.is<picojson::object>())
                return false;
            const auto& obj = root.get<picojson::object>();
            SavedTagSelection parsed{};
            if (!legacyOnly)
            {
                if (auto it = obj.find("version"); it != obj.end() && it->second.is<double>())
                {
                    int64_t v = 1;
                    if (ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(it->second.get<double>(), v) && v >= 1 && v <= 100)
                        parsed.version = static_cast<int>(v);
                }
                if (auto it = obj.find("mode"); it != obj.end() && it->second.is<std::string>())
                    parsed.mode = ParseTagSelectionMode(it->second.get<std::string>());
                if (auto it = obj.find("pinnedTag"); it != obj.end() && it->second.is<std::string>())
                    parsed.pinnedTag = SanitizeTagUtf8(it->second.get<std::string>());
                if (auto it = obj.find("updatedAtMs"); it != obj.end() && it->second.is<double>())
                    (void)ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(it->second.get<double>(), parsed.updatedAtMs);
            }
            if (auto it = obj.find("lastTag"); it != obj.end() && it->second.is<std::string>())
                parsed.lastTag = SanitizeTagUtf8(it->second.get<std::string>());
            else if (auto itTag = obj.find("tag"); itTag != obj.end() && itTag->second.is<std::string>())
                parsed.lastTag = SanitizeTagUtf8(itTag->second.get<std::string>());
            out = std::move(parsed);
            return true;
        }
    } // namespace

    std::string SanitizeTagUtf8(std::string_view raw)
    {
        // Smash 4 nametags are <= 10 UTF-16 BMP code units (at most 30 UTF-8 bytes).
        uint32_t units[10]{};
        size_t count = 0u;
        size_t i = 0u;
        while (i < raw.size() && count < 10u)
        {
            const uint8_t b0 = static_cast<uint8_t>(raw[i]);
            uint32_t cp = 0xFFFFFFFFu;
            size_t adv = 1u;
            if (b0 < 0x80u)
            {
                cp = b0;
            }
            else if ((b0 & 0xE0u) == 0xC0u && i + 1u < raw.size())
            {
                const uint8_t b1 = static_cast<uint8_t>(raw[i + 1u]);
                if ((b1 & 0xC0u) == 0x80u)
                {
                    const uint32_t cand = ((static_cast<uint32_t>(b0 & 0x1Fu)) << 6u) | (b1 & 0x3Fu);
                    if (cand >= 0x80u)
                    {
                        cp = cand;
                        adv = 2u;
                    }
                }
            }
            else if ((b0 & 0xF0u) == 0xE0u && i + 2u < raw.size())
            {
                const uint8_t b1 = static_cast<uint8_t>(raw[i + 1u]);
                const uint8_t b2 = static_cast<uint8_t>(raw[i + 2u]);
                if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u)
                {
                    const uint32_t cand = ((static_cast<uint32_t>(b0 & 0x0Fu)) << 12u) |
                                          ((static_cast<uint32_t>(b1 & 0x3Fu)) << 6u) |
                                          (b2 & 0x3Fu);
                    if (cand >= 0x800u && !(cand >= 0xD800u && cand <= 0xDFFFu))
                    {
                        cp = cand;
                        adv = 3u;
                    }
                }
            }
            else if ((b0 & 0xF8u) == 0xF0u && i + 3u < raw.size())
            {
                const uint8_t b1 = static_cast<uint8_t>(raw[i + 1u]);
                const uint8_t b2 = static_cast<uint8_t>(raw[i + 2u]);
                const uint8_t b3 = static_cast<uint8_t>(raw[i + 3u]);
                if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u)
                {
                    adv = 4u;
                }
            }
            i += adv;
            if (cp == 0xFFFFFFFFu || IsDisallowedTagCodePoint(cp))
                continue;
            if (count == 0u && cp == 0x20u)
                continue;
            units[count++] = cp;
        }
        while (count > 0u && units[count - 1u] == 0x20u)
            --count;
        std::string out;
        out.reserve(count * 3u);
        for (size_t k = 0u; k < count; ++k)
            AppendBmpUtf8(out, units[k]);
        return out;
    }

    bool LoadTagSelection(const std::string& onlineDir, const std::string& uid, SavedTagSelection& out)
    {
        try
        {
            if (onlineDir.empty())
                return false;
            const std::string safeUid = SanitizeUid(uid);
            const auto primaryPath = std::filesystem::path(onlineDir) / safeUid / "tag-selection.json";
            if (PathExistsOnDisk(primaryPath))
            {
                std::string contents;
                if (!ReadFileToString(primaryPath, contents))
                    return false;
                return ParseTagSelectionContents(std::move(contents), /*legacyOnly=*/false, out);
            }

            // Backward-compatible reader for legacy <onlineDir>/<uid>/last-tag.json {"tag": "..."}
            const auto legacyUidPath = std::filesystem::path(onlineDir) / safeUid / "last-tag.json";
            if (PathExistsOnDisk(legacyUidPath))
            {
                std::string contents;
                if (!ReadFileToString(legacyUidPath, contents))
                    return false;
                return ParseTagSelectionContents(std::move(contents), /*legacyOnly=*/true, out);
            }

            // Legacy root <onlineDir>/last-tag.json fallback ONLY for local/unauthenticated context
            // (never leaks across named accounts on a shared PC).
            if (safeUid == "local")
            {
                const auto legacyRootPath = std::filesystem::path(onlineDir) / "last-tag.json";
                if (PathExistsOnDisk(legacyRootPath))
                {
                    std::string contents;
                    if (!ReadFileToString(legacyRootPath, contents))
                        return false;
                    return ParseTagSelectionContents(std::move(contents), /*legacyOnly=*/true, out);
                }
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
            obj["pinnedTag"] = picojson::value(SanitizeTagUtf8(sel.pinnedTag));
            obj["lastTag"] = picojson::value(SanitizeTagUtf8(sel.lastTag));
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
        sel.lastTag = SanitizeTagUtf8(lastTag);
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

    namespace
    {
        int HexNibbleVal(char ch) noexcept
        {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
        }

        bool DecodeUtf8ToUtf16BeUnits(std::string_view utf8, std::array<uint16_t, 10>& out, size_t& lenOut) noexcept
        {
            out.fill(0u);
            lenOut = 0u;
            const std::string clean = SanitizeTagUtf8(utf8);
            if (clean.empty())
                return false;
            size_t i = 0u;
            while (i < clean.size() && lenOut < 10u)
            {
                const uint8_t b0 = static_cast<uint8_t>(clean[i]);
                uint32_t cp = 0u;
                if (b0 < 0x80u)
                {
                    cp = b0;
                    i += 1u;
                }
                else if ((b0 & 0xE0u) == 0xC0u && i + 1u < clean.size())
                {
                    cp = ((static_cast<uint32_t>(b0 & 0x1Fu)) << 6u) |
                         (static_cast<uint32_t>(static_cast<uint8_t>(clean[i + 1u])) & 0x3Fu);
                    i += 2u;
                }
                else if ((b0 & 0xF0u) == 0xE0u && i + 2u < clean.size())
                {
                    cp = ((static_cast<uint32_t>(b0 & 0x0Fu)) << 12u) |
                         ((static_cast<uint32_t>(static_cast<uint8_t>(clean[i + 1u])) & 0x3Fu) << 6u) |
                         (static_cast<uint32_t>(static_cast<uint8_t>(clean[i + 2u])) & 0x3Fu);
                    i += 3u;
                }
                else
                {
                    return false;
                }
                out[lenOut++] = static_cast<uint16_t>(cp);
            }
            return lenOut > 0u;
        }

        std::string DecodeProfileSlotNameUtf8(const uint8_t* entry)
        {
            std::string out;
            out.reserve(30u);
            for (size_t i = 0u; i < 10u; ++i)
            {
                const uint16_t cu =
                    (static_cast<uint16_t>(entry[i * 2u]) << 8u) | static_cast<uint16_t>(entry[i * 2u + 1u]);
                if (cu == 0u)
                    break;
                if (cu >= 0xD800u && cu <= 0xDFFFu)
                    continue;
                AppendBmpUtf8(out, cu);
            }
            return out;
        }

        void WriteBe32Buf(uint8_t* dst, uint32_t v) noexcept
        {
            dst[0] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
            dst[1] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
            dst[2] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
            dst[3] = static_cast<uint8_t>(v & 0xFFu);
        }

        void WriteBe64Buf(uint8_t* dst, uint64_t v) noexcept
        {
            WriteBe32Buf(dst, static_cast<uint32_t>(v >> 32u));
            WriteBe32Buf(dst + 4u, static_cast<uint32_t>(v & 0xFFFFFFFFu));
        }

        uint64_t DeriveRetailTagTimestamp(int64_t updatedAtMs) noexcept
        {
            return (updatedAtMs > 0) ? static_cast<uint64_t>(updatedAtMs) : 0x7EAC51C8540B0001ull;
        }
    } // namespace

    std::string EncodeKeyConfigHex(const std::array<uint8_t, 60>& kc)
    {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(120u);
        for (uint8_t b : kc)
        {
            out.push_back(kHex[(b >> 4u) & 0x0Fu]);
            out.push_back(kHex[b & 0x0Fu]);
        }
        return out;
    }

    bool DecodeKeyConfigHex(std::string_view hex, std::array<uint8_t, 60>& out) noexcept
    {
        if (hex.size() != 120u)
            return false;
        for (size_t i = 0u; i < 60u; ++i)
        {
            const int hi = HexNibbleVal(hex[i * 2u]);
            const int lo = HexNibbleVal(hex[i * 2u + 1u]);
            if (hi < 0 || lo < 0)
                return false;
            out[i] = static_cast<uint8_t>((hi << 4) | lo);
        }
        return true;
    }

    bool IsValidKeyConfigBytes(const std::array<uint8_t, 60>& kc) noexcept
    {
        for (size_t i = 0u; i < 60u; ++i)
        {
            const uint8_t b = kc[i];
            if (i == 0x3Bu)
            {
                if ((b & 0x0Fu) != 0u)
                    return false;
            }
            else if (i == 0x0Bu || i == 0x20u || i == 0x2Du || i == 0x3Au)
            {
                if (b > 1u)
                    return false;
            }
            else
            {
                const bool valid = (b <= 0x1Fu) || (b >= 0x80u && b <= 0x8Fu);
                if (!valid)
                    return false;
            }
        }
        return true;
    }

    bool LoadCloudTagsSeed(const std::string& onlineDir, const std::string& uid, CloudTagsSeedFile& out)
    {
        try
        {
            if (onlineDir.empty())
                return false;
            const std::string safeUid = SanitizeUid(uid);
            const auto path = std::filesystem::path(onlineDir) / safeUid / "cloud-tags-seed.json";
            if (!PathExistsOnDisk(path))
                return false;
            std::string contents;
            if (!ReadFileToString(path, contents))
                return false;
            if (contents.size() >= 3u &&
                static_cast<uint8_t>(contents[0]) == 0xEFu &&
                static_cast<uint8_t>(contents[1]) == 0xBBu &&
                static_cast<uint8_t>(contents[2]) == 0xBFu)
            {
                contents.erase(0, 3u);
            }
            if (contents.empty() || contents.size() > 64u * 1024u)
                return false;
            picojson::value root;
            if (!ForGloryOnline::Hygiene::ValidateJsonNestingDepth(contents) ||
                !picojson::parse(root, contents).empty() || !root.is<picojson::object>())
                return false;

            const auto& obj = root.get<picojson::object>();
            CloudTagsSeedFile parsed{};
            if (auto it = obj.find("version"); it != obj.end() && it->second.is<double>())
            {
                int64_t v = 0;
                if (!ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(it->second.get<double>(), v) || v != 1)
                    return false;
                parsed.version = 1;
            }
            if (auto it = obj.find("revision"); it != obj.end() && it->second.is<double>())
            {
                int64_t v = 0;
                if (ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(it->second.get<double>(), v) && v >= 0)
                    parsed.revision = v;
            }
            if (auto it = obj.find("updatedAtMs"); it != obj.end() && it->second.is<double>())
            {
                int64_t v = 0;
                if (ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(it->second.get<double>(), v) && v >= 0)
                    parsed.updatedAtMs = v;
            }
            if (auto it = obj.find("overwriteExisting"); it != obj.end() && it->second.is<bool>())
            {
                parsed.overwriteExisting = it->second.get<bool>();
            }
            if (auto it = obj.find("tags"); it != obj.end())
            {
                if (!it->second.is<picojson::array>())
                    return false;
                for (const auto& item : it->second.get<picojson::array>())
                {
                    if (!item.is<picojson::object>())
                        continue;
                    if (parsed.tags.size() >= kNameTagCount)
                        break;
                    const auto& eo = item.get<picojson::object>();
                    CloudTagSeedEntry entry{};
                    auto nameIt = eo.find("name");
                    auto kcIt = eo.find("keyConfigHex");
                    if (nameIt == eo.end() || !nameIt->second.is<std::string>() ||
                        kcIt == eo.end() || !kcIt->second.is<std::string>())
                        continue;
                    entry.name = SanitizeTagUtf8(nameIt->second.get<std::string>());
                    if (entry.name.empty())
                        continue;
                    if (!DecodeKeyConfigHex(kcIt->second.get<std::string>(), entry.keyConfig) ||
                        !IsValidKeyConfigBytes(entry.keyConfig))
                        continue;
                    if (auto rIt = eo.find("rumbleMask"); rIt != eo.end() && rIt->second.is<double>())
                    {
                        int64_t rm = static_cast<int64_t>(kDefaultRumbleMask);
                        if (ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(rIt->second.get<double>(), rm) && rm >= 0)
                            entry.rumbleMask = static_cast<uint32_t>(rm) & kValidRumbleMask;
                    }
                    if (auto tsIt = eo.find("updatedAtMs"); tsIt != eo.end() && tsIt->second.is<double>())
                    {
                        int64_t ts = 0;
                        if (ForGloryOnline::Hygiene::TryDoubleToInt64Clamped(tsIt->second.get<double>(), ts) && ts >= 0)
                            entry.updatedAtMs = ts;
                    }
                    if (auto dIt = eo.find("deleted"); dIt != eo.end() && dIt->second.is<bool>())
                    {
                        entry.deleted = dIt->second.get<bool>();
                    }
                    parsed.tags.push_back(std::move(entry));
                }
            }
            out = std::move(parsed);
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool SaveCloudTagsSeed(const std::string& onlineDir, const std::string& uid, const CloudTagsSeedFile& seed)
    {
        try
        {
            const auto path = FilePathFor(onlineDir, uid, "cloud-tags-seed.json");
            if (path.empty())
                return false;
            picojson::object root;
            root["version"] = picojson::value(1.0);
            root["revision"] = picojson::value(static_cast<double>(seed.revision >= 0 ? seed.revision : 0));
            root["updatedAtMs"] = picojson::value(static_cast<double>(seed.updatedAtMs >= 0 ? seed.updatedAtMs : 0));
            root["overwriteExisting"] = picojson::value(seed.overwriteExisting);
            picojson::array arr;
            size_t count = 0u;
            for (const auto& t : seed.tags)
            {
                if (count >= kNameTagCount)
                    break;
                const std::string clean = SanitizeTagUtf8(t.name);
                if (clean.empty() || !IsValidKeyConfigBytes(t.keyConfig))
                    continue;
                picojson::object eo;
                eo["name"] = picojson::value(clean);
                eo["keyConfigHex"] = picojson::value(EncodeKeyConfigHex(t.keyConfig));
                eo["rumbleMask"] = picojson::value(static_cast<double>(t.rumbleMask & kValidRumbleMask));
                eo["updatedAtMs"] = picojson::value(static_cast<double>(t.updatedAtMs >= 0 ? t.updatedAtMs : 0));
                eo["deleted"] = picojson::value(t.deleted);
                arr.push_back(picojson::value(std::move(eo)));
                ++count;
            }
            root["tags"] = picojson::value(std::move(arr));
            return WriteFileAtomic(path, picojson::value(root).serialize());
        }
        catch (...)
        {
            return false;
        }
    }

    CloudTagSeedApplyResult SeedCloudTagsIntoProfileTable(uint8_t* profilesBase,
                                                          size_t profilesBytes,
                                                          const CloudTagsSeedFile& seed,
                                                          bool overwriteExisting) noexcept
    {
        CloudTagSeedApplyResult res{};
        if (!profilesBase || profilesBytes < kNameTagProfilesSize)
            return res;
        const bool doOverwrite = overwriteExisting || seed.overwriteExisting;

        std::array<std::string, kNameTagCount> slotNames{};
        std::array<bool, kNameTagCount> slotUsed{};
        for (uint32_t i = 0u; i < kNameTagCount; ++i)
        {
            const uint8_t* entry = profilesBase + static_cast<size_t>(i) * kNameTagEntryStride;
            if (entry[0] != 0u || entry[1] != 0u)
            {
                slotNames[i] = DecodeProfileSlotNameUtf8(entry);
                slotUsed[i] = !slotNames[i].empty();
            }
        }

        for (const auto& t : seed.tags)
        {
            if (t.deleted)
                continue;
            const std::string cleanName = SanitizeTagUtf8(t.name);
            if (cleanName.empty() || !IsValidKeyConfigBytes(t.keyConfig))
                continue;

            int existingIdx = -1;
            for (uint32_t i = 0u; i < kNameTagCount; ++i)
            {
                if (slotUsed[i] && slotNames[i] == cleanName)
                {
                    existingIdx = static_cast<int>(i);
                    break;
                }
            }

            if (existingIdx >= 0)
            {
                if (!doOverwrite)
                {
                    ++res.skippedExisting;
                    continue;
                }
                uint8_t* entry = profilesBase + static_cast<size_t>(existingIdx) * kNameTagEntryStride;
                // Preserve local Vs stats (+0x0016..+0x40B7) byte-for-byte; update only KeyConfig + rumble + timestamp.
                std::memcpy(entry + kNameTagKeyConfigOff, t.keyConfig.data(), 60u);
                WriteBe32Buf(entry + kNameTagRumbleMaskOff, t.rumbleMask & kValidRumbleMask);
                if (t.updatedAtMs > 0)
                    WriteBe64Buf(entry + kNameTagTimestampOff, DeriveRetailTagTimestamp(t.updatedAtMs));
                ++res.updated;
                continue;
            }

            int freeIdx = -1;
            for (uint32_t i = 0u; i < kNameTagCount; ++i)
            {
                if (!slotUsed[i])
                {
                    freeIdx = static_cast<int>(i);
                    break;
                }
            }
            if (freeIdx < 0)
            {
                ++res.skippedFull;
                continue;
            }

            std::array<uint16_t, 10> units{};
            size_t unitLen = 0u;
            if (!DecodeUtf8ToUtf16BeUnits(cleanName, units, unitLen))
                continue;

            uint8_t* entry = profilesBase + static_cast<size_t>(freeIdx) * kNameTagEntryStride;
            std::memset(entry, 0, kNameTagEntryStride);
            for (size_t k = 0u; k < unitLen; ++k)
            {
                entry[k * 2u] = static_cast<uint8_t>((units[k] >> 8u) & 0xFFu);
                entry[k * 2u + 1u] = static_cast<uint8_t>(units[k] & 0xFFu);
            }
            std::memcpy(entry + kNameTagKeyConfigOff, t.keyConfig.data(), 60u);
            WriteBe32Buf(entry + kNameTagRumbleMaskOff, t.rumbleMask & kValidRumbleMask);
            WriteBe64Buf(entry + kNameTagTimestampOff, DeriveRetailTagTimestamp(t.updatedAtMs));
            slotUsed[static_cast<size_t>(freeIdx)] = true;
            slotNames[static_cast<size_t>(freeIdx)] = cleanName;
            ++res.inserted;
        }
        return res;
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
