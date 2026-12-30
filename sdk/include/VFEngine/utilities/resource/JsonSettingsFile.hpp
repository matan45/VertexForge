#pragma once

#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace resource
{
    // One JSON file with settings, for an owner that loads it, changes it and saves it. A file that load() could not
    // read is not lost: save() copies it first.
    class JsonSettingsFile
    {
    public:
        // An empty object when there is no file, or when it cannot be read; then `error` names it and its future copy.
        nlohmann::json load(const std::filesystem::path& path, std::string& error);

        // Creates the folder too. False: `error` says why, and the file is as it was.
        [[nodiscard]] bool save(const std::filesystem::path& path, std::string_view text, std::string& error);

    private:
        bool unreadable = false;
    };
}
