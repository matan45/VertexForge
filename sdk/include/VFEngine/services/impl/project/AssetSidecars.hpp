#pragma once
#include "asset/AssetMetadataSerializer.hpp"
#include "resource/ConvexDecompositionSidecar.hpp"
#include "terrain/TerrainLayerSidecar.hpp"
#include <array>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace services
{
    // The files that belong to an asset and lie beside it. The file operations take them along with the asset.
    inline std::array<std::filesystem::path, 3> assetSidecars(const std::filesystem::path& assetPath)
    {
        return {asset::AssetMetadataSerializer::getMetaPath(assetPath),
                terrain::terrainLayerSidecarPath(assetPath),
                resource::ConvexDecompositionSidecar::sidecarPathForMesh(assetPath.string())};
    }

    // The content browser lists .vfCollider and .vfterrainlayers files, so a selection can hold an asset and its
    // sidecar. Only the asset is moved or copied then: the sidecar follows it, and stays where it is when the asset
    // is refused.
    inline void dropSidecarsOfSelectedAssets(std::vector<std::string>& paths)
    {
        std::set<std::filesystem::path> sidecars;
        for (const std::string& path : paths)
        {
            for (std::filesystem::path& sidecar : assetSidecars(path))
                sidecars.insert(std::move(sidecar));
        }
        std::erase_if(paths, [&sidecars](const std::string& path) { return sidecars.contains(path); });
    }
}
