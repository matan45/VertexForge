#pragma once
#include <vulkan/vulkan.hpp>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace render::mesh
{
    struct MaterialSetPool
    {
        static constexpr uint32_t CAPACITY = 256;

        vk::DescriptorPool pool;
        uint32_t setsInUse = 0;
    };

    // The first pool with room for one more set, or pools.size() when all are full. Then the owner adds a pool. A full
    // one is never replaced, because its sets are still drawn.
    inline size_t poolWithRoom(const std::vector<MaterialSetPool>& pools)
    {
        const auto found = std::find_if(pools.begin(), pools.end(), [](const MaterialSetPool& entry) {
            return entry.setsInUse < MaterialSetPool::CAPACITY;
        });
        return static_cast<size_t>(found - pools.begin());
    }
}
