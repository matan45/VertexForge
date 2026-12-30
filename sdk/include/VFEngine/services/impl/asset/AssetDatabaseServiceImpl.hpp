#pragma once
#include "../../interfaces/asset/IAssetDatabaseService.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/asset/AssetDatabaseEvents.hpp"
#include <asset/AssetDatabase.hpp>
#include <resource/AssetTypes.hpp>
#include <string>
#include <unordered_set>
#include <vector>

namespace services
{
    class AssetDatabaseServiceImpl : public IAssetDatabaseService
    {
    public:
        AssetDatabaseServiceImpl() = default;
        ~AssetDatabaseServiceImpl() override;

        void registerEventHandlers() override;

    private:
        void onProjectLoaded(const std::string& projectFilePath);
        void onProjectClosed();
        void onFileMoved(const std::string& oldPath, const std::string& newPath);
        void onFileDeleted(const std::string& path);
        void onFileAdded(const std::string& path);
        void onImportCompleted(const std::string& outputPath, resource::AssetType type,
                               const std::string& sourcePath);
        void onAssetSaved(const std::string& filePath);
        // Any thread. Tells the user about the assets that share a GUID: a DLL that finds them has a log of its own.
        void reportSharedGuids() const;
        // VK-1933. Main thread. Writes the .vfmeta files that could not be written before, and tells the user once
        // about each one that still cannot be. Runs wherever a reference to such an asset may just have been saved.
        // Calls reportSharedGuids() too.
        void saveMissingMetadata();
        // The .vfmeta files on disk, then what `index` knows about assets that lost theirs. False when the scan stopped
        // early: the database holds a part of the project then.
        bool rebuildFromDisk(const std::string& projectRoot, const std::vector<asset::AssetDatabaseEntry>& index);
        // Does nothing after a scan that stopped early: the saved index still knows the assets that it did not reach.
        bool saveIndex(const std::string& projectRoot) const;
        bool rebuildDatabase();
        ::events::assetdb::RegenerateMetadataResult regenerateMissingMetadata();
        std::string getProjectRoot() const;

        // Shared post-rebuild tail: rescan dependencies, persist the index, and broadcast the
        // rebuilt notification. Returns whether saveIndex succeeded.
        bool finalizeDatabaseRebuild(const std::string& projRoot);

        std::vector<::events::SubscriptionToken> subscriptions;
        std::unordered_set<asset::AssetGUID, asset::AssetGUID::Hash> reportedUnsavedMeta;
        bool scanIncomplete = false;
    };
}
