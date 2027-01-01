#pragma once

#include "AssetExtensions.hpp"
#include "PathMove.hpp"
#include "../launch/ProjectPathRules.hpp"
#include "../resource/PathKey.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

// VK-1970: what a stored path reads after files or folders moved. Compares text only, never the disk.
namespace asset
{
    // From which folder a relative path under a JSON key starts, as the code that reads it resolves it.
    enum class PathBase
    {
        Project,
        HoldingFile, // the folder of the file that holds the path
        Scripts
    };

    inline PathBase pathBaseOfKey(std::string_view key)
    {
        if (key == "settingsRefPath" || key == "terrainRefPath")
            return PathBase::HoldingFile;
        if (key == "scriptPath")
            return PathBase::Scripts;
        return PathBase::Project;
    }

    struct ReferenceFolders
    {
        std::vector<std::string> project; // the working directory, then the folder of the .vfproj when it differs
        std::string scripts;
        std::string holdingBefore; // the folder of the file that holds the path, before and after the moves
        std::string holdingAfter;
    };

    class PathMoveMap
    {
    public:
        explicit PathMoveMap(std::span<const PathMove> moves)
        {
            for (const PathMove& move : moves)
                targets.insert_or_assign(resource::foldedPathKey(absoluteForm(move.from)), absoluteForm(move.to));
        }

        bool empty() const { return targets.empty(); }

        // Where the file or folder is now, with '/'. Nothing when it did not move.
        std::optional<std::string> movedPath(const std::string& path) const
        {
            if (path.empty() || targets.empty())
                return std::nullopt;

            // The path itself, then each folder above it, so the innermost move counts.
            const std::string absolute = absoluteForm(path);
            const std::string key = resource::foldedPathKey(absolute);
            for (size_t end = key.size(); end != std::string::npos && end > 0; end = key.rfind('/', end - 1))
            {
                const auto it = targets.find(key.substr(0, end));
                if (it == targets.end())
                    continue;
                std::string moved = it->second + absolute.substr(end);
                return moved == absolute ? std::nullopt : std::optional(std::move(moved));
            }
            return std::nullopt;
        }

        // A stored path that is absolute or starts at one of `folders`, in the same form and with the same slashes.
        std::optional<std::string> movedText(const std::string& stored, std::span<const std::string> folders) const
        {
            if (stored.empty())
                return std::nullopt;
            if (std::filesystem::path(stored).is_absolute())
                return changed(stored, movedPath(stored));

            for (const std::string& folder : folders)
            {
                if (folder.empty())
                    continue;
                const auto moved = movedPath((std::filesystem::path(folder) / stored).string());
                if (!moved)
                    continue;
                const auto inside = launch::lexicallyRelativeInside(absoluteForm(folder), *moved);
                return changed(stored, inside ? inside->generic_string() : *moved);
            }
            return std::nullopt;
        }

        // The new text of a string in an asset file. Nothing when it is no asset path or still right.
        std::optional<std::string> movedReference(std::string_view key, const std::string& stored,
                                                  const ReferenceFolders& folders) const
        {
            if (!looksLikeAssetPath(stored))
                return std::nullopt;

            switch (pathBaseOfKey(key))
            {
            case PathBase::HoldingFile:
                if (!std::filesystem::path(stored).is_absolute())
                    return movedBesideHolder(stored, folders);
                break;
            case PathBase::Scripts:
                // A scene stores a project path under the same key as a behavior tree its script.
                if (auto moved = movedText(stored, {&folders.scripts, 1}))
                    return moved;
                break;
            case PathBase::Project:
                break;
            }
            return movedText(stored, folders.project);
        }

    private:
        std::unordered_map<std::string, std::string> targets; // by folded `from`

        static std::string absoluteForm(const std::string& path)
        {
            std::filesystem::path result(path);
            if (!result.is_absolute())
            {
                std::error_code ec;
                const std::filesystem::path absolute = std::filesystem::absolute(result, ec);
                if (!ec)
                    result = absolute;
            }
            std::string text = result.lexically_normal().generic_string();
            while (text.size() > 1 && text.back() == '/')
                text.pop_back();
            return text;
        }

        static bool looksLikeAssetPath(const std::string& text)
        {
            constexpr size_t longestPath = 1024; // longer is shader code or other content
            if (text.size() > longestPath || text.find_first_of("\r\n") != std::string::npos)
                return false;
            const size_t dot = text.find_last_of('.');
            if (dot == std::string::npos || dot == 0)
                return false;
            const std::string extension = resource::foldedPathKey(std::string_view(text).substr(dot));
            return extensions::isAssetExtension(extension) || extension == ".vfsector" || extension == ".vfhlod";
        }

        static std::optional<std::string> changed(const std::string& stored, std::optional<std::string> moved)
        {
            if (!moved)
                return std::nullopt;
            if (stored.find('\\') != std::string::npos)
                std::ranges::replace(*moved, '/', '\\');
            return *moved == stored ? std::nullopt : std::move(moved);
        }

        std::optional<std::string> movedBesideHolder(const std::string& stored, const ReferenceFolders& folders) const
        {
            const std::string before = absoluteForm((std::filesystem::path(folders.holdingBefore) / stored).string());
            const auto moved = movedPath(before);
            const std::string holder = absoluteForm(folders.holdingAfter);
            const bool holderMoved = resource::foldedPathKey(absoluteForm(folders.holdingBefore)) !=
                                     resource::foldedPathKey(holder);
            if (!moved && !holderMoved)
                return std::nullopt;
            return changed(stored, relativeWithParents(holder, moved.value_or(before)));
        }

        // Also upwards, with "..". Absolute when the two are on different drives.
        static std::string relativeWithParents(const std::filesystem::path& folder, const std::filesystem::path& target)
        {
            if (!launch::componentEquals(folder.root_path(), target.root_path()))
                return target.generic_string();

            auto from = folder.begin();
            auto to = target.begin();
            while (from != folder.end() && to != target.end() && launch::componentEquals(*from, *to))
            {
                ++from;
                ++to;
            }
            std::filesystem::path relative;
            for (; from != folder.end(); ++from)
                relative /= "..";
            for (; to != target.end(); ++to)
                relative /= *to;
            return relative.generic_string();
        }
    };
}
