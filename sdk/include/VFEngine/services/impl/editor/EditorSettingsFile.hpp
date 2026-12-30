#pragma once
#include "config/EditorPreferences.hpp"
#include <cstdint>
#include <filesystem>
#include <string>

namespace services
{
    struct EditorSettingsLoad
    {
        enum class Outcome : std::uint8_t
        {
            Missing,
            Loaded,
            Unreadable, // the file is there, but its bytes could not be read
            Invalid // read, but not valid settings: the bytes are kept in invalidCopy()
        };

        Outcome outcome = Outcome::Missing;
        config::EditorPreferences settings; // the defaults unless Loaded
        std::string problem; // what to log for Unreadable and Invalid
    };

    // editor_settings.json (VK-1819). A file whose content could not be used is never overwritten, unless a copy of
    // its bytes was made first.
    class EditorSettingsFile
    {
    public:
        // An empty path (no home folder) is never read or written.
        explicit EditorSettingsFile(std::filesystem::path path);

        // Unreadable, or Invalid without a copy, blocks saving for good, so a later start can still read the file.
        EditorSettingsLoad load();

        // Returns why the settings were not written, the previous file being as it was then. Empty when they were
        // written, or when saving is blocked.
        std::string save(const config::EditorPreferences& settings) const;

        bool savingBlocked() const { return blocked; }
        const std::filesystem::path& path() const { return filePath; }
        std::filesystem::path invalidCopy() const;

    private:
        std::filesystem::path filePath;
        bool blocked = false;
    };
}
