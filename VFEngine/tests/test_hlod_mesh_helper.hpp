#pragma once

#include "asset/AssetDatabase.hpp"
#include "asset/AssetRef.hpp"
#include "types/ProceduralMeshWriter.hpp"
#include "world/HLODSerialization.hpp"

#include <doctest.h>
#include <glm/glm.hpp>

#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

// Real .vfMesh files and small bakes for the HLOD tests (VK-1955).
namespace hlod_test
{
    inline types::LODMeshData box(float halfSize)
    {
        types::LODMeshData lod;
        for (int i = 0; i < 8; ++i)
        {
            resource::Vertex vertex;
            vertex.position = halfSize * glm::vec3((i & 1) ? 1.0f : -1.0f, (i & 2) ? 1.0f : -1.0f,
                                                   (i & 4) ? 1.0f : -1.0f);
            vertex.normal = glm::vec3(0.0f, 1.0f, 0.0f);
            vertex.texCoords = glm::vec2(0.0f);
            lod.vertices.push_back(vertex);
        }
        lod.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4,
                       2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
        return lod;
    }

    // A hilly square of cells x cells squares, fine enough for a simplifier to make smaller LODs of it.
    inline types::LODMeshData hills(uint32_t cells)
    {
        types::LODMeshData lod;
        for (uint32_t z = 0; z <= cells; ++z)
        {
            for (uint32_t x = 0; x <= cells; ++x)
            {
                resource::Vertex vertex;
                vertex.position = glm::vec3(x, glm::sin(0.5f * static_cast<float>(x + z)), z);
                vertex.normal = glm::vec3(0.0f, 1.0f, 0.0f);
                vertex.texCoords = glm::vec2(0.0f);
                lod.vertices.push_back(vertex);
            }
        }
        for (uint32_t z = 0; z < cells; ++z)
        {
            for (uint32_t x = 0; x < cells; ++x)
            {
                const uint32_t first = z * (cells + 1) + x;
                const uint32_t below = first + cells + 1;
                lod.indices.insert(lod.indices.end(), {first, below, first + 1, first + 1, below, below + 1});
            }
        }
        return lod;
    }

    // An asset that the project knows while this object lives.
    struct Asset
    {
        asset::AssetRef ref;

        Asset(const std::string& path, resource::AssetType type)
            : ref(asset::AssetDatabase::instance().registerAsset(path, type))
        {
        }
        ~Asset() { asset::AssetDatabase::instance().unregisterAsset(ref.getGUID()); }
        Asset(const Asset&) = delete;
        Asset& operator=(const Asset&) = delete;
    };

    // One submesh per half size: "box_0", "box_1", ...
    inline void writeBoxes(const std::string& path, std::initializer_list<float> halfSizes)
    {
        std::vector<types::ProceduralSubmesh> submeshes;
        for (const float halfSize : halfSizes)
        {
            types::ProceduralSubmesh submesh;
            submesh.name = "box_" + std::to_string(submeshes.size());
            submesh.lods.fill(box(halfSize));
            submeshes.push_back(submesh);
        }
        REQUIRE(types::ProceduralMeshWriter::write(path, submeshes).success);
    }

    inline void writeHills(const std::string& path, uint32_t cells)
    {
        types::ProceduralSubmesh submesh;
        submesh.name = "hills";
        submesh.lods.fill(hills(cells));
        REQUIRE(types::ProceduralMeshWriter::write(path, {submesh}).success);
    }

    // The smallest bake that a renderer can draw: one triangle, and only the finest LOD.
    inline world::HLODFileData triangleBake()
    {
        world::HLODFileData data;
        data.header.submeshCount = 1;
        data.header.totalVertexCount = 3;
        data.header.totalIndexCount = 3;
        data.vertices.resize(3);
        data.vertices[1].position = {1.0f, 0.0f, 0.0f};
        data.vertices[2].position = {0.0f, 0.0f, 1.0f};
        data.indices = {0, 1, 2};

        world::HLODSubmeshInfo& submesh = data.submeshes.emplace_back();
        submesh.lods[0] = {0, 3, 0, 3};
        resource::Meshlet& meshlet = submesh.meshlets.meshlets.emplace_back();
        meshlet.descriptor.vertexCount = 3;
        meshlet.descriptor.primitiveCount = 1;
        meshlet.bounds.boundingSphere = {0.5f, 0.0f, 0.5f, 1.0f};
        submesh.meshlets.meshletVertices = {0, 1, 2};
        submesh.meshlets.meshletPrimitives = {0x020100u};
        submesh.meshlets.lodLevels[0] = {0, 1, 0, 3, 0, 1};
        return data;
    }
}
