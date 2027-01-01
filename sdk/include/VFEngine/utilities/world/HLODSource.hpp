#pragma once

#include "WorldExport.hpp"
#include "../asset/AssetRef.hpp"
#include <cstdint>
#include <glm/glm.hpp>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace world
{
    // One mesh that an HLOD bake draws for a saved entity or one of its children.
    struct HLODSourceMesh
    {
        glm::mat4 transform{1.0f}; // to world space
        asset::AssetRef mesh;
        int32_t submeshIndex = -1; // -1: all
        asset::AssetRef defaultMaterial;
        std::map<std::string, asset::AssetRef> submeshMaterials;
    };

    // VK-1955: what a bake draws of a sector, read from the root entities of its file. An entity that is not active adds
    // nothing, nor does anything below it. A root that is not static or never streams adds nothing either: it can be in
    // the scene beside the proxy.
    [[nodiscard]] VF_WORLD_API std::vector<HLODSourceMesh> collectHLODSources(
        const std::vector<nlohmann::json>& rootEntities);

    // The same as sorted texts, to compare two versions of a sector: equal lists make equal bakes. An asset counts by its
    // GUID and is not looked up, because that searches the project's folders for one that is missing.
    [[nodiscard]] VF_WORLD_API std::vector<std::string> hlodSourceKeys(const std::vector<nlohmann::json>& rootEntities);

} // namespace world
