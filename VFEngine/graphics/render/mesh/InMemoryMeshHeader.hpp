#pragma once

#include "MeshStreamManager.hpp"
#include "resource/MeshStreamHandle.hpp"

namespace render::mesh
{
    // What the reservations of a mesh read off the header of its file: the names and the counts. The rest keeps its
    // defaults. A LOD without geometry has no meshlets either, so no culling shader finds a LOD that it cannot draw.
    inline resource::MeshStreamHeader streamHeaderOf(const InMemoryMeshData& mesh)
    {
        resource::MeshStreamHeader header;
        header.numSubmeshes = static_cast<uint32_t>(mesh.submeshes.size());
        header.submeshes.resize(mesh.submeshes.size());

        for (size_t subIdx = 0; subIdx < mesh.submeshes.size(); ++subIdx)
        {
            const InMemorySubmeshData& src = mesh.submeshes[subIdx];
            resource::SubmeshStreamInfo& dst = header.submeshes[subIdx];
            dst.name = src.name;
            dst.hasMeshletData = src.meshlets && src.meshlets->hasMeshletData();
            for (uint32_t lod = 0; lod < gpudriven::LOD_LEVEL_COUNT; ++lod)
            {
                if (src.lods[lod].vertexCount == 0 || src.lods[lod].indexCount == 0)
                    continue;

                dst.lods[lod].vertexCount = src.lods[lod].vertexCount;
                dst.lods[lod].indexCount = src.lods[lod].indexCount;
                if (dst.hasMeshletData)
                {
                    const resource::LODMeshletInfo& meshlets = src.meshlets->lodLevels[lod];
                    dst.meshletLods[lod] = {meshlets.meshletCount, meshlets.vertexDataCount, meshlets.primitiveDataCount};
                }
            }
        }
        return header;
    }
}
