#pragma once

#include "../FreeListAllocator.hpp"
#include "../GPUDrivenTypes.hpp"
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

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

    // The submeshes of a mesh lie next to each other in MergedMeshBuffer's list. The run of a freed mesh goes to the
    // next mesh with as many submeshes; without that the list grew with every mesh that streamed out and in again.
    class SubmeshRuns
    {
    public:
        // The first entry for `count` submeshes. It is `listSize`, the end of the list, when no freed run fits.
        size_t take(uint32_t count, size_t listSize)
        {
            const auto it = freeRuns.find(count);
            if (it == freeRuns.end() || it->second.empty()) return listSize;
            const size_t first = it->second.back();
            it->second.pop_back();
            return first;
        }

        void giveBack(size_t first, uint32_t count)
        {
            if (count > 0) freeRuns[count].push_back(first);
        }

        void clear() { freeRuns.clear(); }

    private:
        std::unordered_map<uint32_t, std::vector<size_t>> freeRuns; // submesh count -> first entries
    };
}
