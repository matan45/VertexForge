#include "AssetReferenceScanner.hpp"
#include "AssetExtensions.hpp"
#include "../launch/EditorStateDirectory.hpp"
#include "../print/Log.hpp"
#include "../resource/AtomicFileWriter.hpp"
#include "../resource/PathKey.hpp"
#include "../terrain/TerrainSerializer.hpp"
#include "../threading/JobSystem.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <system_error>
#include <utility>

namespace fs = std::filesystem;

namespace asset
{
    namespace
    {
        // Keeps the keys in the order of the file.
        using json = nlohmann::ordered_json;

        struct AssetFile
        {
            fs::path path;
            bool updated = false;
            std::string error;
        };

        struct AssetFiles
        {
            std::vector<AssetFile> containers;
            std::vector<fs::path> terrains;
        };

        AssetFiles assetFilesBelow(const fs::path& root)
        {
            AssetFiles files;
            std::error_code ec;
            for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
                 !ec && it != end; it.increment(ec))
            {
                std::error_code entryError;
                // The editor's own state (.vertexforge: the lock, Play-mode saves) holds no assets
                // (VK-1682, VK-1684).
                if (it->is_directory(entryError))
                {
                    if (launch::isEditorStateDirectory(it->path()))
                        it.disable_recursion_pending();
                    continue;
                }

                const std::string extension = resource::foldedPathKey(it->path().extension().string());
                if (extensions::isJsonContainerExtension(extension))
                    files.containers.push_back({it->path(), false, {}});
                else if (extension == ".vfterrain")
                    files.terrains.push_back(it->path());
            }
            if (ec)
                vfLogError("Could not look through all of {} for references to moved files: {}", root.string(),
                           ec.message());
            return files;
        }

        // The names a file must contain to be worth parsing. Empty: too many to look for.
        std::vector<std::string> movedNames(std::span<const PathMove> moves)
        {
            constexpr size_t most = 16;
            std::vector<std::string> names;
            if (moves.size() > most)
                return names;
            for (const PathMove& move : moves)
                names.push_back(resource::foldedPathKey(fs::path(move.from).filename().string()));
            return names;
        }

        bool mayName(const std::string& text, const std::vector<std::string>& names)
        {
            if (names.empty() || text.find("\\u") != std::string::npos) // a letter may be written as its number
                return true;
            const std::string folded = resource::foldedPathKey(text);
            return std::ranges::any_of(names, [&folded](const std::string& name)
            {
                return folded.find(name) != std::string::npos;
            });
        }

        // Array elements inherit the key of the array.
        bool moveStrings(json& value, const std::string& key, const PathMoveMap& moves, const ReferenceFolders& folders)
        {
            if (value.is_string())
            {
                auto text = moves.movedReference(key, value.get_ref<const std::string&>(), folders);
                if (!text)
                    return false;
                value = std::move(*text);
                return true;
            }

            bool changed = false;
            if (value.is_object())
            {
                for (auto& [childKey, child] : value.items())
                    changed |= moveStrings(child, childKey, moves, folders);
            }
            else if (value.is_array())
            {
                for (json& child : value)
                    changed |= moveStrings(child, key, moves, folders);
            }
            return changed;
        }

        ReferenceFolders foldersOf(const fs::path& file, const PathMoveMap& movesBack, const ReferenceSearch& search)
        {
            ReferenceFolders folders{search.projectFolders, search.scriptsFolder, {}, file.parent_path().string()};
            const auto cameFrom = movesBack.movedPath(file.string());
            std::error_code ec; // a move keeps the time
            const bool savedSince = fs::last_write_time(file, ec) > search.movedAt && !ec;
            folders.holdingBefore =
                cameFrom && !savedSince ? fs::path(*cameFrom).parent_path().string() : folders.holdingAfter;
            return folders;
        }

        std::optional<std::string> textOf(const fs::path& file)
        {
            std::ifstream input(file, std::ios::binary);
            std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            return input.is_open() && !input.bad() ? std::optional(std::move(text)) : std::nullopt;
        }

        void updateContainer(AssetFile& file, const PathMoveMap& moves, const PathMoveMap& movesBack,
                             const std::vector<std::string>& names, const ReferenceSearch& search)
        {
            // The user works on while this runs: a file that was saved meanwhile is read again, or its edit is lost.
            constexpr int mostAttempts = 10;
            for (int attempt = 0; attempt < mostAttempts; ++attempt)
            {
                const std::optional<std::string> text = textOf(file.path);
                if (!text)
                {
                    std::error_code ec;
                    if (fs::exists(file.path, ec) || ec)
                        file.error = "it cannot be read";
                    return;
                }
                const ReferenceFolders folders = foldersOf(file.path, movesBack, search);
                if (folders.holdingBefore == folders.holdingAfter && !mayName(*text, names))
                    return;

                json content = json::parse(*text, nullptr, false);
                if (content.is_discarded())
                {
                    file.error = "it is not valid JSON";
                    return;
                }
                if (!moveStrings(content, "", moves, folders))
                    return;

                // Everything slow comes before the comparison: then only the swap is left.
                resource::AtomicFileWriter writer(file.path);
                writer.writeText(content.dump(2));
                if (writer.prepareCommit() && textOf(file.path) != text)
                    continue;
                file.updated = writer.commit();
                file.error = writer.error();
                return;
            }
            file.error = "it changes all the time";
        }

        // The error, or nothing.
        std::optional<std::string> updateTerrain(const fs::path& file, const PathMoveMap& moves,
                                                 const ReferenceFolders& folders, bool& updated)
        {
            terrain::TerrainFileHeader header;
            std::vector<terrain::TileIndexEntry> index;
            if (!terrain::TerrainSerializer::readHeader(file.string(), header, index))
                return "its header cannot be read";

            const auto materialPath = moves.movedReference("", header.materialPath, folders);
            if (!materialPath)
                return std::nullopt;

            // The length of the path shifts every tile offset, so only the serializer changes it, under its file lock.
            updated = terrain::TerrainSerializer::rewriteMaterialPath(file.string(), header.materialPath, *materialPath);
            if (!updated)
                return "it still names " + header.materialPath;
            return std::nullopt;
        }

        void reportFailures(const std::vector<std::string>& failures)
        {
            if (failures.empty())
                return;
            constexpr size_t shown = 10;
            std::string list;
            for (size_t i = 0; i < std::min(failures.size(), shown); ++i)
                list += (i == 0 ? "" : ", ") + failures[i];
            if (failures.size() > shown)
                list += " and " + std::to_string(failures.size() - shown) + " more";
            vfLogError("Files that may still have the old path of a moved asset: {}", list);
        }
    }

    ReferenceScanResult AssetReferenceScanner::updateReferences(std::span<const PathMove> moves,
                                                                const ReferenceSearch& search)
    {
        ReferenceScanResult result;
        const PathMoveMap moved(moves);
        if (moved.empty())
            return result;

        const PathMoveMap movedBack(reversedMoves(moves));
        const std::vector<std::string> names = movedNames(moves);

        AssetFiles files = assetFilesBelow(search.root);
        // The caller helps while it waits, so this also works on a job.
        threading::JobSystem::instance().parallelFor(
            static_cast<uint32_t>(files.containers.size()),
            [&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; ++i)
                {
                    AssetFile& file = files.containers[i];
                    try
                    {
                        updateContainer(file, moved, movedBack, names, search);
                    }
                    catch (const std::exception& e)
                    {
                        file.error = e.what();
                    }
                }
            },
            8, threading::JobPriority::NORMAL);

        std::vector<std::string> failures;
        const auto fail = [&result, &failures](const fs::path& file, const std::string& reason)
        {
            result.failedFiles.push_back(file.string());
            failures.push_back(file.string() + " (" + reason + ")");
        };

        for (const AssetFile& file : files.containers)
        {
            if (file.updated)
                result.updatedFiles.push_back(file.path.string());
            else if (!file.error.empty())
                fail(file.path, file.error);
        }

        for (const fs::path& file : files.terrains)
        {
            bool updated = false;
            if (const auto error = updateTerrain(file, moved, foldersOf(file, movedBack, search), updated))
                fail(file, *error);
            else if (updated)
                result.updatedFiles.push_back(file.string());
        }

        if (!result.updatedFiles.empty())
            vfLogInfo("Updated the paths of moved assets in {} files", result.updatedFiles.size());
        reportFailures(failures);
        return result;
    }
}
