#pragma once

#include "../FreeListAllocator.hpp"
#include "../GPUDrivenTypes.hpp"
#include <cstdint>

namespace render::gpudriven
{
    // Gives the geometry ranges of a submesh back. An empty LOD shares the ranges of the LOD before it
    // (MergedMeshBuffer::allocateLODSpace), and a range that is freed twice is handed out to two meshes.
    inline void freeSubmeshGeometry(const SubmeshLocation& location, FreeListAllocator& vertices,
                                    FreeListAllocator& indices)
    {
        for (uint32_t lod = 0; lod < LOD_LEVEL_COUNT; ++lod)
        {
            const LODDrawInfo& range = location.lods[lod];
            if (range.vertexCount == 0) continue; // never allocated

            const bool shared = lod > 0 && location.lods[lod - 1].vertexCount > 0 &&
                                location.lods[lod - 1].vertexOffset == range.vertexOffset;
            if (shared) continue;

            vertices.free(range.vertexOffset, range.vertexCount);
            indices.free(range.indexOffset, range.indexCount);
        }
    }
}
