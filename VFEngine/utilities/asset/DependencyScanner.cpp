#include "DependencyScanner.hpp"
#include "AssetDatabase.hpp"
#include "AssetExtensions.hpp"
#include "AssetMetadataSerializer.hpp"
#include "../print/Log.hpp"
#include "../resource/VFSHelpers.hpp"
#include "../world/WorldDefinitionSerialization.hpp"
#include "../world/WorldSectorSerialization.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <filesystem>
#include <unordered_set>

namespace fs = std::filesystem;

namespace asset
{
    using json = nlohmann::json;

    namespace
    {
        struct KeyedString
        {
            std::string key;
            std::string value;
        };

        // Array elements inherit the enclosing object's key so a GUID inside
        // ["<hex>", ...] under "dependencies"/"textureRefs" keeps its context.
        void collectJsonStrings(const json& j, const std::string& key, std::vector<KeyedString>& out)
        {
            if (j.is_string())
            {
                out.push_back({key, j.get<std::string>()});
            }
            else if (j.is_object())
            {
                for (auto& [childKey, val] : j.items())
                {
                    collectJsonStrings(val, childKey, out);
                }
            }
            else if (j.is_array())
            {
                for (const auto& item : j)
                {
                    collectJsonStrings(item, key, out);
                }
            }
        }

        bool keyLooksLikeAssetRef(const std::string& key)
        {
            return key.size() >= 3 && key.compare(key.size() - 3, 3, "Ref") == 0;
        }

        bool isAssetPath(const std::string& str)
        {
            if (str.size() < 4) return false;

            auto dot = str.find_last_of('.');
            if (dot == std::string::npos || dot == 0) return false;

            return extensions::isAssetExtension(str.substr(dot));
        }

        // The assets that one container refers to: path strings with a known asset extension, plus strict 16-hex GUID
        // strings that resolve in the AssetDatabase (covers GUID-only refs with no path fallback).
        class DependencyCollector
        {
        public:
            explicit DependencyCollector(const AssetGUID& self) : self(self) {}

            // `filePath` only names the file in a warning.
            void add(const json& content, const std::string& filePath)
            {
                std::vector<KeyedString> strings;
                collectJsonStrings(content, "", strings);

                auto& db = AssetDatabase::instance();
                for (const auto& [key, value] : strings)
                {
                    if (value.empty()) continue;

                    if (isAssetPath(value))
                    {
                        // resolveAssetPath normalizes separators and anchors
                        // project-relative refs to the project root
                        if (const auto guid = db.getGUID(db.resolveAssetPath(value))) add(*guid);
                        continue;
                    }

                    if (AssetGUID::isStrictHex16(value))
                    {
                        const AssetGUID guid = AssetGUID::fromString(value);
                        if (!guid.isValid()) continue;

                        if (db.getEntry(guid).has_value())
                        {
                            add(guid);
                        }
                        else if (keyLooksLikeAssetRef(key))
                        {
                            vfLogWarning("Dangling asset reference in {}: {}={}", filePath, key, value);
                        }
                    }
                }
            }

            // For a container that cannot be read completely: what it was known to use stays.
            void keepKnown()
            {
                for (const AssetGUID& guid : AssetDatabase::instance().getDependencies(self)) add(guid);
            }

            const std::vector<AssetGUID>& found() const { return deps; }

        private:
            void add(const AssetGUID& guid)
            {
                if (guid != self && seen.insert(guid).second) deps.push_back(guid);
            }

            AssetGUID self;
            std::vector<AssetGUID> deps;
            std::unordered_set<AssetGUID, AssetGUID::Hash> seen;
        };

        // The entities of a world are in its sector files, and nowhere else (VK-1950).
        void addSectorEntities(const std::string& worldPath, DependencyCollector& dependencies)
        {
            world::WorldDefinition definition;
            bool complete = world::WorldDefinitionSerialization::load(worldPath, definition);

            const auto& db = AssetDatabase::instance();
            for (const auto& grid : definition.grids)
            {
                for (const auto& [coord, sectorPath] : grid.sectorFilePaths)
                {
                    if (sectorPath.empty()) continue;

                    std::vector<json> entities;
                    if (!world::WorldSectorSerialization::loadSector(db.resolveAssetPath(sectorPath), entities))
                    {
                        complete = false; // loadSector logged it
                        continue;
                    }
                    for (const json& entity : entities) dependencies.add(entity, sectorPath);
                }
            }

            if (complete) return;
            vfLogWarning("Not every sector of {} can be read: the assets it was known to use stay listed", worldPath);
            dependencies.keepKnown();
        }

        // Persist the dependency list into the asset's .vfmeta (formatVersion 2)
        void updateMetaDependencies(const std::string& assetPath, std::vector<AssetGUID> deps)
        {
            auto metaPath = AssetMetadataSerializer::getMetaPath(assetPath);
            auto metadata = AssetMetadataSerializer::load(metaPath);
            if (!metadata) return;

            std::sort(deps.begin(), deps.end());
            auto existing = metadata->dependencies;
            std::sort(existing.begin(), existing.end());
            if (existing == deps) return;

            metadata->dependencies = std::move(deps);
            metadata->formatVersion = AssetMetadata::kCurrentFormatVersion;
            AssetMetadataSerializer::save(*metadata, metaPath);
        }
    }

    std::vector<AssetGUID> DependencyScanner::scanAsset(const AssetGUID& guid, const std::string& assetPath,
                                                        const std::string& projectRoot)
    {
        (void)projectRoot;

        std::string ext = fs::path(assetPath).extension().string();
        std::error_code ec;
        if (!extensions::isJsonContainerExtension(ext) || !fs::exists(assetPath, ec)) return {};

        DependencyCollector dependencies(guid);
        try
        {
            const json content = resource::readJsonFile(assetPath);
            if (content.is_null()) return {}; // readJsonFile logged it
            dependencies.add(content, assetPath);
            if (extensions::typeForExtension(ext) == resource::AssetType::World)
                addSectorEntities(assetPath, dependencies);
        }
        catch (const std::exception& e)
        {
            vfLogWarning("The references in {} cannot be read: {}", assetPath, e.what());
            return {};
        }

        auto& db = AssetDatabase::instance();
        db.setDependencies(guid, dependencies.found());
        if (db.scanWasComplete()) updateMetaDependencies(assetPath, dependencies.found());

        return dependencies.found();
    }

    void DependencyScanner::scanAll(const std::string& projectRoot)
    {
        auto& db = AssetDatabase::instance();
        auto allAssets = db.getAllAssets();

        uint32_t scanned = 0;
        for (const auto& entry : allAssets)
        {
            scanAsset(entry.guid, entry.path, projectRoot);
            scanned++;
        }

        vfLogInfo("Dependency scan complete: scanned {} assets", scanned);
    }
}
