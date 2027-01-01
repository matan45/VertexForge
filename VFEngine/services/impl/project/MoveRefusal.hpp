#pragma once

#include "resource/PathKey.hpp"

#include <filesystem>
#include <span>
#include <string>
#include <system_error>
#include <unordered_set>

namespace services
{
    // VK-1970: why files cannot be moved now; empty when they can. `openFiles` are held in memory by the open scene (its
    // world and terrains) and would be written to their old place at the next save. Stop brings back a snapshot of the
    // scene that has the old paths.
    inline std::string moveRefusal(std::span<const std::string> paths, std::span<const std::string> openFiles,
                                   bool playing)
    {
        if (paths.empty())
            return {};
        if (playing)
            return "Files cannot be moved or renamed in Play mode. Stop Play first.";

        const auto absolute = [](const std::string& path)
        {
            std::error_code ec;
            const std::filesystem::path result = std::filesystem::absolute(path, ec);
            return (ec ? std::filesystem::path(path) : result).lexically_normal();
        };
        const auto keyOf = [](const std::filesystem::path& path)
        {
            const bool endsWithSeparator = !path.has_filename() && path.has_relative_path();
            return resource::foldedPathKey((endsWithSeparator ? path.parent_path() : path).string());
        };

        std::unordered_set<std::string> moving;
        for (const std::string& path : paths)
            moving.insert(keyOf(absolute(path)));

        for (const std::string& openFile : openFiles)
        {
            for (std::filesystem::path at = absolute(openFile); at.has_relative_path(); at = at.parent_path())
            {
                if (moving.contains(keyOf(at)))
                    return "'" + openFile + "' is open in the scene. Open another scene first.";
            }
        }
        return {};
    }
}
