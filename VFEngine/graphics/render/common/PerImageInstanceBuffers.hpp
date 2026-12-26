#pragma once

#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/DeferredDeletionQueue.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace render::common
{
    // VK-1895: one mapped instance buffer per swapchain image. A single one was rewritten while the frames in
    // flight still read it; an image's own buffer is idle once the image's previous frame finished.
    template<typename InstanceT>
    class PerImageInstanceBuffers
    {
    private:
        struct Slot
        {
            vk::Buffer buffer;
            core::VulkanAllocation allocation;
            uint32_t capacity = 0; // instances
        };

        std::vector<Slot> slots;
        uint32_t minCapacity;

    public:
        explicit PerImageInstanceBuffers(uint32_t minCapacity = 4096)
            : minCapacity{minCapacity}
        {
        }

        // Only for the image being rendered, after the wait for its previous frame.
        void upload(core::Device& device, core::DeferredDeletionQueue* deletionQueue, uint32_t imageIndex,
                    const std::vector<InstanceT>& instances)
        {
            if (instances.empty()) return;

            if (imageIndex >= slots.size())
            {
                slots.resize(imageIndex + 1);
            }

            Slot& slot = slots[imageIndex];
            const uint32_t count = static_cast<uint32_t>(instances.size());
            if (count > slot.capacity)
            {
                grow(device, deletionQueue, slot, count);
            }

            if (slot.allocation.mappedPtr)
            {
                std::memcpy(slot.allocation.mappedPtr, instances.data(), sizeof(InstanceT) * count);
            }
        }

        // Null until upload() ran for this image.
        vk::Buffer get(uint32_t imageIndex) const
        {
            return imageIndex < slots.size() ? slots[imageIndex].buffer : vk::Buffer{};
        }

        // The GPU must be idle.
        void cleanUp(core::Device& device)
        {
            for (Slot& slot : slots)
            {
                if (slot.buffer)
                {
                    device.getLogicalDevice().destroyBuffer(slot.buffer);
                    device.getMemoryManager().free(slot.allocation);
                }
            }
            slots.clear();
        }

    private:
        void grow(core::Device& device, core::DeferredDeletionQueue* deletionQueue, Slot& slot, uint32_t requiredCount)
        {
            if (slot.buffer)
            {
                if (deletionQueue)
                {
                    deletionQueue->queueBuffer(slot.buffer, slot.allocation, device.getMemoryManager());
                }
                else
                {
                    auto& dev = device.getLogicalDevice();
                    dev.waitIdle();
                    dev.destroyBuffer(slot.buffer);
                    device.getMemoryManager().free(slot.allocation);
                }
                slot = Slot{};
            }

            const uint32_t capacity = std::max(minCapacity, requiredCount * 2);
            core::BufferInfoRequest bufferRequest(device.getLogicalDevice(), device.getPhysicalDevice());
            bufferRequest.size = sizeof(InstanceT) * capacity;
            bufferRequest.usage = vk::BufferUsageFlagBits::eVertexBuffer;
            bufferRequest.properties = vk::MemoryPropertyFlagBits::eHostVisible |
                                       vk::MemoryPropertyFlagBits::eHostCoherent;
            core::BufferUtilities::createBuffer(bufferRequest, slot.buffer, slot.allocation, device.getMemoryManager());
            slot.capacity = capacity;
        }
    };
}
