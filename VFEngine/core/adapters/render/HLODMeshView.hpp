#pragma once

#include "../../../graphics/render/mesh/MeshStreamManager.hpp"
#include "world/HLODSerialization.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace core::adapters
{
    // What the renderer uploads for a loaded .vfHLOD. It points into `data`, nothing is copied. Empty when there is
    // nothing to upload or an offset in `data` is wrong.
    inline std::optional<::render::mesh::InMemoryMeshData> viewHLODMesh(const std::string& meshKey,
                                                                        const ::world::HLODFileData& data)
    {
        static_assert(::world::HLOD_LOD_LEVELS == ::render::gpudriven::LOD_LEVEL_COUNT);

        // .vfHLOD stores every submesh's every LOD back to back in two flat arrays; the per-LOD
        // offsets are slice positions into them and the indices are LOD-LOCAL, which is exactly
        // what MergedMeshBuffer::uploadLOD expects.
        ::render::mesh::InMemoryMeshData mesh;
        mesh.meshKey = meshKey;
        mesh.submeshes.reserve(data.submeshes.size());

        for (size_t subIdx = 0; subIdx < data.submeshes.size(); ++subIdx)
        {
            const ::world::HLODSubmeshInfo& src = data.submeshes[subIdx];

            ::render::mesh::InMemorySubmeshData submesh;
            // HLODSubmeshInfo carries only a material path, so the submesh name - which
            // MergedMeshBuffer keys its slots on - has to be synthesised. It only needs to be
            // stable and unique within this mesh.
            submesh.name = "hlod_" + std::to_string(subIdx);
            submesh.meshlets = &src.meshlets;

            for (uint32_t lod = 0; lod < ::world::HLOD_LOD_LEVELS; ++lod)
            {
                const ::world::HLODSubmeshLOD& lodInfo = src.lods[lod];
                if (lodInfo.vertexCount == 0 || lodInfo.indexCount == 0)
                    continue;

                // Guard against a corrupt/truncated bake: a bad offset here would hand the GPU
                // upload a pointer past the end of the parsed buffer.
                const size_t vertexEnd = static_cast<size_t>(lodInfo.vertexOffset) + lodInfo.vertexCount;
                const size_t indexEnd = static_cast<size_t>(lodInfo.indexOffset) + lodInfo.indexCount;
                if (vertexEnd > data.vertices.size() || indexEnd > data.indices.size())
                    return std::nullopt;

                submesh.lods[lod].vertices = data.vertices.data() + lodInfo.vertexOffset;
                submesh.lods[lod].vertexCount = lodInfo.vertexCount;
                submesh.lods[lod].indices = data.indices.data() + lodInfo.indexOffset;
                submesh.lods[lod].indexCount = lodInfo.indexCount;
            }

            mesh.submeshes.push_back(std::move(submesh));
        }

        if (mesh.submeshes.empty())
            return std::nullopt;
        return mesh;
    }
}
