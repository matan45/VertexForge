#pragma once

#include "navigation/NavmeshData.hpp"
#include "resource/Types.hpp"
#include <glm/glm.hpp>
#include <cstddef>
#include <cstdint>

namespace services
{
    // VK-1716: appends LOD 0 of the submesh(es) an entity actually uses, transformed by `modelMatrix`,
    // to a navigation bake's triangle soup. `submeshIndex` follows MeshComponent / ColliderComponent:
    // -1 = every submesh, >= 0 = only that one (nothing when it is out of range, which renders and
    // collides as nothing too). Several entities can share one mesh with a submesh each - a VK-1621
    // road's chunks - and taking every submesh per entity added every chunk at each chunk's origin.
    // Header-only (no mesh loading) so the Tests project pins it (test_mesh_nav_geometry.cpp).
    inline void appendMeshLod0Geometry(const resource::MeshesData& meshes, int32_t submeshIndex,
                                       const glm::mat4& modelMatrix,
                                       navigation::NavmeshInputGeometry& outGeometry,
                                       int& totalVerts, int& totalTris)
    {
        auto appendSubmesh = [&](const resource::MeshData& submesh)
        {
            if (submesh.lodLevels.empty())
                return;

            const auto& lod = submesh.lodLevels[0];
            const int baseVertex = outGeometry.getVertexCount();

            for (const auto& vertex : lod.vertices)
                outGeometry.addVertex(glm::vec3(modelMatrix * glm::vec4(vertex.position, 1.0f)));

            for (size_t i = 0; i + 2 < lod.indices.size(); i += 3)
            {
                outGeometry.addTriangle(
                    baseVertex + static_cast<int>(lod.indices[i]),
                    baseVertex + static_cast<int>(lod.indices[i + 1]),
                    baseVertex + static_cast<int>(lod.indices[i + 2]));
            }

            totalVerts += static_cast<int>(lod.vertices.size());
            totalTris += static_cast<int>(lod.indices.size() / 3);
        };

        if (submeshIndex >= 0)
        {
            if (static_cast<size_t>(submeshIndex) < meshes.meshes.size())
                appendSubmesh(meshes.meshes[static_cast<size_t>(submeshIndex)]);
            return;
        }

        for (const auto& submesh : meshes.meshes)
            appendSubmesh(submesh);
    }
}
