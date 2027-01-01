#include "FileOperationsServiceImpl.hpp"
#include "AssetSidecars.hpp"
#include "../../data/UndoTypes.hpp"
#include "asset/AssetReferenceScanner.hpp"
#include "asset/AssetGUID.hpp"
#include "asset/AssetDatabase.hpp"
#include "asset/AssetDatabaseMigrator.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include "asset/DependencyScanner.hpp"
#include "launch/ProjectPathRules.hpp"
#include "resource/ConvexDecompositionSidecar.hpp"
#include "resource/PathKey.hpp"
#include "resource/ResourceManager.hpp"
#include "terrain/TerrainLayerSidecar.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/project/FileOperationsEvents.hpp"
#include "../../events/project/ProjectEvents.hpp"
#include "../../events/project/ResourceEvents.hpp"
#include <algorithm>
#include <chrono>
#include <iomanip>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    // Re-scan dependencies of files whose contents were rewritten by a
    // reference update, so the GUID graph and .vfmeta sidecars stay in
    // sync. Must run AFTER the AssetDatabase path entry is up to date
    // (i.e. after FileMovedNotification), otherwise path-based references
    // fail to resolve and valid edges get dropped.
    void rescanDependencies(const std::vector<std::string>& files, const std::string& projectRoot)
    {
        auto& db = asset::AssetDatabase::instance();
        for (const auto& file : files)
        {
            if (auto guid = db.getGUID(file))
            {
                asset::DependencyScanner::scanAsset(*guid, file, projectRoot);
            }
        }
    }

    bool isAssetSidecar(const fs::path& path)
    {
        const auto sidecars = services::assetSidecars(fs::path(path).replace_extension());
        return std::ranges::find(sidecars, path) != sidecars.end();
    }

    // Takes a sidecar to the trash or back. Its asset has already gone there, so a failure is only reported.
    bool renameSidecar(const fs::path& from, const fs::path& to)
    {
        std::error_code ec;
        fs::rename(from, to, ec);
        if (ec)
            vfLogWarning("Could not move the sidecar {} to {}: {}", from.string(), to.string(), ec.message());
        return !ec;
    }

    // VK-1648. An asset's sidecars have to travel with it on EVERY path that moves it -- the
    // original move, its redo, and its undo. Splitting them is silent and expensive: a terrain
    // whose header still has HAS_EDIT_LAYER_SIDECAR set but no `.vfterrainlayers` beside it opens
    // flattened with layer editing disabled, and the artist's whole reserved-layer stack (every
    // road corridor) is unrecoverable. Undo used to move only the main file, so Ctrl+Z after a
    // move was itself the data loss.
    //
    // Best-effort per sidecar: the asset itself has already moved by the time this runs, and
    // failing the whole operation over a sidecar would leave a worse mess than warning about it.
    void moveAssetSidecars(const fs::path& from, const fs::path& to)
    {
        const auto sidecarsFrom = services::assetSidecars(from);
        const auto sidecarsTo = services::assetSidecars(to);

        for (size_t i = 0; i < sidecarsFrom.size(); ++i)
        {
            const fs::path& sidecarFrom = sidecarsFrom[i];
            const fs::path& sidecarTo = sidecarsTo[i];
            std::error_code ec;
            if (!fs::exists(sidecarFrom, ec) || ec)
                continue;

            fs::rename(sidecarFrom, sidecarTo, ec);
            if (ec)
                vfLogWarning("Moved {} but its sidecar {} did not follow: {}. The asset and its "
                             "sidecar are now split; move it by hand.",
                             from.string(), sidecarFrom.string(), ec.message());
        }
    }

    // A copied edit-layer sidecar still names the original terrain: re-stamps it with the copy's GUID.
    void rebindTerrainLayers(const fs::path& layersPath, const asset::AssetGUID& guid)
    {
        terrain::TerrainLayerSidecarMeta layerMeta;
        if (terrain::peekTerrainLayerSidecar(layersPath, layerMeta) == terrain::TerrainLayerSidecarStatus::Ok &&
            !terrain::rebindTerrainLayerSidecar(layersPath, guid.getValue(), layerMeta.generationId))
        {
            vfLogWarning("Could not re-point the copied edit-layer sidecar {} at the copy's GUID; the copy will "
                         "treat it as an orphan.", layersPath.string());
        }
    }

    // Gives a copied asset sidecars of its own. A copy is a distinct asset, so its .vfmeta gets a new GUID, or copyGuid
    // when a redo makes the same copy again: later commands may refer to it. Returns that GUID, an invalid one when
    // there is no copyGuid and the source has no .vfmeta. `created` gets every file written here, for the undo.
    asset::AssetGUID copyAssetSidecars(const fs::path& source, const fs::path& dest,
                                       const asset::AssetGUID& copyGuid, std::vector<std::string>& created)
    {
        std::error_code ec;
        asset::AssetGUID writtenGuid;
        const auto originalMeta =
            asset::AssetMetadataSerializer::load(asset::AssetMetadataSerializer::getMetaPath(source));
        if (originalMeta || copyGuid.isValid())
        {
            asset::AssetMetadata newMeta = originalMeta.value_or(asset::AssetMetadata{});
            newMeta.guid = copyGuid.isValid() ? copyGuid : asset::AssetGUID::generate();
            if (!originalMeta)
                newMeta.type = asset::AssetDatabaseMigrator::detectAssetTypeFromPath(dest.string());
            writtenGuid = newMeta.guid;
            const auto destMeta = asset::AssetMetadataSerializer::getMetaPath(dest);
            if (asset::AssetMetadataSerializer::save(newMeta, destMeta))
                created.push_back(destMeta.string());
            else
                vfLogWarning("Copied {} but could not write the copy's {}.", source.string(), destMeta.string());
        }

        // VK-1646: duplicate a terrain and its authoring state comes along, otherwise the copy
        // opens with layer editing disabled and the artist quietly loses the stack.
        //
        // The bytes cannot just be copied, though: the copy has a GUID of its own, so a verbatim
        // sidecar would name the original and read as an orphan. Its generation id still holds —
        // fs::copy_file reproduced the terrain byte for byte — so only the identity is re-stamped.
        const auto sourceLayers = terrain::terrainLayerSidecarPath(source);
        if (fs::exists(sourceLayers, ec))
        {
            const auto destLayers = terrain::terrainLayerSidecarPath(dest);
            // Never over a file already there: it may be the only copy of another terrain's layers.
            fs::copy_file(sourceLayers, destLayers, ec);
            if (ec)
            {
                vfLogWarning("Copied {} but its edit-layer sidecar did not: {}. The copy will open "
                             "with layer editing disabled.", source.string(), ec.message());
            }
            else
            {
                created.push_back(destLayers.string());
                rebindTerrainLayers(destLayers, writtenGuid);
            }
        }

        // A mesh's convex hulls name no asset, so their bytes are copied as they are. A file already there belongs to
        // a mesh that is gone, and hulls can be generated again, so it is replaced.
        const auto sourceCollider = resource::ConvexDecompositionSidecar::sidecarPathForMesh(source.string());
        if (fs::exists(sourceCollider, ec))
        {
            const auto destCollider = resource::ConvexDecompositionSidecar::sidecarPathForMesh(dest.string());
            fs::copy_file(sourceCollider, destCollider, fs::copy_options::overwrite_existing, ec);
            if (ec)
                vfLogWarning("Copied {} but its convex collider did not follow: {}.", source.string(), ec.message());
            else
                created.push_back(destCollider.string());
        }

        return writtenGuid;
    }

    struct FolderFiles
    {
        std::vector<fs::path> metaPaths;
        std::vector<fs::path> others;
    };

    FolderFiles filesInCopy(const fs::path& folder)
    {
        FolderFiles files;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code entryError;
            if (it->path().extension() == ".vfmeta")
                files.metaPaths.push_back(it->path());
            else if (it->is_regular_file(entryError))
                files.others.push_back(it->path());
        }
        if (ec)
            vfLogWarning("Could not list all of the copied folder {}: {}", folder.string(), ec.message());
        return files;
    }

    // The key of CopyFileUndoCommand::folderGuids.
    std::string keyInFolder(const fs::path& folder, const fs::path& metaPath)
    {
        const auto inside = launch::lexicallyRelativeInside(folder, metaPath);
        return resource::foldedPathKey((inside ? *inside : metaPath).string());
    }

    // A copied folder holds the .vfmeta files of its originals byte for byte, and two assets with one GUID make every
    // reference to it ambiguous. Each copy gets a GUID of its own, the one in `guids` on a redo.
    void renewFolderGuids(const fs::path& folder, std::map<std::string, uint64_t>& guids)
    {
        // Collected first: saving replaces files in the folder being listed.
        const FolderFiles files = filesInCopy(folder);
        std::set<std::string> withMeta;
        for (const fs::path& metaPath : files.metaPaths)
        {
            const std::string key = keyInFolder(folder, metaPath);
            withMeta.insert(key);
            auto meta = asset::AssetMetadataSerializer::load(metaPath);
            if (!meta)
                continue;

            uint64_t& guid = guids[key];
            if (guid == 0)
                guid = asset::AssetGUID::generate().getValue();
            meta->guid = asset::AssetGUID::fromValue(guid);

            const fs::path file = fs::path(metaPath).replace_extension();
            if (asset::AssetMetadataSerializer::save(*meta, metaPath))
                rebindTerrainLayers(terrain::terrainLayerSidecarPath(file), meta->guid);
            else
                vfLogWarning("The copy's {} still has the GUID of its original.", metaPath.string());
        }

        // VK-1976: an original without a .vfmeta. Its copy got a GUID later, and this is a redo.
        for (const fs::path& file : files.others)
        {
            const fs::path metaPath = asset::AssetMetadataSerializer::getMetaPath(file);
            const std::string key = keyInFolder(folder, metaPath);
            const auto remembered = guids.find(key);
            if (remembered == guids.end() || withMeta.contains(key))
                continue;

            asset::AssetMetadata meta;
            meta.guid = asset::AssetGUID::fromValue(remembered->second);
            meta.type = asset::AssetDatabaseMigrator::detectAssetTypeFromPath(file.string());
            if (!asset::AssetMetadataSerializer::save(meta, metaPath))
                vfLogWarning("The copy {} does not have its GUID back.", file.string());
        }
    }

    // Before the undo of a copy removes the folder: what was saved since may refer to an asset in it.
    void rememberFolderGuids(const fs::path& folder, std::map<std::string, uint64_t>& guids)
    {
        std::error_code ec;
        for (const asset::AssetDatabaseEntry& entry : asset::AssetDatabase::instance().getAssetsAt(folder.string()))
        {
            const fs::path metaPath = asset::AssetMetadataSerializer::getMetaPath(entry.path);
            if (!fs::exists(metaPath, ec))
                guids[keyInFolder(folder, metaPath)] = entry.guid.getValue();
        }
        for (const fs::path& metaPath : filesInCopy(folder).metaPaths)
        {
            if (const auto meta = asset::AssetMetadataSerializer::load(metaPath))
                guids[keyInFolder(folder, metaPath)] = meta->guid.getValue();
        }
    }

    services::SidecarArrival arrivalOfMoved(const fs::path& asset)
    {
        std::error_code ec;
        return fs::exists(terrain::terrainLayerSidecarPath(asset), ec) ? services::SidecarArrival::MovedWithLayers
                                                                      : services::SidecarArrival::Moved;
    }

    // Undo and redo must not replace what was made at the path since. Throws; UndoRedoServiceImpl logs it and keeps the
    // entry, so it works once there is room.
    void requireFreePath(const fs::path& target, const fs::path& sourceMeta, services::SidecarArrival arrival)
    {
        std::error_code ec;
        if (fs::exists(target, ec))
            throw std::runtime_error("'" + target.string() + "' exists already. Move or rename it, then try again.");
        if (const auto leftover = services::leftoverSidecar(sourceMeta, target, arrival))
            throw std::runtime_error(services::leftoverSidecarError(*leftover));
    }

    // False when `dest` can be taken; else `result` says why not.
    bool refuseLeftover(const fs::path& source, const fs::path& dest, services::SidecarArrival arrival,
                        services::FileOperationResult& result)
    {
        const auto leftover =
            services::leftoverSidecar(asset::AssetMetadataSerializer::getMetaPath(source), dest, arrival);
        if (!leftover)
            return false;

        result.success = false;
        result.errorMessage = services::leftoverSidecarError(*leftover);
        result.conflicts.push_back(leftover->string());
        return true;
    }

    // What else refers to the asset, or to an asset in the folder, that is about to go.
    std::vector<std::string> outsideDependents(const std::string& path)
    {
        const auto& db = asset::AssetDatabase::instance();
        const auto assets = db.getAssetsAt(path);
        std::set<asset::AssetGUID> inside;
        for (const asset::AssetDatabaseEntry& entry : assets)
            inside.insert(entry.guid);

        std::set<std::string> dependents;
        for (const asset::AssetGUID& guid : inside)
        {
            for (const asset::AssetGUID& dependent : db.getDependents(guid))
            {
                const auto dependentPath = inside.contains(dependent) ? std::nullopt : db.getPath(dependent);
                if (dependentPath)
                    dependents.insert(*dependentPath);
            }
        }
        return {dependents.begin(), dependents.end()};
    }

    void publishFileAdded(const fs::path& path)
    {
        events::fileops::FileAddedNotification notification;
        notification.path = path.string();
        events::EventDispatcher::instance().publish(notification);
    }
}

namespace services
{
    FileOperationsServiceImpl::FileOperationsServiceImpl(std::shared_ptr<IUndoRedoService> undoRedoService,
                                                         fs::path trashFolder)
        : undoRedoService(std::move(undoRedoService))
        , trashFolder(std::move(trashFolder))
    {
    }

    std::string FileOperationsServiceImpl::getProjectRoot() const
    {
        auto pathOpt = events::EventDispatcher::instance().query(events::project::GetProjectPathQuery{});
        if (pathOpt.has_value() && !pathOpt.value().empty())
        {
            return fs::path(pathOpt.value()).parent_path().string();
        }
        return {};
    }

    void FileOperationsServiceImpl::registerEventHandlers()
    {
        auto& dispatcher = events::EventDispatcher::instance();

        dispatcher.registerCommandHandler<events::fileops::MoveFileCommand>(
            [this](const events::fileops::MoveFileCommand& cmd)
            {
                return moveFile(cmd.sourcePath, cmd.destPath);
            });

        dispatcher.registerCommandHandler<events::fileops::CopyFileCommand>(
            [this](const events::fileops::CopyFileCommand& cmd)
            {
                return copyFile(cmd.sourcePath, cmd.destPath);
            });

        dispatcher.registerCommandHandler<events::fileops::DeleteFileCommand>(
            [this](const events::fileops::DeleteFileCommand& cmd)
            {
                return deleteFile(cmd.path);
            });
    }

    bool FileOperationsServiceImpl::ensureTrashFolder()
    {
        if (trashFolder.empty())
        {
            trashFolder = fs::temp_directory_path() / "VertexForge_Trash";
        }

        std::error_code ec;
        if (!fs::exists(trashFolder, ec))
        {
            fs::create_directories(trashFolder, ec);
            if (ec)
            {
                vfLogError("Failed to create trash folder: {}", ec.message());
                return false;
            }
        }
        return true;
    }

    std::string FileOperationsServiceImpl::generateTrashPath(const std::string& originalPath)
    {
        auto now = std::chrono::system_clock::now();
        auto time = std::chrono::system_clock::to_time_t(now);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()) % 1000;

        std::tm timeInfo{};
        localtime_s(&timeInfo, &time);

        std::stringstream ss;
        ss << std::put_time(&timeInfo, "%Y%m%d_%H%M%S")
            << "_" << std::setfill('0') << std::setw(3) << ms.count();

        fs::path original(originalPath);
        std::string filename = original.filename().string();
        std::string basePath = (trashFolder / (ss.str() + "_" + filename)).string();

        if (!fs::exists(basePath))
        {
            return basePath;
        }

        for (int counter = 1; counter < 1000; ++counter)
        {
            std::string uniquePath = (trashFolder / (ss.str() + "_" + std::to_string(counter) + "_" + filename)).
                string();
            if (!fs::exists(uniquePath))
            {
                return uniquePath;
            }
        }

        return (trashFolder / (ss.str() + "_" + std::to_string(std::rand()) + "_" + filename)).string();
    }

    bool FileOperationsServiceImpl::isSubPath(const fs::path& path, const fs::path& base) const
    {
        auto relativePath = fs::relative(path, base);
        if (relativePath.empty())
        {
            return false;
        }

        auto firstComponent = *relativePath.begin();

        return firstComponent != ".." && firstComponent != ".";
    }

    FileOperationResult FileOperationsServiceImpl::moveFile(const std::string& sourcePath, const std::string& destPath)
    {
        FileOperationResult result;

        fs::path source(sourcePath);
        fs::path dest(destPath);

        if (!fs::exists(source))
        {
            result.success = false;
            result.errorMessage = "Source file does not exist: " + sourcePath;
            return result;
        }

        // The target is the source itself then: no folder to move into, and no file or sidecar of another asset.
        const bool caseOnly = launch::renamesCaseOnly(source, dest);

        if (!caseOnly && fs::is_directory(dest))
        {
            dest = dest / source.filename();
        }

        if (!caseOnly && fs::exists(dest))
        {
            result.success = false;
            result.errorMessage = "Destination already exists: " + dest.string();
            result.conflicts.push_back(dest.string());
            return result;
        }

        if (!caseOnly && fs::is_directory(source) && isSubPath(dest, source))
        {
            result.success = false;
            result.errorMessage = "Cannot move a folder into itself";
            return result;
        }

        if (!caseOnly && refuseLeftover(source, dest, arrivalOfMoved(source), result))
            return result;

        std::string projRoot = getProjectRoot();

        std::error_code ec;
        fs::rename(source, dest, ec);

        if (ec)
        {
            result.success = false;
            result.errorMessage = "Failed to move file: " + ec.message();
            return result;
        }

        // The `.vfmeta` and (VK-1646) the terrain's `.vfterrainlayers` follow the asset. Nothing
        // inside either needs rewriting — the GUID and the generation id both still describe the
        // same asset and the same bytes; only the name they hang off changed.
        moveAssetSidecars(source, dest);

        if (!projRoot.empty())
        {
            auto updateResult = asset::AssetReferenceScanner::updateReferences(sourcePath, dest.string(), projRoot);
            result.updatedReferences = updateResult.updatedFiles;
        }

        // With GUID-keyed caches, file renames don't invalidate cache entries

        if (undoRedoService)
        {
            try
            {
                undoRedoService->pushCommand(std::make_unique<MoveFileUndoCommand>(
                    sourcePath, dest.string(), result.updatedReferences, projRoot));
            }
            catch (const std::exception& e)
            {
                vfLogWarning("Move succeeded but undo registration failed: {}. Undo may not be available.", e.what());
            }
        }

        try
        {
            events::fileops::FileMovedNotification notification;
            notification.oldPath = sourcePath;
            notification.newPath = dest.string();
            notification.updatedReferences = result.updatedReferences;
            events::EventDispatcher::instance().publish(notification);
        }
        catch (const std::exception& e)
        {
            vfLogWarning("Failed to publish file moved notification: {}", e.what());
        }

        // After the notification the AssetDatabase maps the new path, so the
        // rewritten referencing files re-scan to the same GUIDs
        if (!projRoot.empty() && !result.updatedReferences.empty())
        {
            rescanDependencies(result.updatedReferences, projRoot);
        }

        result.success = true;
        vfLogInfo("Moved {} to {}", sourcePath, dest.string());
        return result;
    }

    FileOperationResult FileOperationsServiceImpl::copyFile(const std::string& sourcePath, const std::string& destPath)
    {
        FileOperationResult result;

        fs::path source(sourcePath);
        fs::path dest(destPath);

        if (!fs::exists(source))
        {
            result.success = false;
            result.errorMessage = "Source file does not exist: " + sourcePath;
            return result;
        }

        if (fs::is_directory(dest))
        {
            dest = dest / source.filename();
        }

        if (fs::exists(dest))
        {
            result.success = false;
            result.errorMessage = "Destination already exists: " + dest.string();
            result.conflicts.push_back(dest.string());
            return result;
        }

        if (refuseLeftover(source, dest, SidecarArrival::Copied, result))
            return result;

        std::error_code ec;
        if (fs::is_directory(source))
        {
            fs::copy(source, dest, fs::copy_options::recursive, ec);
        }
        else
        {
            fs::copy_file(source, dest, ec);
        }

        if (ec)
        {
            result.success = false;
            result.errorMessage = "Failed to copy file: " + ec.message();
            return result;
        }

        std::vector<std::string> createdSidecars;
        const asset::AssetGUID copyGuid = copyAssetSidecars(source, dest, {}, createdSidecars);

        std::map<std::string, uint64_t> folderGuids;
        if (fs::is_directory(dest, ec))
            renewFolderGuids(dest, folderGuids);

        if (undoRedoService)
        {
            try
            {
                auto undoCmd = std::make_unique<CopyFileUndoCommand>(sourcePath, dest.string());
                undoCmd->copyGuid = copyGuid.getValue();
                undoCmd->createdSidecars = std::move(createdSidecars);
                undoCmd->folderGuids = std::move(folderGuids);
                undoRedoService->pushCommand(std::move(undoCmd));
            }
            catch (const std::exception& e)
            {
                vfLogWarning("Copy succeeded but undo registration failed: {}. Undo may not be available.", e.what());
            }
        }

        try
        {
            publishFileAdded(dest);
        }
        catch (const std::exception& e)
        {
            vfLogWarning("Failed to publish file added notification: {}", e.what());
        }

        result.success = true;
        vfLogInfo("Copied {} to {}", sourcePath, dest.string());
        return result;
    }

    FileOperationResult FileOperationsServiceImpl::deleteFile(const std::string& path)
    {
        FileOperationResult result;

        fs::path filePath(path);

        if (!fs::exists(filePath))
        {
            // Its asset, deleted just before it in the same selection, took it to the trash.
            if (isAssetSidecar(filePath) && !fs::exists(fs::path(filePath).replace_extension()))
            {
                result.success = true;
                return result;
            }

            result.success = false;
            result.errorMessage = "File does not exist: " + path;
            return result;
        }

        if (!ensureTrashFolder())
        {
            result.success = false;
            result.errorMessage = "Failed to create trash folder for undo";
            return result;
        }

        // Capture referencing assets before the database entry disappears,
        // so undo can restore their dependency-graph edges
        std::string projRoot = getProjectRoot();
        std::vector<std::string> dependentPaths = outsideDependents(path);
        std::vector<asset::AssetDatabaseEntry> ownedAssets = asset::AssetDatabase::instance().getAssetsAt(path);

        std::string trashPath = generateTrashPath(path);

        std::error_code ec;
        fs::rename(filePath, trashPath, ec);

        if (ec)
        {
            if (fs::is_directory(filePath))
            {
                fs::copy(filePath, trashPath, fs::copy_options::recursive, ec);
            }
            else
            {
                fs::copy_file(filePath, trashPath, ec);
            }

            if (!ec)
            {
                fs::remove_all(filePath, ec);
            }
        }

        if (ec)
        {
            result.success = false;
            result.errorMessage = "Failed to delete file: " + ec.message();
            return result;
        }

        // Also move .vfmeta to trash, remembering where so undo can restore
        // the asset's GUID
        std::string metaOriginalPath;
        std::string metaBackupPath;
        auto metaPath = asset::AssetMetadataSerializer::getMetaPath(filePath);
        if (fs::exists(metaPath, ec))
        {
            // Kept also when it cannot go: the undo must know that a .vfmeta still there is the asset's own.
            metaOriginalPath = metaPath.string();
            metaBackupPath = generateTrashPath(metaOriginalPath);
            renameSidecar(metaOriginalPath, metaBackupPath);
        }

        // VK-1646: the terrain's edit-layer sidecar goes to the trash alongside it, so undo can
        // bring back the layer stack and not just the flattened heights.
        std::string layersOriginalPath;
        std::string layersBackupPath;
        auto layersPath = terrain::terrainLayerSidecarPath(filePath);
        if (fs::exists(layersPath, ec))
        {
            std::string layersTrashPath = generateTrashPath(layersPath.string());
            if (renameSidecar(layersPath, layersTrashPath))
            {
                layersOriginalPath = layersPath.string();
                layersBackupPath = layersTrashPath;
            }
        }

        // The convex hulls of a mesh go with it, or the next mesh of that name would find them.
        std::string colliderOriginalPath;
        std::string colliderBackupPath;
        const auto colliderPath = resource::ConvexDecompositionSidecar::sidecarPathForMesh(path);
        if (fs::exists(colliderPath, ec))
        {
            std::string colliderTrashPath = generateTrashPath(colliderPath.string());
            if (renameSidecar(colliderPath, colliderTrashPath))
            {
                colliderOriginalPath = colliderPath.string();
                colliderBackupPath = colliderTrashPath;
            }
        }
        ec.clear();

        // Remove stale ResourceManager cache entries
        // With GUID-keyed caches, deletions don't need cache cleanup

        if (undoRedoService)
        {
            try
            {
                auto undoCmd = std::make_unique<DeleteFileUndoCommand>(path, trashPath);
                undoCmd->metaOriginalPath = metaOriginalPath;
                undoCmd->metaBackupPath = metaBackupPath;
                undoCmd->layersOriginalPath = layersOriginalPath;
                undoCmd->layersBackupPath = layersBackupPath;
                undoCmd->colliderOriginalPath = colliderOriginalPath;
                undoCmd->colliderBackupPath = colliderBackupPath;
                undoCmd->dependentPaths = std::move(dependentPaths);
                undoCmd->ownedAssets = std::move(ownedAssets);
                undoCmd->projectRoot = projRoot;
                undoRedoService->pushCommand(std::move(undoCmd));
            }
            catch (const std::exception& e)
            {
                vfLogWarning("Delete succeeded but undo registration failed: {}. Undo may not be available.", e.what());
            }
        }

        try
        {
            events::fileops::FileDeletedNotification notification;
            notification.path = path;
            events::EventDispatcher::instance().publish(notification);
        }
        catch (const std::exception& e)
        {
            vfLogWarning("Failed to publish file deleted notification: {}", e.what());
        }

        result.success = true;
        vfLogInfo("Deleted {} (backed up to {})", path, trashPath);
        return result;
    }

    // ============================================
    // Undo Command Implementations
    // ============================================

    void MoveFileUndoCommand::execute()
    {
        if (!launch::renamesCaseOnly(sourcePath, destPath))
            requireFreePath(destPath, asset::AssetMetadataSerializer::getMetaPath(sourcePath),
                            arrivalOfMoved(sourcePath));

        std::error_code ec;
        fs::rename(sourcePath, destPath, ec);
        if (ec)
        {
            throw std::runtime_error("Failed to redo move: " + ec.message());
        }

        // Same sidecar contract as moveFile() — see moveAssetSidecars().
        moveAssetSidecars(sourcePath, destPath);

        if (!projectRoot.empty())
        {
            updatedReferences =
                asset::AssetReferenceScanner::updateReferences(sourcePath, destPath, projectRoot).updatedFiles;
        }

        // With GUID-keyed caches, no migration needed

        // Keep the AssetDatabase path entry in sync on redo (and refresh UI)
        events::fileops::FileMovedNotification notification;
        notification.oldPath = sourcePath;
        notification.newPath = destPath;
        notification.updatedReferences = updatedReferences;
        events::EventDispatcher::instance().publish(notification);

        if (!projectRoot.empty())
        {
            rescanDependencies(updatedReferences, projectRoot);
        }
    }

    void MoveFileUndoCommand::undo()
    {
        std::error_code ec;

        // A sidecar that was moved before its asset: undoing the asset's move has already brought it back.
        if (isAssetSidecar(destPath) && !fs::exists(destPath, ec) && fs::exists(sourcePath, ec))
            return;

        if (!launch::renamesCaseOnly(destPath, sourcePath))
            requireFreePath(sourcePath, asset::AssetMetadataSerializer::getMetaPath(destPath), arrivalOfMoved(destPath));

        fs::rename(destPath, sourcePath, ec);
        if (ec)
        {
            throw std::runtime_error("Failed to undo move: " + ec.message());
        }

        // The sidecars come back too. Without this, Ctrl+Z after moving a .vfTerrain left the
        // layer sidecar at the destination and the terrain opened flattened — see
        // moveAssetSidecars().
        moveAssetSidecars(destPath, sourcePath);

        // Only the references: the files may hold edits that were saved after the move.
        if (!projectRoot.empty())
        {
            updatedReferences =
                asset::AssetReferenceScanner::updateReferences(destPath, sourcePath, projectRoot).updatedFiles;
        }

        // With GUID-keyed caches, no migration needed

        // Notify UI to refresh
        events::fileops::FileMovedNotification notification;
        notification.oldPath = destPath;
        notification.newPath = sourcePath;
        events::EventDispatcher::instance().publish(notification);

        // Database maps the original path again — re-scan the rewritten
        // referencing files so graph and .vfmeta deps stay in sync
        if (!projectRoot.empty())
        {
            rescanDependencies(updatedReferences, projectRoot);
        }
    }

    void CopyFileUndoCommand::execute()
    {
        requireFreePath(destPath, asset::AssetMetadataSerializer::getMetaPath(sourcePath), SidecarArrival::Copied);

        std::error_code ec;
        fs::path source(sourcePath);
        if (fs::is_directory(source))
        {
            fs::copy(sourcePath, destPath, fs::copy_options::recursive, ec);
        }
        else
        {
            fs::copy_file(sourcePath, destPath, ec);
        }
        if (ec)
        {
            throw std::runtime_error("Failed to redo copy: " + ec.message());
        }

        createdSidecars.clear();
        const auto redoneGuid = asset::AssetGUID::fromValue(copyGuid);
        copyGuid = copyAssetSidecars(source, destPath, redoneGuid, createdSidecars).getValue();
        if (fs::is_directory(destPath, ec))
            renewFolderGuids(destPath, folderGuids);

        publishFileAdded(destPath);
    }

    void CopyFileUndoCommand::undo()
    {
        std::error_code ec;
        if (fs::is_directory(destPath, ec))
            rememberFolderGuids(destPath, folderGuids);
        fs::remove_all(destPath, ec);
        if (ec)
        {
            throw std::runtime_error("Failed to undo copy: " + ec.message());
        }

        const auto metaPath = asset::AssetMetadataSerializer::getMetaPath(destPath);
        if (copyGuid == 0)
        {
            // For a redo: what was saved since may refer to the copy.
            if (const auto laterMeta = asset::AssetMetadataSerializer::load(metaPath))
                copyGuid = laterMeta->guid.getValue();
        }

        // Also a .vfmeta that the copy got later, when something referred to it: the copy would have been refused if one
        // had been there before.
        std::vector<std::string> sidecars = createdSidecars;
        sidecars.push_back(metaPath.string());
        for (const std::string& sidecar : sidecars)
        {
            fs::remove(sidecar, ec);
            if (ec)
                vfLogWarning("The copy {} is gone but its sidecar {} is not: {}", destPath, sidecar, ec.message());
        }

        // Notify UI to refresh
        events::fileops::FileDeletedNotification notification;
        notification.path = destPath;
        events::EventDispatcher::instance().publish(notification);
    }

    void DeleteFileUndoCommand::execute()
    {
        std::error_code ec;
        fs::rename(originalPath, backupPath, ec);

        if (ec)
        {
            fs::path original(originalPath);
            if (fs::is_directory(original))
            {
                fs::copy(originalPath, backupPath, fs::copy_options::recursive, ec);
            }
            else
            {
                fs::copy_file(originalPath, backupPath, ec);
            }

            if (!ec)
            {
                fs::remove_all(originalPath, ec);
            }
        }

        if (ec)
        {
            throw std::runtime_error("Failed to redo delete: " + ec.message());
        }

        // With GUID-keyed caches, deletions don't need cache cleanup

        // Re-trash the .vfmeta sidecar as the original delete did
        if (!metaOriginalPath.empty())
        {
            renameSidecar(metaOriginalPath, metaBackupPath);
        }

        // ...and the edit-layer sidecar with it (VK-1646)
        if (!layersOriginalPath.empty())
        {
            renameSidecar(layersOriginalPath, layersBackupPath);
        }

        if (!colliderOriginalPath.empty())
        {
            renameSidecar(colliderOriginalPath, colliderBackupPath);
        }

        // Unregister from the AssetDatabase, as the original delete did
        events::fileops::FileDeletedNotification notification;
        notification.path = originalPath;
        events::EventDispatcher::instance().publish(notification);
    }

    void DeleteFileUndoCommand::undo()
    {
        std::error_code ec;
        const bool metaInTrash = !metaBackupPath.empty() && fs::exists(metaBackupPath, ec);
        const bool layersInTrash = !layersBackupPath.empty() && fs::exists(layersBackupPath, ec);
        requireFreePath(originalPath, metaInTrash ? metaBackupPath : metaOriginalPath,
                        layersInTrash ? SidecarArrival::MovedWithLayers : SidecarArrival::Moved);

        // The .vfmeta before the asset: a worker thread that finds the asset without one writes one with a new GUID.
        if (metaInTrash)
            renameSidecar(metaBackupPath, metaOriginalPath);

        fs::rename(backupPath, originalPath, ec);
        if (ec)
        {
            fs::path backup(backupPath);
            if (fs::is_directory(backup))
            {
                fs::copy(backupPath, originalPath, fs::copy_options::recursive, ec);
            }
            else
            {
                fs::copy_file(backupPath, originalPath, ec);
            }

            if (ec)
            {
                if (metaInTrash)
                    renameSidecar(metaOriginalPath, metaBackupPath);
                throw std::runtime_error("Failed to restore deleted file: " + ec.message());
            }
        }

        // ...and the edit-layer sidecar, so the restored terrain keeps its layer stack (VK-1646)
        if (!layersBackupPath.empty())
        {
            renameSidecar(layersBackupPath, layersOriginalPath);
        }

        if (!colliderBackupPath.empty())
        {
            renameSidecar(colliderBackupPath, colliderOriginalPath);
        }

        // A copy made outside the editor may have got the GUID while its owner was gone, or may get it now from a worker
        // thread that names it. So the owners have their GUIDs before anybody hears of the undo.
        auto& db = asset::AssetDatabase::instance();
        for (const asset::AssetDatabaseEntry& entry : ownedAssets)
        {
            db.registerAssetWithGUID(entry.guid, entry.path, entry.type, entry.importSource, entry.pluginTypeId);
            if (!fs::exists(asset::AssetMetadataSerializer::getMetaPath(entry.path), ec))
                db.noteMetaNotSaved(entry.guid);
        }

        // Re-register the asset (reuses the GUID from the restored .vfmeta)
        // and re-scan its own dependencies
        if (fs::is_directory(originalPath, ec))
        {
            publishFileAdded(originalPath);
        }
        else
        {
            events::resource::AssetSavedNotification savedNotification;
            savedNotification.filePath = originalPath;
            events::EventDispatcher::instance().publish(savedNotification);
        }

        // Referencing assets lost their edges when this GUID was
        // unregistered — re-scan them to restore the graph
        if (!projectRoot.empty())
        {
            rescanDependencies(dependentPaths, projectRoot);
        }

        // Notify UI to refresh
        events::fileops::FileMovedNotification notification;
        notification.oldPath = backupPath;
        notification.newPath = originalPath;
        events::EventDispatcher::instance().publish(notification);
    }
}
