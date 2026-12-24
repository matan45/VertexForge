#pragma once

#include "../GPUDrivenTypes.hpp"
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace render::gpudriven
{
    // One object slot of a streamed entity and the submesh it draws, as an index into
    // MergedMeshBuffer::getAllSubmeshLocations(). That list only grows, so the index stays valid.
    struct StreamedSlot
    {
        uint32_t slot = 0;
        uint32_t submeshLocation = 0;
    };

    // VK-1897: the object slots of each streamed entity, one per submesh it draws. A map with one slot per entity
    // drew only the last submesh and never freed the slots of the others.
    class ObjectSlotTable
    {
    public:
        // The caller frees the slots the entity had before (release).
        void assign(uint64_t entityUUID, std::vector<StreamedSlot> slots)
        {
            release(entityUUID);
            if (slots.empty()) return;
            mappedSlots += slots.size();
            entitySlots.emplace(entityUUID, std::move(slots));
        }

        std::vector<StreamedSlot> release(uint64_t entityUUID)
        {
            auto it = entitySlots.find(entityUUID);
            if (it == entitySlots.end()) return {};
            std::vector<StreamedSlot> slots = std::move(it->second);
            entitySlots.erase(it);
            mappedSlots -= slots.size();
            return slots;
        }

        std::span<const StreamedSlot> slotsOf(uint64_t entityUUID) const
        {
            auto it = entitySlots.find(entityUUID);
            return it != entitySlots.end() ? std::span<const StreamedSlot>(it->second)
                                           : std::span<const StreamedSlot>();
        }

        uint32_t slotCount() const { return static_cast<uint32_t>(mappedSlots); }

        // Writes every mapped slot to the front of `out`, never past its size, and returns how many it wrote.
        uint32_t collect(std::span<uint32_t> out) const
        {
            size_t count = 0;
            for (const auto& [uuid, slots] : entitySlots)
            {
                for (const StreamedSlot& streamed : slots)
                {
                    if (count == out.size()) return static_cast<uint32_t>(count);
                    out[count++] = streamed.slot;
                }
            }
            return static_cast<uint32_t>(count);
        }

        template <typename Visitor>
        void forEach(Visitor&& visit) const
        {
            for (const auto& [uuid, slots] : entitySlots)
            {
                for (const StreamedSlot& streamed : slots)
                    visit(streamed);
            }
        }

        void clear()
        {
            entitySlots.clear();
            mappedSlots = 0;
        }

    private:
        std::unordered_map<uint64_t, std::vector<StreamedSlot>> entitySlots;
        size_t mappedSlots = 0;
    };

    // The locations of the submeshes an entity draws: all of them, or only `submeshIndex` when it is not negative.
    inline std::vector<uint32_t> streamedSubmeshes(const MergedMeshInfo& mesh, int32_t submeshIndex)
    {
        std::vector<uint32_t> locations;
        for (uint32_t i = 0; i < mesh.submeshCount; ++i)
        {
            if (submeshIndex < 0 || i == static_cast<uint32_t>(submeshIndex))
                locations.push_back(mesh.firstSubmeshIndex + i);
        }
        return locations;
    }

    // Everything of the object that comes from its submesh. The .w lanes of the bounds and of the meshlet ranges
    // belong to the object (draw distance, instance count, bone offset) and keep their values.
    inline void writeSubmeshGeometry(GPUObjectData& obj, const SubmeshLocation& location)
    {
        for (int axis = 0; axis < 3; ++axis)
        {
            obj.aabbMin[axis] = location.aabbMin[axis];
            obj.aabbMax[axis] = location.aabbMax[axis];
        }

        glm::uvec4* const lodData[LOD_LEVEL_COUNT] = {&obj.lod0Data, &obj.lod1Data, &obj.lod2Data, &obj.lod3Data};
        glm::uvec4* const meshletData[LOD_LEVEL_COUNT] = {&obj.meshletLod0, &obj.meshletLod1, &obj.meshletLod2,
                                                          &obj.meshletLod3};
        for (uint32_t lod = 0; lod < LOD_LEVEL_COUNT; ++lod)
        {
            const auto& draw = location.lods[lod];
            *lodData[lod] = glm::uvec4(draw.vertexOffset, draw.indexOffset, draw.indexCount, draw.vertexCount);

            const auto& meshlets = location.meshletLods[lod];
            *meshletData[lod] = glm::uvec4(meshlets.meshletOffset, meshlets.meshletCount, meshlets.baseVertexOffset,
                                           meshletData[lod]->w);
        }

        obj.availableLODMask = location.getAvailableLODMask();
    }

    // VK-1896: brings a resident object up to date with the LODs its submesh has now; true when it changed. The mask
    // is enough to compare: a submesh's ranges are fixed when it is reserved, its bounds before its first LOD is ready.
    inline bool refreshSubmeshGeometry(GPUObjectData& obj, const SubmeshLocation& location)
    {
        if (obj.availableLODMask == location.getAvailableLODMask()) return false;
        writeSubmeshGeometry(obj, location);
        return true;
    }
}
