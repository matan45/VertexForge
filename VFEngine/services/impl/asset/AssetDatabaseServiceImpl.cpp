#include "AssetDatabaseServiceImpl.hpp"
#include "../../events/asset/AssetDatabaseEvents.hpp"
#include "../../events/project/ProjectEvents.hpp"
#include "../../events/project/FileOperationsEvents.hpp"
#include "../../events/project/ResourceEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "asset/AssetDatabase.hpp"
#include "asset/AssetTypeRegistry.hpp"
#include "asset/AssetMetadataRecovery.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include "asset/AssetDatabaseMigrator.hpp"
#include "asset/DependencyScanner.hpp"
#include "launch/EditorStateDirectory.hpp"
#include "launch/ProjectPathRules.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

namespace fs = std::filesystem;

namespace services
{
    namespace
    {
        std::string pluginTypeIdForAsset(const std::string& filePath, resource::AssetType type)
        {
            if (type != resource::AssetType::PluginAsset)
                return {};

            asset::AssetTypeRecord rec;
            const std::string extension = fs::path(filePath).extension().string();
            if (asset::AssetTypeRegistry::instance().findByExtension(extension, rec))
                return rec.typeId;

            return {};
        }


        // The GUID is already registered; without a .vfmeta it must not get lost (VK-1933).
        void saveNewMeta(const asset::AssetMetadata& metadata, const fs::path& metaPath)
        {
            if (!asset::AssetMetadataSerializer::save(metadata, metaPath))
                asset::AssetDatabase::instance().noteMetaNotSaved(metadata.guid);
        }

        const char* describeProblem(asset::MetaFileState state)
        {
            switch (state)
            {
            case asset::MetaFileState::NoGuid:
                return "has no ID in it";
            case asset::MetaFileState::InUse:
                return "cannot be read, another program may have it open";
            default:
                return "is damaged";
            }
        }

        void reportRecovery(const asset::MetaRecoveryPlan& plan)
        {
            size_t missing = 0;
            for (const asset::RecoveredAsset& recovered : plan.recovered)
            {
                if (recovered.state == asset::MetaFileState::Missing)
                {
                    ++missing;
                    continue;
                }
                const bool repairable = recovered.state != asset::MetaFileState::InUse;
                vfLogError("'{}' {}. The asset keeps its ID for this session.{}",
                           asset::AssetMetadataSerializer::getMetaPath(recovered.entry.path).string(),
                           describeProblem(recovered.state),
                           repairable ? " Use Regenerate Metadata in the content browser to repair the file." : "");
            }
            for (const asset::MetaRecoveryCandidate& lost : plan.lost)
            {
                vfLogError("'{}' {}, and the ID of the asset is not known, so references to it may be broken. Restore "
                           "the file from version control, or delete it to give the asset a new ID.",
                           asset::AssetMetadataSerializer::getMetaPath(lost.assetPath).string(),
                           describeProblem(lost.state));
            }
            if (missing > 0)
                vfLogInfo("{} assets had no .vfmeta any more and got their IDs back from assetdb.json", missing);
        }

        // VK-1988: one message for all of them, at every open until the user decides.
        void reportOrphanedMeta(const std::vector<asset::AssetDatabaseEntry>& orphaned, const std::string& projectRoot)
        {
            if (orphaned.empty())
                return;

            std::vector<std::string> names;
            for (const asset::AssetDatabaseEntry& entry : orphaned)
            {
                const fs::path metaPath = asset::AssetMetadataSerializer::getMetaPath(entry.path);
                const auto inside = launch::lexicallyRelativeInside(fs::path(projectRoot), metaPath);
                names.push_back(inside ? inside->generic_string() : metaPath.generic_string());
            }
            std::ranges::sort(names);

            constexpr size_t shown = 10;
            std::string list;
            for (size_t i = 0; i < std::min(names.size(), shown); ++i)
                list += (i == 0 ? "" : ", ") + names[i];
            if (names.size() > shown)
                list += " and " + std::to_string(names.size() - shown) + " more";
            vfLogWarning(".vfmeta files whose asset is not there: {}. Bring the asset back, for example from version "
                         "control, or delete the .vfmeta when the asset was moved or removed on purpose.", list);
        }

        // A folder that was copied outside the editor holds the .vfmeta files of its originals. `displaced` comes from
        // AssetDatabase::rebuildFromMetaFiles().
        void settleSharedGuids(std::vector<asset::AssetDatabaseEntry> displaced,
                               const std::vector<asset::AssetDatabaseEntry>& index)
        {
            auto& db = asset::AssetDatabase::instance();
            for (asset::AssetDatabaseEntry& entry : displaced)
            {
                // The asset that had the GUID before keeps it, not the one that happens to be read last.
                const auto before = std::ranges::find(index, entry.guid, &asset::AssetDatabaseEntry::guid);
                const auto owner = db.getEntry(entry.guid);
                if (!owner || before == index.end() ||
                    !launch::componentEquals(fs::path(before->path), fs::path(entry.path)))
                    continue;
                db.registerAssetWithGUID(entry.guid, entry.path, entry.type, entry.importSource, entry.pluginTypeId);
                entry = *owner;
            }
            for (const asset::AssetDatabaseEntry& entry : displaced)
                db.noteSharedGuid(entry.path, db.getPath(entry.guid).value_or(""));
        }

        // The .vfmeta files of an asset, or of everything in a folder.
        std::vector<fs::path> metaPathsAt(const fs::path& path)
        {
            std::error_code ec;
            if (!fs::is_directory(path, ec))
                return {asset::AssetMetadataSerializer::getMetaPath(path)};

            std::vector<fs::path> metaPaths;
            for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
            {
                if (launch::isEditorStateDirectory(it->path()))
                    it.disable_recursion_pending();
                else if (it->path().extension() == ".vfmeta")
                    metaPaths.push_back(it->path());
            }
            if (ec)
                vfLogWarning("Could not list all of the folder {}: {}", path.string(), ec.message());
            return metaPaths;
        }
    }

    AssetDatabaseServiceImpl::~AssetDatabaseServiceImpl()
    {
        auto& dispatcher = events::EventDispatcher::instance();
        for (auto& token : subscriptions)
        {
            dispatcher.unsubscribe(token);
        }
    }

    void AssetDatabaseServiceImpl::registerEventHandlers()
    {
        auto& dispatcher = events::EventDispatcher::instance();

        // Commands
        dispatcher.registerCommandHandler<events::assetdb::RegisterAssetCommand>(
            [this](const events::assetdb::RegisterAssetCommand& cmd)
            {
                auto& db = asset::AssetDatabase::instance();
                auto metaPath = asset::AssetMetadataSerializer::getMetaPath(cmd.path);
                const auto existingMeta = asset::AssetMetadataSerializer::load(metaPath);
                if (!existingMeta && !asset::AssetMetadataSerializer::mayCreate(metaPath))
                    return db.getGUID(cmd.path).value_or(asset::AssetGUID::invalid());

                asset::AssetGUID guid;
                if (existingMeta)
                {
                    guid = existingMeta->guid;
                    if (!asset::registerFromMeta(guid, cmd.path, cmd.type, cmd.importSource,
                                                 existingMeta->pluginTypeId))
                    {
                        reportSharedGuids();
                        return guid;
                    }
                }
                else
                {
                    guid = db.registerAsset(cmd.path, cmd.type, cmd.importSource);
                }

                // Import options, dependencies and fracture data of an existing .vfmeta stay.
                asset::AssetMetadata metadata = existingMeta.value_or(asset::AssetMetadata{});
                metadata.guid = guid;
                metadata.type = cmd.type;
                metadata.importSourcePath = cmd.importSource;
                metadata.formatVersion = asset::AssetMetadata::kCurrentFormatVersion;
                asset::stampImportTimestamp(metadata);
                if (existingMeta)
                    asset::AssetMetadataSerializer::save(metadata, metaPath);
                else
                    saveNewMeta(metadata, metaPath);
                saveMissingMetadata();

                // Publish notification
                events::assetdb::AssetRegisteredNotification notification;
                notification.guid = guid;
                notification.path = cmd.path;
                notification.type = cmd.type;
                events::EventDispatcher::instance().publish(notification);

                return guid;
            });

        dispatcher.registerCommandHandler<events::assetdb::UnregisterAssetCommand>(
            [](const events::assetdb::UnregisterAssetCommand& cmd)
            {
                // Remove .vfmeta sidecar
                auto pathOpt = asset::AssetDatabase::instance().getPath(cmd.guid);
                if (pathOpt)
                {
                    auto metaPath = asset::AssetMetadataSerializer::getMetaPath(*pathOpt);
                    std::error_code ec;
                    fs::remove(metaPath, ec);
                }

                asset::AssetDatabase::instance().unregisterAsset(cmd.guid);
            });

        dispatcher.registerCommandHandler<events::assetdb::RebuildDatabaseCommand>(
            [this](const events::assetdb::RebuildDatabaseCommand&)
            {
                return rebuildDatabase();
            });

        dispatcher.registerCommandHandler<events::assetdb::RegenerateMissingMetadataCommand>(
            [this](const events::assetdb::RegenerateMissingMetadataCommand&)
            {
                return regenerateMissingMetadata();
            });

        // Queries
        dispatcher.registerQueryHandler<events::assetdb::GetAssetPathQuery>(
            [](const events::assetdb::GetAssetPathQuery& q)
            {
                return asset::AssetDatabase::instance().getPath(q.guid);
            });

        dispatcher.registerQueryHandler<events::assetdb::GetAssetGUIDQuery>(
            [](const events::assetdb::GetAssetGUIDQuery& q)
            {
                return asset::AssetDatabase::instance().getGUID(q.path);
            });

        dispatcher.registerQueryHandler<events::assetdb::GetAssetDependentsQuery>(
            [](const events::assetdb::GetAssetDependentsQuery& q)
            {
                return asset::AssetDatabase::instance().getDependents(q.guid);
            });

        dispatcher.registerQueryHandler<events::assetdb::GetAssetDependenciesQuery>(
            [](const events::assetdb::GetAssetDependenciesQuery& q)
            {
                return asset::AssetDatabase::instance().getDependencies(q.guid);
            });

        dispatcher.registerQueryHandler<events::assetdb::GetAssetCountQuery>(
            [](const events::assetdb::GetAssetCountQuery&)
            {
                return asset::AssetDatabase::instance().getAssetCount();
            });

        dispatcher.registerQueryHandler<events::assetdb::GetAssetTypeQuery>(
            [](const events::assetdb::GetAssetTypeQuery& q) -> std::optional<resource::AssetType>
            {
                auto& db = asset::AssetDatabase::instance();
                auto guid = db.getGUID(db.resolveAssetPath(q.path));
                if (!guid) return std::nullopt;
                auto entry = db.getEntry(*guid);
                if (!entry || entry->type == resource::AssetType::COUNT) return std::nullopt;
                return entry->type;
            });

        // Nobody can use an asset whose file is gone. The database may still know it: something refers to it, or the file
        // was deleted outside the editor.
        auto toEntryData = [](const std::vector<asset::AssetDatabaseEntry>& entries)
        {
            std::vector<events::assetdb::AssetEntryData> result;
            result.reserve(entries.size());
            for (const auto& entry : entries)
            {
                std::error_code ec;
                if (fs::exists(entry.path, ec) || ec)
                    result.push_back({entry.guid, entry.path, entry.type});
            }
            return result;
        };

        dispatcher.registerQueryHandler<events::assetdb::GetAllAssetsQuery>(
            [toEntryData](const events::assetdb::GetAllAssetsQuery&)
            {
                return toEntryData(asset::AssetDatabase::instance().getAllAssets());
            });

        dispatcher.registerQueryHandler<events::assetdb::GetAssetsByTypeQuery>(
            [toEntryData](const events::assetdb::GetAssetsByTypeQuery& q)
            {
                return toEntryData(asset::AssetDatabase::instance().getAssetsByType(q.type));
            });

        // Subscribe to notifications
        subscriptions.push_back(
            dispatcher.subscribe<events::project::ProjectLoadedNotification>(
                [this](const events::project::ProjectLoadedNotification& n)
                {
                    onProjectLoaded(n.filePath);
                }));

        subscriptions.push_back(
            dispatcher.subscribe<events::project::ProjectClosedNotification>(
                [this](const events::project::ProjectClosedNotification&)
                {
                    onProjectClosed();
                }));

        subscriptions.push_back(
            dispatcher.subscribe<events::fileops::FileMovedNotification>(
                [this](const events::fileops::FileMovedNotification& n)
                {
                    onFileMoved(n.oldPath, n.newPath);
                }));

        subscriptions.push_back(
            dispatcher.subscribe<events::fileops::FileDeletedNotification>(
                [this](const events::fileops::FileDeletedNotification& n)
                {
                    onFileDeleted(n.path);
                }));

        subscriptions.push_back(
            dispatcher.subscribe<events::fileops::FileAddedNotification>(
                [this](const events::fileops::FileAddedNotification& n)
                {
                    onFileAdded(n.path);
                }));

        subscriptions.push_back(
            dispatcher.subscribe<events::resource::ImportCompletedNotification>(
                [this](const events::resource::ImportCompletedNotification& n)
                {
                    for (const auto& result : n.results)
                    {
                        if (result.success && !result.outputPath.empty())
                        {
                            onImportCompleted(result.outputPath, result.assetType, result.sourcePath);
                        }
                    }
                    saveMissingMetadata();
                }));

        subscriptions.push_back(
            dispatcher.subscribe<events::resource::AssetSavedNotification>(
                [this](const events::resource::AssetSavedNotification& n)
                {
                    onAssetSaved(n.filePath);
                    saveMissingMetadata();
                }));

        // A scene does not announce itself with AssetSavedNotification.
        subscriptions.push_back(
            dispatcher.subscribe<events::scene::SceneSavedNotification>(
                [this](const events::scene::SceneSavedNotification&)
                {
                    saveMissingMetadata();
                }));

        subscriptions.push_back(
            dispatcher.subscribe<events::scene::SceneLoadedNotification>(
                [this](const events::scene::SceneLoadedNotification&)
                {
                    reportSharedGuids();
                }));
    }

    void AssetDatabaseServiceImpl::onProjectLoaded(const std::string& projectFilePath)
    {
        std::string projectRoot = fs::path(projectFilePath).parent_path().string();

        auto& db = asset::AssetDatabase::instance();

        // Before the migration: a project that lost every .vfmeta would get new GUIDs for all its assets.
        const bool scanned = rebuildFromDisk(projectRoot, asset::AssetDatabase::readIndex(projectRoot));

        if (scanned && db.getAssetCount() == 0)
        {
            // First-time migration: generate .vfmeta for all existing assets
            auto migrationResult = asset::AssetDatabaseMigrator::migrateProject(projectRoot);
            for (const std::string& error : migrationResult.errors)
                vfLogError("Asset migration: {}", error);
            if (migrationResult.assetsRegistered > 0)
            {
                vfLogInfo("Migrated project: registered {} assets, created {} meta files",
                          migrationResult.assetsRegistered, migrationResult.metaFilesCreated);
            }
        }

        // Scan dependencies and save index
        asset::DependencyScanner::scanAll(projectRoot);
        saveIndex(projectRoot);
        saveMissingMetadata();

        events::assetdb::AssetDatabaseRebuiltNotification notification;
        notification.assetCount = static_cast<uint32_t>(db.getAssetCount());
        events::EventDispatcher::instance().publish(notification);

        vfLogInfo("Asset database loaded with {} assets", db.getAssetCount());
    }

    void AssetDatabaseServiceImpl::onProjectClosed()
    {
        saveMissingMetadata();
        reportedUnsavedMeta.clear();

        std::string projRoot = getProjectRoot();
        if (!projRoot.empty())
        {
            saveIndex(projRoot);
        }
        asset::AssetDatabase::instance().clear();
    }

    void AssetDatabaseServiceImpl::reportSharedGuids() const
    {
        const std::string projRoot = getProjectRoot();
        for (const auto& [path, ownerPath] : asset::AssetDatabase::instance().takeSharedGuids())
        {
            // Regenerate Metadata does not reach a file outside the project, and another project may need its .vfmeta.
            if (!projRoot.empty() && !launch::liesInside(projRoot, path))
            {
                vfLogWarning("'{}' is not in the project and has the same ID as '{}', which is used instead.", path,
                             ownerPath);
                continue;
            }
            vfLogError("'{}' has the same ID as '{}'. Delete '{}' and use Regenerate Metadata in the content browser "
                       "to give it a new one.",
                       path, ownerPath, asset::AssetMetadataSerializer::getMetaPath(path).string());
        }
    }

    void AssetDatabaseServiceImpl::saveMissingMetadata()
    {
        auto& db = asset::AssetDatabase::instance();
        std::vector<std::string> failed;
        for (const asset::AssetDatabaseEntry& entry : db.getAssetsWithoutSavedMeta())
        {
            std::error_code ec;
            if (!fs::exists(entry.path, ec))
                continue; // it may still appear

            const fs::path metaPath = asset::AssetMetadataSerializer::getMetaPath(entry.path);
            const asset::MetaFileContent content = asset::AssetMetadataSerializer::read(metaPath);
            if (content.state == asset::MetaFileState::Readable)
            {
                // Somebody else wrote it, or an undo brought it back: the GUID in the file counts.
                const asset::AssetMetadata& metadata = *content.metadata;
                if (metadata.guid != entry.guid)
                {
                    db.unregisterAsset(entry.guid);
                    const bool registered = asset::registerFromMeta(
                        metadata.guid, entry.path,
                        metadata.type != resource::AssetType::COUNT ? metadata.type : entry.type,
                        metadata.importSourcePath, metadata.pluginTypeId);
                    if (const std::string projRoot = getProjectRoot(); registered && !projRoot.empty())
                        asset::DependencyScanner::scanAsset(metadata.guid, entry.path, projRoot);
                }
                db.noteMetaSaved(entry.guid);
                continue;
            }

            if (content.state == asset::MetaFileState::Missing || content.state == asset::MetaFileState::NoGuid)
            {
                asset::AssetMetadata metadata = content.metadata.value_or(asset::metadataFromEntry(entry));
                metadata.guid = entry.guid;
                if (metadata.type == resource::AssetType::COUNT)
                    metadata.type = entry.type;
                if (asset::AssetMetadataSerializer::save(metadata, metaPath))
                {
                    db.noteMetaSaved(entry.guid);
                    continue;
                }
            }
            if (reportedUnsavedMeta.insert(entry.guid).second)
                failed.push_back(entry.path);
        }
        reportSharedGuids();
        if (failed.empty())
            return;

        // Now, not only when the project closes: after a crash the next open finds the GUID there.
        const std::string projRoot = getProjectRoot();
        const bool inIndex = !projRoot.empty() && saveIndex(projRoot);
        for (const std::string& path : failed)
        {
            vfLogError("The .vfmeta of '{}' could not be written, so its ID is {}. Make the folder writable; the editor "
                       "tries again at the next save.", path,
                       inIndex ? "only in assetdb.json" : "lost when the project closes");
        }
    }

    void AssetDatabaseServiceImpl::onFileMoved(const std::string& oldPath, const std::string& newPath)
    {
        auto& db = asset::AssetDatabase::instance();
        const size_t oldLength = asset::AssetDatabase::normalizePath(oldPath).size();

        // VK-1930: a folder moves every asset in it. FileOperationsServiceImpl has already moved the .vfmeta files.
        for (const asset::AssetDatabaseEntry& entry : db.getAssetsAt(oldPath))
        {
            const std::string movedPath =
                asset::AssetDatabase::normalizePath(newPath) + entry.path.substr(oldLength);
            if (!db.updatePath(entry.guid, movedPath))
                continue;

            events::assetdb::AssetPathChangedNotification notification;
            notification.guid = entry.guid;
            notification.oldPath = entry.path;
            notification.newPath = movedPath;
            events::EventDispatcher::instance().publish(notification);
        }
        db.forgetExtraPathsAt(oldPath);
    }

    void AssetDatabaseServiceImpl::onFileDeleted(const std::string& path)
    {
        // The .vfmeta is handled alongside the asset by FileOperationsServiceImpl
        auto& db = asset::AssetDatabase::instance();
        for (const asset::AssetDatabaseEntry& entry : db.getAssetsAt(path))
            db.unregisterAsset(entry.guid);
        db.forgetExtraPathsAt(path);
    }

    void AssetDatabaseServiceImpl::onFileAdded(const std::string& path)
    {
        // Creates no .vfmeta: the undo of a copy would not know the file and leave it behind.
        std::vector<std::pair<asset::AssetGUID, std::string>> added;
        for (const fs::path& metaPath : metaPathsAt(path))
        {
            std::error_code ec;
            const std::string assetPath = fs::path(metaPath).replace_extension().string();
            if (!fs::exists(metaPath, ec) || !fs::is_regular_file(assetPath, ec))
                continue;
            const auto metadata = asset::AssetMetadataSerializer::load(metaPath);
            if (!metadata)
                continue;

            if (!asset::registerFromMeta(metadata->guid, assetPath, metadata->type, metadata->importSourcePath,
                                         metadata->pluginTypeId))
                continue;
            added.emplace_back(metadata->guid, assetPath);

            events::assetdb::AssetRegisteredNotification notification;
            notification.guid = metadata->guid;
            notification.path = assetPath;
            notification.type = metadata->type;
            events::EventDispatcher::instance().publish(notification);
        }

        reportSharedGuids();

        // After all of them are known: the assets of a folder refer to each other.
        const std::string projRoot = getProjectRoot();
        if (projRoot.empty())
            return;
        for (const auto& [guid, assetPath] : added)
            asset::DependencyScanner::scanAsset(guid, assetPath, projRoot);
    }

    void AssetDatabaseServiceImpl::onImportCompleted(const std::string& outputPath,
                                                      resource::AssetType type,
                                                      const std::string& sourcePath)
    {
        auto& db = asset::AssetDatabase::instance();

        // Already registered. An import names its output after the source: for ROCK.tga it reports ROCK.vfImage, but an
        // existing rock.vfImage keeps its name.
        if (db.getOwnGUID(outputPath).has_value())
        {
            return;
        }

        // The import lib may have already created the .vfmeta sidecar with
        // importSource and importTimestamp. Load it to reuse the same GUID.
        auto metaPath = asset::AssetMetadataSerializer::getMetaPath(outputPath);
        auto existingMeta = asset::AssetMetadataSerializer::load(metaPath);
        if (!existingMeta && !asset::AssetMetadataSerializer::mayCreate(metaPath))
        {
            return;
        }

        asset::AssetGUID guid;
        if (existingMeta.has_value())
        {
            guid = existingMeta->guid;
            if (!asset::registerFromMeta(guid, outputPath, type, sourcePath, existingMeta->pluginTypeId))
                return;
        }
        else
        {
            guid = db.registerAsset(outputPath, type, sourcePath);

            // Create .vfmeta sidecar (fallback if import lib didn't create one)
            asset::AssetMetadata metadata;
            metadata.guid = guid;
            metadata.type = type;
            metadata.importSourcePath = sourcePath;
            asset::stampImportTimestamp(metadata);
            saveNewMeta(metadata, metaPath);
        }

        events::assetdb::AssetRegisteredNotification notification;
        notification.guid = guid;
        notification.path = outputPath;
        notification.type = type;
        events::EventDispatcher::instance().publish(notification);
    }

    void AssetDatabaseServiceImpl::onAssetSaved(const std::string& filePath)
    {
        auto& db = asset::AssetDatabase::instance();
        auto guidOpt = db.getOwnGUID(filePath);

        if (!guidOpt)
        {
            // New asset created in editor (material, animator, VFX, etc.) — register it
            resource::AssetType type = asset::AssetDatabaseMigrator::detectAssetTypeFromPath(filePath);
            if (type != resource::AssetType::COUNT)
            {
                // Check if .vfmeta already exists to preserve GUID and importSource/importTimestamp
                auto metaPath = asset::AssetMetadataSerializer::getMetaPath(filePath);
                auto existingMeta = asset::AssetMetadataSerializer::load(metaPath);
                if (!existingMeta && !asset::AssetMetadataSerializer::mayCreate(metaPath))
                    return;

                asset::AssetGUID guid;
                if (existingMeta.has_value())
                {
                    guid = existingMeta->guid;
                    const resource::AssetType effectiveType =
                        existingMeta->type != resource::AssetType::COUNT ? existingMeta->type : type;
                    std::string pluginTypeId = existingMeta->pluginTypeId;
                    const std::string detectedPluginTypeId = pluginTypeIdForAsset(filePath, effectiveType);
                    if (pluginTypeId.empty())
                        pluginTypeId = detectedPluginTypeId;

                    if (!asset::registerFromMeta(guid, filePath, effectiveType, existingMeta->importSourcePath,
                                                 pluginTypeId))
                        return;

                    if (existingMeta->type == resource::AssetType::COUNT ||
                        existingMeta->pluginTypeId != pluginTypeId)
                    {
                        existingMeta->type = effectiveType;
                        existingMeta->pluginTypeId = pluginTypeId;
                        existingMeta->formatVersion = asset::AssetMetadata::kCurrentFormatVersion;
                        asset::AssetMetadataSerializer::save(*existingMeta, metaPath);
                    }
                }
                else
                {
                    const std::string pluginTypeId = pluginTypeIdForAsset(filePath, type);
                    guid = db.registerAsset(filePath, type, "", pluginTypeId);

                    asset::AssetMetadata metadata;
                    metadata.guid = guid;
                    metadata.type = type;
                    metadata.pluginTypeId = pluginTypeId;
                    asset::stampImportTimestamp(metadata);
                    saveNewMeta(metadata, metaPath);
                }

                guidOpt = guid;

                events::assetdb::AssetRegisteredNotification notification;
                notification.guid = guid;
                notification.path = filePath;
                notification.type = type;
                events::EventDispatcher::instance().publish(notification);
            }
        }

        if (!guidOpt) return;

        {
            auto metaPath = asset::AssetMetadataSerializer::getMetaPath(filePath);
            auto existingMeta = asset::AssetMetadataSerializer::load(metaPath);
            if (existingMeta.has_value())
            {
                const resource::AssetType detectedType =
                    asset::AssetDatabaseMigrator::detectAssetTypeFromPath(filePath);
                const resource::AssetType effectiveType =
                    existingMeta->type != resource::AssetType::COUNT ? existingMeta->type : detectedType;
                if (effectiveType == resource::AssetType::PluginAsset && existingMeta->pluginTypeId.empty())
                {
                    const std::string pluginTypeId = pluginTypeIdForAsset(filePath, effectiveType);
                    if (!pluginTypeId.empty())
                    {
                        existingMeta->type = effectiveType;
                        existingMeta->pluginTypeId = pluginTypeId;
                        existingMeta->formatVersion = asset::AssetMetadata::kCurrentFormatVersion;
                        asset::AssetMetadataSerializer::save(*existingMeta, metaPath);
                        asset::registerFromMeta(existingMeta->guid, filePath, effectiveType,
                                                existingMeta->importSourcePath, pluginTypeId);
                    }
                }
            }
            else
            {
                auto entry = db.getEntry(*guidOpt);
                if (entry.has_value() &&
                    entry->type == resource::AssetType::PluginAsset &&
                    entry->pluginTypeId.empty())
                {
                    const std::string pluginTypeId = pluginTypeIdForAsset(filePath, entry->type);
                    if (!pluginTypeId.empty())
                        asset::registerFromMeta(entry->guid, filePath, entry->type, entry->importSource, pluginTypeId);
                }
            }
        }

        // Re-scan dependencies for this asset
        std::string projRoot = getProjectRoot();
        if (!projRoot.empty())
        {
            asset::DependencyScanner::scanAsset(*guidOpt, filePath, projRoot);
        }
    }

    bool AssetDatabaseServiceImpl::finalizeDatabaseRebuild(const std::string& projRoot)
    {
        auto& db = asset::AssetDatabase::instance();

        // Re-scan all dependencies
        asset::DependencyScanner::scanAll(projRoot);

        // Save the index
        const bool saved = saveIndex(projRoot);

        events::assetdb::AssetDatabaseRebuiltNotification notification;
        notification.assetCount = static_cast<uint32_t>(db.getAssetCount());
        events::EventDispatcher::instance().publish(notification);

        return saved;
    }

    bool AssetDatabaseServiceImpl::rebuildDatabase()
    {
        std::string projRoot = getProjectRoot();
        if (projRoot.empty()) return false;

        // What the database knows now is newer than the index on disk, unless it never saw all of the project.
        const auto& db = asset::AssetDatabase::instance();
        const auto index = db.scanWasComplete() ? db.getAllAssets() : asset::AssetDatabase::readIndex(projRoot);
        if (!rebuildFromDisk(projRoot, index)) return false;

        finalizeDatabaseRebuild(projRoot);
        saveMissingMetadata();
        return true;
    }

    bool AssetDatabaseServiceImpl::rebuildFromDisk(const std::string& projectRoot,
                                                   const std::vector<asset::AssetDatabaseEntry>& index)
    {
        asset::MetaFileProblems problems;
        const bool complete = asset::AssetDatabase::instance().rebuildFromMetaFiles(projectRoot, &problems);
        if (!complete)
        {
            vfLogError("Only a part of the project could be scanned, so references to assets may be broken. The scan "
                       "stopped at {}. Correct that, for example by making the path shorter, and open the project "
                       "again. assetdb.json is not changed until then.", problems.failure);
        }

        // Also after a scan that stopped: an asset without a .vfmeta would get a new GUID as soon as something names it.
        reportRecovery(asset::recoverAssets(projectRoot, index, problems,
                                            complete ? asset::MetaWrite::Allowed : asset::MetaWrite::No));
        reportOrphanedMeta(problems.orphaned, projectRoot);
        settleSharedGuids(std::move(problems.displaced), index);
        return complete;
    }

    bool AssetDatabaseServiceImpl::saveIndex(const std::string& projectRoot) const
    {
        const auto& db = asset::AssetDatabase::instance();
        return db.scanWasComplete() && db.saveIndex(projectRoot);
    }

    ::events::assetdb::RegenerateMetadataResult AssetDatabaseServiceImpl::regenerateMissingMetadata()
    {
        ::events::assetdb::RegenerateMetadataResult result;
        const std::string projRoot = getProjectRoot();
        if (projRoot.empty())
        {
            result.failures.push_back("No project is loaded");
            vfLogError("RegenerateMissingMetadata: no project root available");
            return result;
        }

        saveMissingMetadata();
        // Else an asset that lost its .vfmeta would get a new ID, although assetdb.json may know the old one.
        if (!asset::AssetDatabase::instance().scanWasComplete() && !rebuildDatabase())
        {
            result.failures.push_back("Only a part of the project could be scanned. The log says where it stopped.");
            return result;
        }

        const auto migrationResult = asset::AssetDatabaseMigrator::migrateProject(projRoot);
        result.assetsScanned = migrationResult.assetsScanned;
        result.metaFilesCreated = migrationResult.metaFilesCreated;
        result.metaFilesRepaired = migrationResult.metaFilesRepaired;
        result.assetsRegistered = migrationResult.assetsRegistered;
        result.failures = migrationResult.errors;

        for (const auto& failure : result.failures)
        {
            vfLogError("RegenerateMissingMetadata: {}", failure);
        }

        // Nothing was regenerated: the database state is unchanged, so skip the full-project
        // dependency rescan + index save + rebuilt notification (all of which run on the UI thread).
        if (result.metaFilesCreated == 0 && result.metaFilesRepaired == 0 && result.assetsRegistered == 0)
        {
            vfLogInfo("RegenerateMissingMetadata: scanned {}, nothing to regenerate", result.assetsScanned);
            return result;
        }

        if (!finalizeDatabaseRebuild(projRoot))
        {
            result.failures.push_back("Failed to save asset database index");
            vfLogError("RegenerateMissingMetadata: failed to save asset database index");
        }

        vfLogInfo("RegenerateMissingMetadata: scanned {}, created {}, repaired {}, registered {}, failures {}",
                  result.assetsScanned, result.metaFilesCreated, result.metaFilesRepaired, result.assetsRegistered,
                  result.failures.size());
        return result;
    }

    std::string AssetDatabaseServiceImpl::getProjectRoot() const
    {
        auto pathOpt = events::EventDispatcher::instance().query(events::project::GetProjectPathQuery{});
        if (pathOpt.has_value() && !pathOpt.value().empty())
        {
            return fs::path(pathOpt.value()).parent_path().string();
        }
        return {};
    }
}
