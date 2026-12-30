#pragma once
#include "../resource/AssetTypes.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace asset
{
    class AssetDatabaseMigrator
    {
    public:
        struct MigrationResult
        {
            uint32_t assetsScanned = 0;
            uint32_t assetsRegistered = 0;  // that the database did not know before
            uint32_t metaFilesCreated = 0;
            uint32_t metaFilesRepaired = 0; // VK-1933: damaged, or without a GUID
            std::vector<std::string> errors;
        };

        // Gives every asset of the project a .vfmeta that can be read, and registers it. An asset keeps the GUID that
        // the database or the text of its damaged .vfmeta still knows. A damaged file is copied into the editor's
        // state folder (.vertexforge/damaged-meta) before it is replaced.
        static MigrationResult migrateProject(const std::string& projectRoot);

        // Detect asset type from file path (using extension)
        static resource::AssetType detectAssetTypeFromPath(const std::string& filePath);

    private:
        static resource::AssetType detectAssetType(const std::string& extension);
    };
}
