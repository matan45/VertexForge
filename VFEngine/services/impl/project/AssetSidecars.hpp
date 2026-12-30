#pragma once
#include "asset/AssetMetadataSerializer.hpp"
#include "resource/ConvexDecompositionSidecar.hpp"
#include "terrain/TerrainLayerSidecar.hpp"
#include <array>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <system_error>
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

    enum class SidecarArrival
    {
        Moved, // the asset keeps its GUID: a move, its undo and redo, the undo of a delete
        MovedWithLayers, // the same for a terrain that brings its .vfterrainlayers
        Copied // it gets a GUID of its own
    };

    // VK-1930: the sidecar that an asset that is gone left at `to`, or nothing. References resolve through the GUID in a
    // .vfmeta, and .vfterrainlayers may be the only copy of a terrain's layers, so an asset that arrives neither
    // replaces nor adopts them. A .vfCollider gives way: hulls can be generated again, and name the geometry they
    // belong to. `sourceMeta` is the .vfmeta of the arriving asset, wherever that lies now.
    inline std::optional<std::filesystem::path> leftoverSidecar(const std::filesystem::path& sourceMeta,
                                                                const std::filesystem::path& to,
                                                                SidecarArrival arrival)
    {
        std::error_code ec;
        const std::filesystem::path meta = asset::AssetMetadataSerializer::getMetaPath(to);
        if (meta != sourceMeta && std::filesystem::exists(meta, ec))
            return meta;

        const std::filesystem::path layers = terrain::terrainLayerSidecarPath(to);
        if (!std::filesystem::exists(layers, ec))
            return std::nullopt;

        // The content browser lists .vfterrainlayers files, so somebody may have moved the layers before their terrain.
        // When it still brings some, the ones here are another version of them, such as a backup.
        if (arrival == SidecarArrival::Moved)
        {
            terrain::TerrainLayerSidecarMeta layerMeta;
            const asset::MetaFileContent source = asset::AssetMetadataSerializer::read(sourceMeta);
            if (source.state == asset::MetaFileState::Readable &&
                terrain::peekTerrainLayerSidecar(layers, layerMeta) == terrain::TerrainLayerSidecarStatus::Ok &&
                layerMeta.terrainGuid == source.metadata->guid.getValue())
                return std::nullopt;
        }
        return layers;
    }

    inline std::string leftoverSidecarError(const std::filesystem::path& sidecar)
    {
        const bool isMeta = sidecar.extension() == ".vfmeta";
        return "'" + sidecar.string() + "' is already there" +
               (isMeta ? " from an asset that is gone, and other assets may refer to the ID in it."
                       : " and may be the only copy of a terrain's edit layers.") +
               " Rename or delete that file outside the editor, or choose another name.";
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
