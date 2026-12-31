#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Smash4Persistence
{
    // Verified USA v304 system_data.bin 120-profile table constants (sub_030C8E50 / sub_030C8CFC).
    inline constexpr uint32_t kNameTagEntryStride = 0x4100u;
    inline constexpr uint32_t kNameTagCount = 120u;
    inline constexpr uint32_t kNameTagProfilesSize = kNameTagCount * kNameTagEntryStride;
    inline constexpr uint32_t kNameTagKeyConfigOff = 0x40B8u;
    inline constexpr uint32_t kNameTagRumbleMaskOff = 0x40F4u;
    inline constexpr uint32_t kNameTagTimestampOff = 0x40F8u;
    inline constexpr uint32_t kValidRumbleMask = 0x0000F800u;
    inline constexpr uint32_t kDefaultRumbleMask = 0x0000F800u;

    inline constexpr std::array<uint8_t, 60> kDefaultSmash4KeyConfig60 = {
        0x03u, 0x03u, 0x04u, 0x0Au, 0x0Bu, 0x0Cu, 0x00u, 0x01u, 0x05u, 0x02u, 0x02u, 0x01u,
        0x01u, 0x00u, 0x05u, 0x09u, 0x03u, 0x04u, 0x02u, 0x04u, 0x0Au, 0x0Cu, 0x0Bu, 0x00u,
        0x01u, 0x04u, 0x03u, 0x02u, 0x02u, 0x04u, 0x03u, 0x00u, 0x01u, 0x03u, 0x03u, 0x04u,
        0x04u, 0x0Au, 0x0Bu, 0x0Cu, 0x00u, 0x01u, 0x05u, 0x02u, 0x02u, 0x01u, 0x04u, 0x03u,
        0x03u, 0x04u, 0x0Au, 0x0Bu, 0x0Cu, 0x00u, 0x01u, 0x05u, 0x02u, 0x02u, 0x01u, 0xF0u,
    };

    struct CloudTagSeedEntry
    {
        std::string name;
        std::array<uint8_t, 60> keyConfig = kDefaultSmash4KeyConfig60;
        uint32_t rumbleMask = kDefaultRumbleMask;
        int64_t updatedAtMs = 0;
        bool deleted = false;
    };

    struct CloudTagsSeedFile
    {
        int version = 1;
        int64_t revision = 0;
        int64_t updatedAtMs = 0;
        bool overwriteExisting = false;
        std::vector<CloudTagSeedEntry> tags;
    };

    struct CloudTagSeedApplyResult
    {
        uint32_t inserted = 0u;
        uint32_t updated = 0u;
        uint32_t skippedExisting = 0u;
        uint32_t skippedFull = 0u;
    };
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

    // Streamer-safe Room Code hide/mask preference (<onlineDir>/<uid_or_local>/ui-prefs.json).
    bool LoadHideRoomCodePref(const std::string& onlineDir, const std::string& uid, bool& outHidden);
    bool SaveHideRoomCodePref(const std::string& onlineDir, const std::string& uid, bool hidden);

    // Cross-boot active/default tag persistence & SaveData profile dirty signal for launcher/cloud sync.
    bool LoadTagSelection(const std::string& onlineDir, const std::string& uid, SavedTagSelection& out);
    bool SaveTagSelection(const std::string& onlineDir, const std::string& uid, const SavedTagSelection& sel);
    bool UpdateLastTagSelection(const std::string& onlineDir, const std::string& uid, const std::string& lastTag);
    bool TouchControlsDirtySignal(const std::string& onlineDir, const std::string& uid);

    // 60-byte Smash 4 KeyConfig hex codec & validator (parity with accounts Rust validator, libs/smash4_online, and Electron TS).
    std::string EncodeKeyConfigHex(const std::array<uint8_t, 60>& kc);
    bool DecodeKeyConfigHex(std::string_view hex, std::array<uint8_t, 60>& out) noexcept;
    bool IsValidKeyConfigBytes(const std::array<uint8_t, 60>& kc) noexcept;

    // Boot #1 RAM seed persistence (<onlineDir>/<uid_or_local>/cloud-tags-seed.json).
    bool LoadCloudTagsSeed(const std::string& onlineDir, const std::string& uid, CloudTagsSeedFile& out);
    bool SaveCloudTagsSeed(const std::string& onlineDir, const std::string& uid, const CloudTagsSeedFile& seed);
    CloudTagSeedApplyResult SeedCloudTagsIntoProfileTable(uint8_t* profilesBase,
                                                          size_t profilesBytes,
                                                          const CloudTagsSeedFile& seed,
                                                          bool overwriteExisting = false) noexcept;

    // Fallback direct-codes.json persistence (matching Slippi/BrawlOnline format: [{"connectCode":..., "lastPlayed":...}])
    std::vector<std::string> LoadDirectCodes(const std::string& onlineDir, const std::string& uid);
    bool SaveDirectCodes(const std::string& onlineDir, const std::string& uid, const std::vector<std::string>& codes);
} // namespace Smash4Persistence
