#pragma once

#include "UpdateChunks.hpp"
#include <vulkan/vulkan.hpp>
#include <cstddef>

// Windows defines MemoryBarrier as a macro, which conflicts with vk::MemoryBarrier.
#ifdef MemoryBarrier
#undef MemoryBarrier
#endif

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

    // Every stage that reads scene buffers on the graphics queue. The device is always created with task and mesh shaders.
    inline constexpr vk::PipelineStageFlags sceneReaderStages =
        vk::PipelineStageFlagBits::eDrawIndirect | vk::PipelineStageFlagBits::eVertexShader |
        vk::PipelineStageFlagBits::eTaskShaderEXT | vk::PipelineStageFlagBits::eMeshShaderEXT |
        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader;

    // Every later transfer of this command buffer waits for the reads and the transfers recorded before it, those of the
    // previous frame included.
    inline void orderUploadsAfterReads(const vk::CommandBuffer& cmd, vk::PipelineStageFlags readers)
    {
        const vk::MemoryBarrier barrier{vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eTransferWrite};
        cmd.pipelineBarrier(readers | vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                            {}, barrier, {}, {});
    }

    // Like recordUniformUpdate, for data of any size (a multiple of 4) and for storage buffers. access: how the readers
    // read it. For small data only, because the command buffer keeps a copy.
    inline void recordBufferUpdate(const vk::CommandBuffer& cmd, vk::Buffer buffer, const void* data,
                                   vk::DeviceSize size, vk::PipelineStageFlags readers, vk::AccessFlags access)
    {
        if (size == 0) return;
        orderUploadsAfterReads(cmd, readers);

        const auto* bytes = static_cast<const std::byte*>(data);
        forEachUpdateChunk(size, [&](uint64_t offset, uint64_t count)
        {
            cmd.updateBuffer(buffer, offset, count, bytes + offset);
        });

        vk::BufferMemoryBarrier barrier{};
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = access;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = buffer;
        barrier.size = size;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, readers, {}, {}, barrier, {});
    }
}
