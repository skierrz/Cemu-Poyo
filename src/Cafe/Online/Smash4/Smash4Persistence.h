#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Smash4Persistence
{
    struct SavedCssPick
    {
        uint8_t fighterId = 0xFF;
        uint8_t costumeId = 0;
        uint8_t slotColor = 0;
    };

    enum class TagSelectionMode : uint8_t
    {
        Last = 0,
        Pinned = 1,
        None = 2,
    };

    // Stored under <onlineDir>/<uid_or_local>/tag-selection.json
    // (with backward-compatible fallback reader for last-tag.json {"tag": "..."}).
    struct SavedTagSelection
    {
        int version = 1;
        TagSelectionMode mode = TagSelectionMode::Last;
        std::string pinnedTag;
        std::string lastTag;
        int64_t updatedAtMs = 0;

        std::string EffectiveInitialTag() const
        {
            if (mode == TagSelectionMode::Pinned && !pinnedTag.empty())
                return pinnedTag;
            if (mode == TagSelectionMode::Last)
                return lastTag;
            return {};
        }
    };

    // Deduplicates redundant tag-selection.json disk writes without ever dropping an initial
    // clear to "" ("No Name") when logged out / offline (uid == "").
    struct TagSaveDedupTracker
    {
        bool hasSaved = false;
        std::string lastSavedTag;
        std::string lastSavedUid;

        bool ShouldSkip(const std::string& tagName, const std::string& uid) const noexcept
        {
            return hasSaved && tagName == lastSavedTag && uid == lastSavedUid;
        }

        void RecordSaved(const std::string& tagName, const std::string& uid)
        {
            hasSaved = true;
            lastSavedTag = tagName;
            lastSavedUid = uid;
        }

        void Reset() noexcept
        {
            hasSaved = false;
            lastSavedTag.clear();
            lastSavedUid.clear();
        }
    };

    // Sanitizes a Smash 4 nametag in lockstep with libs/smash4_online and Electron
    // css_persistence.ts cleanTagText (strict UTF-8 BMP, strips controls/BiDi/BOM/surrogates/non-BMP,
    // trims leading/trailing ASCII spaces, caps at 10 BMP code units).
    std::string SanitizeTagUtf8(std::string_view raw);

    // Stored under <onlineDir>/<uid_or_local>/css-picks.json
    bool LoadCssPick(const std::string& onlineDir, const std::string& uid, SavedCssPick& out);
    bool SaveCssPick(const std::string& onlineDir, const std::string& uid, const SavedCssPick& pick);

    // Cross-boot active/default tag persistence & SaveData profile dirty signal for launcher/cloud sync.
    bool LoadTagSelection(const std::string& onlineDir, const std::string& uid, SavedTagSelection& out);
    bool SaveTagSelection(const std::string& onlineDir, const std::string& uid, const SavedTagSelection& sel);
    bool UpdateLastTagSelection(const std::string& onlineDir, const std::string& uid, const std::string& lastTag);
    bool TouchControlsDirtySignal(const std::string& onlineDir, const std::string& uid);

    // Fallback direct-codes.json persistence (matching Slippi/BrawlOnline format: [{"connectCode":..., "lastPlayed":...}])
    std::vector<std::string> LoadDirectCodes(const std::string& onlineDir, const std::string& uid);
    bool SaveDirectCodes(const std::string& onlineDir, const std::string& uid, const std::vector<std::string>& codes);
} // namespace Smash4Persistence
