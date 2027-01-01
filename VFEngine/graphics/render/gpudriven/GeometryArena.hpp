#pragma once

#include "FreeListAllocator.hpp"
#include "RefusalPause.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <cstdint>
#include <functional>

namespace core
{
    class Device;
    class TransferManager;
}

namespace render::gpudriven
{
    // A device-local buffer of equal elements and its free ranges. It starts at a fraction of its maximum and grows when
    // an allocation does not fit: the buffers for the largest scene held 3.9 GB in a nearly empty one (VK-1985).
    // One thread at a time, and only while no command buffer that uses the buffer is recorded but not yet submitted.
    class GeometryArena
    {
    public:
        static constexpr uint32_t startFraction = 16;

        struct Info
        {
            const char* name;
            uint32_t stride; // bytes of an element
            uint32_t maxElements;
            vk::BufferUsageFlags usage; // the transfer flags are added
        };

        GeometryArena() = default;
        ~GeometryArena() { cleanup(); }

        GeometryArena(const GeometryArena&) = delete;
        GeometryArena& operator=(const GeometryArena&) = delete;

        // `uploads` writes the elements. `onReplaced` is called after the arena got another, larger buffer: no submitted
        // work is left then, so descriptor sets that hold the old one may be written.
        void init(core::Device& device, core::TransferManager& uploads, const Info& info, std::function<void()> onReplaced);
        void cleanup(); // the GPU must be done with the buffer

        // FreeListAllocator::ALLOCATION_FAILED when the maximum is reached or the GPU has no memory for a larger buffer.
        // Then the elements are as before, and the GPU is asked again after a pause at the earliest.
        uint32_t allocate(uint32_t count);
        void free(uint32_t offset, uint32_t count) { ranges.free(offset, count); }
        void markUsed(uint32_t count) { ranges.markUsed(count); }

        uint32_t getUsedCount() const { return ranges.getUsedCount(); }
        uint32_t getCapacity() const { return ranges.getCapacity(); }
        vk::Buffer getBuffer() const { return buffer; } // null before init()

    private:
        void createBuffer(uint32_t capacity, vk::Buffer& target, core::VulkanAllocation& targetAllocation) const;
        void copyElementsTo(vk::Buffer target) const;
        bool growFor(uint32_t count);

        core::Device* device = nullptr;
        core::TransferManager* uploads = nullptr;
        Info info{};
        std::function<void()> onReplaced;

        vk::Buffer buffer;
        core::VulkanAllocation allocation;
        FreeListAllocator ranges;
        RefusalPause growthPause; // by capacity
        bool growthFailureLogged = false;
    };
}
