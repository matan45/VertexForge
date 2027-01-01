#include "TerrainAssetMetadata.hpp"

#include <asset/AssetDatabase.hpp>
#include <asset/AssetMetadataRecovery.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <resource/AssetTypes.hpp>

namespace services
{
    asset::AssetGUID peekOrMintTerrainGuid(const std::string& terrainPath)
    {
        const auto metaPath = asset::AssetMetadataSerializer::getMetaPath(terrainPath);
        if (const auto existingMeta = asset::AssetMetadataSerializer::load(metaPath))
        {
            if (existingMeta->guid.isValid())
                return existingMeta->guid;
        }

        // Falls back to the database before minting: a rescan can have registered the asset
        // without the caller ever holding its GUID, and minting a second one would leave the
        // layer sidecar pointing at an identity the .vfmeta then contradicts.
        const auto& db = asset::AssetDatabase::instance();
        if (!asset::AssetMetadataSerializer::mayCreate(metaPath))
            return db.getGUID(terrainPath).value_or(asset::AssetGUID::invalid());
        return db.guidForNewMeta(terrainPath);
    }

    asset::AssetGUID refreshTerrainSidecar(const std::string& terrainPath, asset::AssetGUID minted)
    {
        return asset::refreshAssetMeta(terrainPath, resource::AssetType::Terrain, terrainPath, minted);
    }
}
