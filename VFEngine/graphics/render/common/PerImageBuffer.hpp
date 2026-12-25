#pragma once

#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <cstdint>
#include <cstring>
#include <vector>

namespace render::common
{
    // VK-1906: a small mapped uniform or storage buffer per swapchain image, for a viewport that waits on one
    // fence per image. The owner remembers the data on the CPU and copies it while it records the image.
    // Separate buffers, always bound at offset 0: no offset alignment and no dynamic descriptor.
    class PerImageBuffer
    {
    private:
        struct Slot
        {
            vk::Buffer buffer;
            core::VulkanAllocation allocation;
        };

        std::vector<Slot> slots;
        vk::DeviceSize slotSize = 0;

    public:
        void create(core::Device& device, uint32_t imageCount, vk::DeviceSize size, vk::BufferUsageFlags usage)
        {
            destroy(device);
            slotSize = size;
            slots.resize(imageCount);
            for (Slot& slot : slots)
            {
                core::BufferInfoRequest request(device.getLogicalDevice(), device.getPhysicalDevice());
                request.size = size;
                request.usage = usage;
                request.properties = vk::MemoryPropertyFlagBits::eHostVisible |
                                     vk::MemoryPropertyFlagBits::eHostCoherent;
                core::BufferUtilities::createBuffer(request, slot.buffer, slot.allocation, device.getMemoryManager());
            }
        }

        // Only for the image being recorded, after the wait for its previous frame.
        void write(uint32_t imageIndex, const void* data, vk::DeviceSize size) const
        {
            if (slots.empty() || size > slotSize) return;
            if (void* mapped = slots[imageIndex % slots.size()].allocation.mappedPtr)
            {
                std::memcpy(mapped, data, static_cast<size_t>(size));
            }
        }

        vk::Buffer get(uint32_t imageIndex) const
        {
            return slots.empty() ? vk::Buffer{} : slots[imageIndex % slots.size()].buffer;
        }

        uint32_t count() const { return static_cast<uint32_t>(slots.size()); }

        // The GPU must be idle. Safe to call twice.
        void destroy(core::Device& device)
        {
            for (Slot& slot : slots)
            {
                core::BufferUtilities::destroyBuffer(device.getLogicalDevice(), slot.buffer, slot.allocation,
                                                     device.getMemoryManager());
            }
            slots.clear();
            slotSize = 0;
        }
    };
}
