#include "AssetDatabaseMigrator.hpp"
#include "AssetDatabase.hpp"
#include "AssetExtensions.hpp"
#include "AssetMetadataRecovery.hpp"
#include "AssetTypeRegistry.hpp"
#include "AssetMetadataSerializer.hpp"
#include "../launch/EditorStateDirectory.hpp"
#include "../launch/ProjectPathRules.hpp"
#include "../print/Log.hpp"
#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace asset
{
    namespace
    {
        std::string lowerExtension(const fs::path& path)
        {
            std::string ext = path.extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            return ext;
        }

        class ProjectMigration
        {
        public:
            explicit ProjectMigration(fs::path projectRoot)
                : root(std::move(projectRoot))
            {
                for (const AssetDatabaseEntry& entry : db.getAllAssets())
                {
                    if (db.getGUID(entry.path) == entry.guid)
                        known.emplace(launch::comparisonKey(fs::path(entry.path)), entry.guid);
                }
            }

            AssetDatabaseMigrator::MigrationResult result;

            void migrate(const fs::path& assetPath)
            {
                Asset asset;
                asset.path = assetPath.string();
                asset.metaPath = AssetMetadataSerializer::getMetaPath(assetPath);
                asset.type = AssetDatabaseMigrator::detectAssetTypeFromPath(asset.path);
                if (asset.type == resource::AssetType::PluginAsset)
                {
                    // For plugin-registered types, carry the precise typeId so the
                    // asset stays classified in DB/search/export even when the
                    // owning plugin is later absent.
                    AssetTypeRecord rec;
                    if (AssetTypeRegistry::instance().findByExtension(lowerExtension(assetPath), rec))
                        asset.pluginTypeId = rec.typeId;
                }
                if (const auto it = known.find(launch::comparisonKey(assetPath)); it != known.end())
                    asset.knownGuid = it->second;

                const MetaFileContent content = AssetMetadataSerializer::read(asset.metaPath);
                switch (content.state)
                {
                case MetaFileState::Missing:
                    if (save(asset, metadataFor(asset)))
                        ++result.metaFilesCreated;
                    break;
                case MetaFileState::Readable:
                    // The database may know the asset by another GUID, from the time when this file was damaged.
                    if (asset.knownGuid != content.metadata->guid)
                        registerReadable(asset, *content.metadata);
                    break;
                case MetaFileState::NoGuid:
                    addGuid(asset, content);
                    break;
                case MetaFileState::Damaged:
                    repair(asset, content);
                    break;
                case MetaFileState::InUse:
                    result.errors.push_back("'" + asset.metaPath.string() + "' is open in another program. Close it "
                                            "there and try again.");
                    break;
                }
            }

        private:
            struct Asset
            {
                std::string path;
                fs::path metaPath;
                resource::AssetType type = resource::AssetType::COUNT;
                std::string pluginTypeId;
                std::optional<AssetGUID> knownGuid; // as the database has it
            };

            // Registers the asset when the database does not know it.
            AssetMetadata metadataFor(const Asset& asset)
            {
                AssetMetadata metadata;
                if (const auto entry = asset.knownGuid ? db.getEntry(*asset.knownGuid) : std::nullopt)
                {
                    metadata = metadataFromEntry(*entry);
                }
                else
                {
                    metadata.guid = db.guidForNewMeta(asset.path);
                    db.registerAssetWithGUID(metadata.guid, asset.path, asset.type, "", asset.pluginTypeId);
                    ++result.assetsRegistered;
                }
                addType(metadata, asset);
                return metadata;
            }

            static void addType(AssetMetadata& metadata, const Asset& asset)
            {
                if (metadata.type == resource::AssetType::COUNT)
                    metadata.type = asset.type;
                if (metadata.pluginTypeId.empty())
                    metadata.pluginTypeId = asset.pluginTypeId;
            }

            bool save(const Asset& asset, const AssetMetadata& metadata)
            {
                if (AssetMetadataSerializer::save(metadata, asset.metaPath))
                {
                    db.noteMetaSaved(metadata.guid);
                    return true;
                }
                db.noteMetaNotSaved(metadata.guid);
                result.errors.push_back("Failed to write meta file: " + asset.metaPath.string());
                return false;
            }

            void registerWithGuid(const Asset& asset, const AssetMetadata& metadata)
            {
                // Still registered where the asset was before somebody moved it outside the editor.
                if (!db.updatePath(metadata.guid, asset.path))
                    db.registerAssetWithGUID(metadata.guid, asset.path, metadata.type, metadata.importSourcePath,
                                             metadata.pluginTypeId);
                ++result.assetsRegistered;
            }

            void registerReadable(const Asset& asset, AssetMetadata metadata)
            {
                if (const auto other = db.otherAssetWithGUID(metadata.guid, asset.path))
                {
                    result.errors.push_back("'" + asset.path + "' and '" + *other + "' have the same ID. Delete '" +
                                            asset.metaPath.string() + "' to give the first one a new ID.");
                    return;
                }
                if (asset.knownGuid)
                    db.unregisterAsset(*asset.knownGuid);
                addType(metadata, asset);
                registerWithGuid(asset, metadata);
            }

            void addGuid(const Asset& asset, const MetaFileContent& content)
            {
                const AssetMetadata fresh = metadataFor(asset);
                AssetMetadata metadata = content.metadata.value_or(fresh);
                metadata.guid = fresh.guid;
                addType(metadata, asset);
                if (save(asset, metadata))
                    ++result.metaFilesRepaired;
            }

            void repair(const Asset& asset, const MetaFileContent& content)
            {
                const std::string metaName = asset.metaPath.string();
                if (!asset.knownGuid &&
                    (!content.guidInText || db.otherAssetWithGUID(*content.guidInText, asset.path)))
                {
                    result.errors.push_back("'" + metaName + "' is damaged and its ID is not known. Restore the file "
                                            "from version control, or delete it to give the asset a new ID.");
                    return;
                }

                std::string error;
                const fs::path backup = keepDamagedFile(asset, error);
                if (backup.empty())
                {
                    result.errors.push_back("'" + metaName + "' is damaged. It was not repaired, because no copy of "
                                            "it could be made: " + error);
                    return;
                }

                AssetMetadata metadata;
                if (asset.knownGuid)
                {
                    metadata = metadataFor(asset);
                }
                else
                {
                    metadata.guid = *content.guidInText;
                    addType(metadata, asset);
                    registerWithGuid(asset, metadata);
                }
                if (!save(asset, metadata))
                    return;

                ++result.metaFilesRepaired;
                vfLogWarning("Repaired '{}'. The damaged file is now '{}'. If the asset was imported, reimport it to "
                             "get its import settings back.", metaName, backup.string());
            }

            // Empty when no copy could be made.
            fs::path keepDamagedFile(const Asset& asset, std::string& error) const
            {
                const auto inside = launch::lexicallyRelativeInside(root, asset.metaPath);
                if (!inside)
                {
                    error = "it is not in the project folder";
                    return {};
                }
                fs::path backup = root / launch::editorStateDirName / "damaged-meta" / *inside;
                backup += ".damaged";

                std::error_code ec;
                fs::create_directories(backup.parent_path(), ec);
                fs::copy_file(asset.metaPath, backup, fs::copy_options::overwrite_existing, ec);
                if (!ec)
                    return backup;
                error = ec.message();
                return {};
            }

            AssetDatabase& db = AssetDatabase::instance();
            fs::path root;
            std::unordered_map<fs::path::string_type, AssetGUID> known;
        };
    }

    resource::AssetType AssetDatabaseMigrator::detectAssetType(const std::string& extension)
    {
        return extensions::typeForExtension(extension);
    }

    resource::AssetType AssetDatabaseMigrator::detectAssetTypeFromPath(const std::string& filePath)
    {
        return detectAssetType(lowerExtension(fs::path(filePath)));
    }

    AssetDatabaseMigrator::MigrationResult AssetDatabaseMigrator::migrateProject(const std::string& projectRoot)
    {
        ProjectMigration migration{fs::path(projectRoot)};
        MigrationResult& result = migration.result;

        try
        {
            // Collected first: the migration writes into the folders that are being listed.
            std::vector<fs::path> assetPaths;
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(projectRoot, fs::directory_options::skip_permission_denied, ec);
                 it != fs::recursive_directory_iterator(); ++it)
            {
                const auto& entry = *it;
                if (ec)
                {
                    ec.clear();
                    continue;
                }

                // The editor's own state (.vertexforge: the lock, Play-mode saves) holds no assets
                // (VK-1682, VK-1684).
                if (entry.is_directory() && launch::isEditorStateDirectory(entry.path()))
                {
                    it.disable_recursion_pending();
                    continue;
                }

                // Registry-aware (VK-1449): recognises built-in AND plugin-
                // registered extensions. Unknown extensions are still skipped
                // (graceful — no GUID/.vfmeta until a plugin claims them).
                if (entry.is_regular_file() && extensions::isAssetExtension(lowerExtension(entry.path())))
                    assetPaths.push_back(entry.path());
            }

            result.assetsScanned = static_cast<uint32_t>(assetPaths.size());
            for (const fs::path& assetPath : assetPaths)
                migration.migrate(assetPath);
        }
        catch (const std::exception& e)
        {
            result.errors.push_back(std::string("Migration error: ") + e.what());
            vfLogError("Asset database migration failed: {}", e.what());
        }

        vfLogInfo("Migration complete: {} assets scanned, {} assets registered, {} meta files created, {} repaired",
                  result.assetsScanned, result.assetsRegistered, result.metaFilesCreated, result.metaFilesRepaired);
        return result;
    }
}
