#pragma once

#include "BillboardGPUTypes.hpp"
#include "../../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <vector>
#include <cstdint>

namespace core
{
    class Device;
}

namespace render::gpudriven
{
    class BillboardBufferManager
    {
    private:
        void createBuffers(uint32_t maxInstances);
        void destroyBuffers();

        core::Device* devicePtr = nullptr;

        vk::Buffer instanceBuffer;
        core::VulkanAllocation instanceBufferAllocation;
        vk::Buffer countBuffer;
        core::VulkanAllocation countBufferAllocation;

        uint32_t capacity = 0;
        std::vector<BillboardInstanceGPU> instances;
        bool dirty = false; // recordUpload() has not written instances yet
    public:
        void init(core::Device& device);
        void cleanup();

        void setInstances(const std::vector<BillboardInstanceGPU>& newInstances);
        void clear() { instances.clear(); }
        // Writes the instances of the last setInstances(). Outside a render pass, before the billboards are drawn.
        void recordUpload(vk::CommandBuffer cmd);

        [[nodiscard]] vk::Buffer getInstanceBuffer() const { return instanceBuffer; }
        [[nodiscard]] vk::Buffer getCountBuffer() const { return countBuffer; }
        [[nodiscard]] uint32_t getInstanceCount() const { return static_cast<uint32_t>(instances.size()); }
        [[nodiscard]] uint32_t getCapacity() const { return capacity; }
    };
}
