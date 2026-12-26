#pragma once
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>

namespace render::preview
{
    // VK-1906: every slot of a preview draws into the preview's ONE depth-stencil image, and render() waits only
    // for its own slot. This orders the depth and stencil accesses of the previous passes, earlier submits to the
    // queue included, before the next pass. The image keeps its layout.
    inline void orderDepthStencilPasses(vk::CommandBuffer commandBuffer)
    {
        vk::MemoryBarrier2 barrier{};
        barrier.srcStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                               vk::PipelineStageFlagBits2::eLateFragmentTests;
        barrier.srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        barrier.dstStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                               vk::PipelineStageFlagBits2::eLateFragmentTests;
        barrier.dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                vk::AccessFlagBits2::eDepthStencilAttachmentWrite;

        vk::DependencyInfo dependency{};
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &barrier;
        commandBuffer.pipelineBarrier2KHR(dependency);
    }
}
