#pragma once

#include <vulkan/vulkan.hpp>

namespace render::common
{
    // VK-1905: replaces the contents of a device-local uniform buffer on the GPU, in the order of the recorded work. A
    // write to a mapped buffer lands at once, while the work of the previous frame may still read the old values.
    // Record it outside a render pass. readers: every stage that reads the buffer.
    template <typename Params>
    void recordUniformUpdate(const vk::CommandBuffer& cmd, vk::Buffer buffer, const Params& params,
                             vk::PipelineStageFlags readers)
    {
        static_assert(sizeof(Params) % 4 == 0 && sizeof(Params) <= 65536, "the limits of vkCmdUpdateBuffer");

        vk::BufferMemoryBarrier barrier{};
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = buffer;
        barrier.size = sizeof(Params);

        // The earlier reads end first.
        barrier.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        cmd.pipelineBarrier(readers, vk::PipelineStageFlagBits::eTransfer, {}, {}, barrier, {});

        cmd.updateBuffer(buffer, 0, sizeof(Params), &params);

        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eUniformRead;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, readers, {}, {}, barrier, {});
    }
}
