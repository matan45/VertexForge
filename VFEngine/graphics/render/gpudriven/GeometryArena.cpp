#include "GeometryArena.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/Device.hpp"
#include "../../core/TransferManager.hpp"
#include "../../core/Utilities.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <exception>
#include <utility>

namespace render::gpudriven
{
    namespace
    {
        uint64_t toMB(uint32_t elements, uint32_t stride)
        {
            return static_cast<uint64_t>(elements) * stride / (1024 * 1024);
        }
    }

    void GeometryArena::init(core::Device& arenaDevice, core::TransferManager& arenaUploads, const Info& arenaInfo,
                             std::function<void()> replacedCallback)
    {
        cleanup();
        device = &arenaDevice;
        uploads = &arenaUploads;
        info = arenaInfo;
        onReplaced = std::move(replacedCallback);
        growthPause = {};
        growthFailureLogged = false;

        ranges.reset(std::max(1u, info.maxElements / startFraction), info.maxElements);
        createBuffer(ranges.getCapacity(), buffer, allocation);
    }

    void GeometryArena::cleanup()
    {
        if (!device) return;
        core::BufferUtilities::destroyBuffer(device->getLogicalDevice(), buffer, allocation, device->getMemoryManager());
        ranges.reset(0);
        device = nullptr;
        uploads = nullptr;
        onReplaced = nullptr;
    }

    uint32_t GeometryArena::allocate(uint32_t count)
    {
        const uint32_t offset = ranges.allocate(count);
        if (offset != FreeListAllocator::ALLOCATION_FAILED || !growFor(count)) return offset;
        return ranges.allocate(count);
    }

    void GeometryArena::createBuffer(uint32_t capacity, vk::Buffer& target, core::VulkanAllocation& targetAllocation) const
    {
        core::BufferInfoRequest request(device->getLogicalDevice(), device->getPhysicalDevice());
        request.size = static_cast<vk::DeviceSize>(capacity) * info.stride;
        request.usage = info.usage | vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst;
        request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
        core::BufferUtilities::createBuffer(request, target, targetAllocation, device->getMemoryManager());
    }

    bool GeometryArena::growFor(uint32_t count)
    {
        const uint32_t newCapacity = ranges.capacityFor(count);
        if (!device || newCapacity == 0) return false;
        if (!growthPause.mayTry(newCapacity, RefusalPause::Clock::now())) return false;

        vk::Buffer newBuffer;
        core::VulkanAllocation newAllocation;
        try
        {
            // First, so that a GPU without memory for it costs no wait.
            createBuffer(newCapacity, newBuffer, newAllocation);

            uploads->waitAll();             // they write into the old buffer
            device->waitRenderQueuesIdle(); // the frames in flight and the BLAS builds read it
            copyElementsTo(newBuffer);
        }
        catch (const std::exception& e)
        {
            core::BufferUtilities::destroyBuffer(device->getLogicalDevice(), newBuffer, newAllocation,
                                                 device->getMemoryManager());
            if (!growthFailureLogged)
            {
                vfLogWarning("GeometryArena: '{}' stays at {} MB, no {} MB for a larger buffer: {}", info.name,
                             toMB(ranges.getCapacity(), info.stride), toMB(newCapacity, info.stride), e.what());
            }
            growthFailureLogged = true;
            growthPause.refused(newCapacity, RefusalPause::Clock::now());
            return false;
        }

        core::BufferUtilities::destroyBuffer(device->getLogicalDevice(), buffer, allocation, device->getMemoryManager());
        buffer = newBuffer;
        allocation = newAllocation;
        vfLogInfo("GeometryArena: '{}' grew from {} to {} MB (at most {} MB)", info.name,
                  toMB(ranges.getCapacity(), info.stride), toMB(newCapacity, info.stride),
                  toMB(info.maxElements, info.stride));
        ranges.grow(newCapacity);
        growthFailureLogged = false;
        if (onReplaced) onReplaced();
        return true;
    }

    void GeometryArena::copyElementsTo(vk::Buffer target) const
    {
        const vk::DeviceSize size = static_cast<vk::DeviceSize>(ranges.getEnd()) * info.stride;
        if (size == 0) return;

        // A pool of its own: other threads record uploads from the staging pool.
        const vk::UniqueCommandPool pool = device->getLogicalDevice().createCommandPoolUnique(vk::CommandPoolCreateInfo{
            vk::CommandPoolCreateFlagBits::eTransient, device->getQueueFamilyIndices().graphicsAndComputeFamily.value()});
        const auto cmd = core::Utilities::beginSingleTimeCommands(device->getLogicalDevice(), pool.get());

        const vk::BufferMemoryBarrier uploaded{vk::AccessFlagBits::eMemoryWrite, vk::AccessFlagBits::eTransferRead,
                                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffer, 0, size};
        cmd->pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, {}, uploaded, {});

        cmd->copyBuffer(buffer, target, vk::BufferCopy{0, 0, size});

        const vk::BufferMemoryBarrier copied{vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eMemoryRead,
                                             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, target, 0, size};
        cmd->pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, {}, copied, {});

        // Not endSingleTimeCommands: it only logs a failed submit, and growFor would drop the elements with the old buffer.
        cmd->end();
        vk::SubmitInfo submit{};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd.get();
        device->submitGraphics(submit);
        device->waitGraphicsIdle();
    }
}
