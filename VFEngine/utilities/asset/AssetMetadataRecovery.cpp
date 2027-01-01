#include "AssetMetadataRecovery.hpp"
#include "AssetDatabaseMigrator.hpp"
#include "../launch/ProjectPathRules.hpp"
#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace fs = std::filesystem;

namespace asset
{
    namespace
    {
        using PathKey = fs::path::string_type;

        PathKey keyOf(const std::string& path)
        {
            return launch::comparisonKey(fs::path(path));
        }
    }

    MetaRecoveryPlan planMetaRecovery(const std::vector<AssetDatabaseEntry>& known,
                                      const std::vector<AssetDatabaseEntry>& index,
                                      const std::vector<MetaRecoveryCandidate>& candidates)
    {
        std::unordered_set<AssetGUID, AssetGUID::Hash> used;
        for (const AssetDatabaseEntry& entry : known)
            used.insert(entry.guid);

        std::unordered_map<PathKey, const AssetDatabaseEntry*> indexByPath;
        for (const AssetDatabaseEntry& entry : index)
            indexByPath.emplace(keyOf(entry.path), &entry);

        struct Choice
        {
            const AssetDatabaseEntry* indexed = nullptr;
            AssetGUID guid;
        };
        std::vector<Choice> choices;
        choices.reserve(candidates.size());
        std::unordered_map<AssetGUID, uint32_t, AssetGUID::Hash> wanted;
        for (const MetaRecoveryCandidate& candidate : candidates)
        {
            Choice choice;
            if (const auto it = indexByPath.find(keyOf(candidate.assetPath)); it != indexByPath.end())
                choice.indexed = it->second;

            if (candidate.guidInText && !used.contains(*candidate.guidInText))
                choice.guid = *candidate.guidInText;
            else if (choice.indexed && !used.contains(choice.indexed->guid))
                choice.guid = choice.indexed->guid;

            if (choice.guid.isValid())
                ++wanted[choice.guid];
            choices.push_back(choice);
        }

        MetaRecoveryPlan plan;
        for (size_t i = 0; i < candidates.size(); ++i)
        {
            const MetaRecoveryCandidate& candidate = candidates[i];
            const Choice& choice = choices[i];
            if (choice.guid.isValid() && wanted[choice.guid] == 1)
            {
                RecoveredAsset asset;
                if (choice.indexed)
                    asset.entry = *choice.indexed;
                asset.entry.guid = choice.guid;
                asset.entry.path = candidate.assetPath;
                if (asset.entry.type == resource::AssetType::COUNT)
                    asset.entry.type = AssetDatabaseMigrator::detectAssetTypeFromPath(candidate.assetPath);
                asset.state = candidate.state;
                plan.recovered.push_back(std::move(asset));
            }
            else if (candidate.state == MetaFileState::Damaged || candidate.state == MetaFileState::InUse)
            {
                plan.lost.push_back(candidate);
            }
        }
        return plan;
    }

    MetaRecoveryPlan recoverAssets(const std::string& projectRoot, const std::vector<AssetDatabaseEntry>& index,
                                   const MetaFileProblems& problems, MetaWrite write)
    {
        auto& db = AssetDatabase::instance();
        std::error_code ec;

        std::vector<MetaRecoveryCandidate> candidates;
        std::unordered_set<PathKey> handled;
        for (const std::string& metaText : problems.unreadable)
        {
            const fs::path metaPath(metaText);
            const std::string assetPath = (metaPath.parent_path() / metaPath.stem()).string();
            handled.insert(keyOf(assetPath));
            if (!fs::is_regular_file(assetPath, ec)) continue;

            MetaFileContent content = AssetMetadataSerializer::read(metaPath);
            if (content.state == MetaFileState::Readable)
            {
                // It was in use for a moment only.
                registerFromMeta(content.metadata->guid, assetPath, content.metadata->type,
                                 content.metadata->importSourcePath, content.metadata->pluginTypeId);
                continue;
            }
            candidates.push_back({assetPath, content.state, content.guidInText});
        }

        std::vector<AssetDatabaseEntry> known = db.getAllAssets();
        for (const AssetDatabaseEntry& entry : known)
            handled.insert(keyOf(entry.path));
        // Their GUIDs are taken as well: the asset may come back to its .vfmeta.
        known.insert(known.end(), problems.orphaned.begin(), problems.orphaned.end());

        const fs::path root(projectRoot);
        for (const AssetDatabaseEntry& entry : index)
        {
            // An asset outside the project gets its GUID when something names it (AssetRef::fromPath).
            if (handled.contains(keyOf(entry.path)) || !launch::lexicallyRelativeInside(root, fs::path(entry.path)))
                continue;
            if (!fs::is_regular_file(entry.path, ec)) continue;
            if (AssetMetadataSerializer::read(AssetMetadataSerializer::getMetaPath(entry.path)).state !=
                MetaFileState::Missing)
                continue;
            candidates.push_back({entry.path, MetaFileState::Missing, std::nullopt});
        }

        MetaRecoveryPlan plan = planMetaRecovery(known, index, candidates);
        for (const RecoveredAsset& asset : plan.recovered)
        {
            const AssetDatabaseEntry& entry = asset.entry;
            db.registerAssetWithGUID(entry.guid, entry.path, entry.type, entry.importSource, entry.pluginTypeId);
            if (write == MetaWrite::Allowed && asset.state == MetaFileState::Missing &&
                !AssetMetadataSerializer::save(metadataFromEntry(entry),
                                               AssetMetadataSerializer::getMetaPath(entry.path)))
            {
                db.noteMetaNotSaved(entry.guid);
            }
        }
        return plan;
    }

    bool registerFromMeta(const AssetGUID& guid, const std::string& path, resource::AssetType type,
                          const std::string& importSource, const std::string& pluginTypeId)
    {
        auto& db = AssetDatabase::instance();
        // No lock is held while the files are looked at, so another thread may give the GUID away meanwhile: look again.
        for (;;)
        {
            const auto known = db.getPath(guid);
            if (const auto other = db.otherAssetWithGUID(guid, path))
            {
                // A file operation moves the .vfmeta first: the asset is still at the old place, and no copy of it.
                std::error_code missing;
                if (!fs::exists(path, missing))
                    return false;
                if (db.addPath(guid, path))
                    db.noteSharedGuid(path, *other);
                return false;
            }

            // The caller may write the name in another case than the file has on disk, or name it through a junction:
            // the known spelling stays.
            std::error_code ec;
            const bool sameAsset = known && (keyOf(*known) == keyOf(path) || fs::equivalent(*known, path, ec));
            if (db.registerAssetIfOwnedBy(known, guid, sameAsset ? *known : path, type, importSource, pluginTypeId))
            {
                db.addPath(guid, path);
                return true;
            }
        }
    }

    AssetMetadata metadataFromEntry(const AssetDatabaseEntry& entry)
    {
        AssetMetadata metadata;
        metadata.guid = entry.guid;
        metadata.type = entry.type;
        metadata.importSourcePath = entry.importSource;
        metadata.pluginTypeId = entry.pluginTypeId;
        return metadata;
    }

    void stampImportTimestamp(AssetMetadata& metadata)
    {
        const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
        std::tm local{};
        localtime_s(&local, &now);
        std::ostringstream text;
        text << std::put_time(&local, "%Y-%m-%d %H:%M:%S");
        metadata.importTimestamp = text.str();
    }

    AssetGUID refreshAssetMeta(const std::string& assetPath, resource::AssetType type, const std::string& importSource,
                               const AssetGUID& minted)
    {
        auto& db = AssetDatabase::instance();
        const fs::path metaPath = AssetMetadataSerializer::getMetaPath(assetPath);
        const auto existing = AssetMetadataSerializer::load(metaPath);
        if (!existing && !AssetMetadataSerializer::mayCreate(metaPath))
            return db.getGUID(assetPath).value_or(AssetGUID::invalid());

        AssetMetadata metadata = existing.value_or(AssetMetadata{});
        if (!existing)
            metadata.guid = minted.isValid() ? minted : db.guidForNewMeta(assetPath);
        metadata.type = type;
        metadata.importSourcePath = importSource;
        metadata.formatVersion = AssetMetadata::kCurrentFormatVersion;
        stampImportTimestamp(metadata);
        const bool saved = AssetMetadataSerializer::save(metadata, metaPath);

        registerFromMeta(metadata.guid, assetPath, type, importSource, metadata.pluginTypeId);
        if (!saved && !existing)
            db.noteMetaNotSaved(metadata.guid);
        return metadata.guid;
    }
}
