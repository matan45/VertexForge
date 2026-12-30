#pragma once

#include "../FreeListAllocator.hpp"
#include "../GPUDrivenTypes.hpp"
#include "SceneUpdateDelay.hpp"
#include <entt/entt.hpp>
#include <cstdint>
#include <unordered_map>

namespace render::gpudriven
{
    struct AnimatedObjectBoneData
    {
        uint32_t boneMatrixOffset;
        uint32_t boneCount;
        bool dirty = false;
        bool atBindPose = false; // identity palette written by resetToBindPose(); cleared by updateBoneMatrices()
    };

    // Which bones of the palette buffer each entity has. A range that an entity gives back is handed out again only
    // after MAX_FRAMES_IN_FLIGHT + 1 scene updates (SceneUpdateDelay): until then submitted frames may read its
    // matrices. A range never moves while an entity has it, for the same reason.
    class BoneRangeTable
    {
    private:
        struct Range
        {
            uint32_t offset;
            uint32_t count;
        };

        FreeListAllocator allocator;
        SceneUpdateDelay<Range> released;
        std::unordered_map<entt::entity, AnimatedObjectBoneData> allocations;

    public:
        void reset(uint32_t capacity)
        {
            allocations.clear();
            released.releaseAll([](const Range&) {});
            allocator.reset(capacity);
        }

        // Once per scene update, after its offsets were read: the list of drawn objects may still name an entity that is
        // gone. An entity for which keep(entity) is false gives its range back.
        template <typename Keep>
        void onSceneUpdate(const Keep& keep)
        {
            released.onSceneUpdate([this](const Range& range) { allocator.free(range.offset, range.count); });
            std::erase_if(allocations, [this, &keep](const auto& entry)
            {
                if (keep(entry.first)) return false;
                hold(entry.second);
                return true;
            });
        }

        // The entity's range, which is a new one when its bone count changed. nullptr when the count is not allowed or
        // no range is long enough; the entity then has none.
        AnimatedObjectBoneData* allocate(entt::entity entity, uint32_t boneCount)
        {
            if (const auto it = allocations.find(entity); it != allocations.end())
            {
                if (it->second.boneCount == boneCount) return &it->second;
                hold(it->second);
                allocations.erase(it);
            }

            if (boneCount == 0 || boneCount > MAX_BONES_PER_OBJECT) return nullptr;

            const uint32_t offset = allocator.allocate(boneCount);
            if (offset == FreeListAllocator::ALLOCATION_FAILED) return nullptr;
            allocator.markUsed(boneCount);

            return &allocations.emplace(entity, AnimatedObjectBoneData{offset, boneCount, true}).first->second;
        }

        AnimatedObjectBoneData* find(entt::entity entity)
        {
            const auto it = allocations.find(entity);
            return it != allocations.end() ? &it->second : nullptr;
        }

        const AnimatedObjectBoneData* find(entt::entity entity) const
        {
            const auto it = allocations.find(entity);
            return it != allocations.end() ? &it->second : nullptr;
        }

    private:
        void hold(const AnimatedObjectBoneData& data) { released.hold({data.boneMatrixOffset, data.boneCount}); }
    };
}
