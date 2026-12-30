#include "FrameReadback.hpp"
#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"

namespace render::common
{
    FrameReadback::FrameReadback(core::Device& device)
        : device(device)
    {
    }

    FrameReadback::~FrameReadback()
    {
        destroy();
    }

    void FrameReadback::create(vk::DeviceSize size, vk::MemoryPropertyFlags properties)
    {
        destroy();
        for (Copy& copy : copies)
        {
            core::BufferInfoRequest request(device.getLogicalDevice(), device.getPhysicalDevice(), size,
                                            vk::BufferUsageFlagBits::eTransferDst, properties);
            core::BufferUtilities::createBuffer(request, copy.buffer, copy.allocation, device.getMemoryManager());
        }
    }

    void FrameReadback::destroy()
    {
        for (Copy& copy : copies)
        {
            if (copy.buffer)
                core::BufferUtilities::destroyBuffer(device.getLogicalDevice(), copy.buffer, copy.allocation,
                                                     device.getMemoryManager());
        }
        slots = {};
    }

    uint32_t FrameReadback::recordCopy(vk::CommandBuffer cmd, vk::Buffer source, vk::DeviceSize bytes)
    {
        const uint32_t slot = slots.record();
        const vk::Buffer destination = copies[slot].buffer;
        cmd.copyBuffer(source, destination, vk::BufferCopy{0, 0, bytes});

        // A fence wait alone does not make the copy visible to the CPU. The transfer stage holds back the clear of
        // source in the next frame.
        vk::BufferMemoryBarrier barrier{};
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eHostRead;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = destination;
        barrier.size = VK_WHOLE_SIZE;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                            vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eHost,
                            {}, {}, barrier, {});
        return slot;
    }
}
