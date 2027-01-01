#pragma once

#include "PathMoveRules.hpp"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace asset
{
    struct ReferenceScanResult
    {
        std::vector<std::string> updatedFiles;
        std::vector<std::string> failedFiles; // may still have an old path
    };

    // Which files are searched, and the folders where the relative paths in them start (ReferenceFolders).
    struct ReferenceSearch
    {
        std::string root;
        std::vector<std::string> projectFolders;
        std::string scriptsFolder;
        // When the files had moved. What was saved later is written from its new folder already.
        std::filesystem::file_time_type movedAt = std::filesystem::file_time_type::max();
    };

    class AssetReferenceScanner
    {
    public:
        // VK-1970: gives every asset file the new paths of what moved. Call it when the files are at their new place.
        // It reads the whole project, so make one call for all the moves of an operation. A file that is saved meanwhile
        // keeps the edit, but no file may move: it would be missed. One error names the files that it could not update.
        static ReferenceScanResult updateReferences(std::span<const PathMove> moves, const ReferenceSearch& search);
    };
}
