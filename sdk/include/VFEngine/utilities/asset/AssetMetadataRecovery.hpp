#pragma once
#include "AssetDatabase.hpp"
#include "AssetMetadataSerializer.hpp"
#include <optional>
#include <string>
#include <vector>

// VK-1933: the GUID of an asset lives in its .vfmeta. When that file is gone or damaged, the last saved index of the
// database (assetdb.json) may still know the GUID. Everything that refers to the asset depends on it, so it is taken
// back when a project opens.
namespace asset
{
    // An asset that is on disk and has no .vfmeta to give its GUID.
    struct MetaRecoveryCandidate
    {
        std::string assetPath;
        MetaFileState state = MetaFileState::Missing;
        std::optional<AssetGUID> guidInText; // see MetaFileContent
    };

    struct RecoveredAsset
    {
        AssetDatabaseEntry entry;
        MetaFileState state = MetaFileState::Missing;
    };

    struct MetaRecoveryPlan
    {
        std::vector<RecoveredAsset> recovered;
        std::vector<MetaRecoveryCandidate> lost; // a .vfmeta is there, but nobody knows its GUID any more
    };

    // Which GUID each candidate gets. `known` holds the assets with a readable .vfmeta, `index` those of the last
    // index. The text of a damaged .vfmeta counts more than the index, which may be old. No GUID is given out that a
    // readable .vfmeta holds, or that two candidates would get.
    MetaRecoveryPlan planMetaRecovery(const std::vector<AssetDatabaseEntry>& known,
                                      const std::vector<AssetDatabaseEntry>& index,
                                      const std::vector<MetaRecoveryCandidate>& candidates);

    // Call after AssetDatabase::rebuildFromMetaFiles(), with the `unreadable` files it found. Registers what can be
    // recovered. A .vfmeta that is gone is written again; one that is there stays as it is, because only the user
    // decides about it (AssetDatabaseMigrator repairs it on request).
    MetaRecoveryPlan recoverAssets(const std::string& projectRoot, const std::vector<AssetDatabaseEntry>& index,
                                   const std::vector<std::string>& unreadable);

    // Registers the asset at `path`, whose .vfmeta holds `guid`. A file that was copied outside the editor brings the
    // GUID of its original: as long as that one is on disk it keeps the GUID, `path` only leads to it, the pair is
    // noted once for the user (AssetDatabase::noteSharedGuid), and the result is false.
    bool registerFromMeta(const AssetGUID& guid, const std::string& path, resource::AssetType type,
                          const std::string& importSource, const std::string& pluginTypeId);

    // What a new .vfmeta can say about an asset that the database knows.
    AssetMetadata metadataFromEntry(const AssetDatabaseEntry& entry);
}
