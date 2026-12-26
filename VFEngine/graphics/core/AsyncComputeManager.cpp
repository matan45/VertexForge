#include "AsyncComputeManager.hpp"
#include "Device.hpp"
#include "print/Log.hpp"
#include <mutex>

namespace core
{
    AsyncComputeManager::AsyncComputeManager(Device& device)
        : device{device}
    {
    }

    void AsyncComputeManager::init()
    {
        const auto& indices = device.getQueueFamilyIndices();
        if (!asyncComputeAllowed(device.hasAsyncComputeQueue(), indices.hasDedicatedComputeFamily()))
        {
            vfLogInfo("Async compute disabled: {}", device.hasAsyncComputeQueue()
                          ? "the compute queue is in another queue family"
                          : "no async compute queue available");
            enabled = false;
            return;
        }

        uint32_t computeQueueFamily = indices.asyncComputeFamily.value();

        // Create per-frame command pools, buffers, and fences
        for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; i++)
        {
            vk::CommandPoolCreateInfo poolInfo{};
            poolInfo.queueFamilyIndex = computeQueueFamily;
            poolInfo.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer |
                             vk::CommandPoolCreateFlagBits::eTransient;

            try
            {
                frames[i].commandPool = device.getLogicalDevice().createCommandPoolUnique(poolInfo);
            }
            catch (const vk::SystemError& err)
            {
                vfLogError("Failed to create async compute command pool: {}", err.what());
                cleanUp();
                return;
            }

            vk::CommandBufferAllocateInfo allocInfo{};
            allocInfo.commandPool = frames[i].commandPool.get();
            allocInfo.level = vk::CommandBufferLevel::ePrimary;
            allocInfo.commandBufferCount = 1;

            try
            {
                auto buffers = device.getLogicalDevice().allocateCommandBuffersUnique(allocInfo);
                frames[i].commandBuffer = std::move(buffers[0]);
            }
            catch (const vk::SystemError& err)
            {
                vfLogError("Failed to allocate async compute command buffer: {}", err.what());
                cleanUp();
                return;
            }

            // Per-frame fence (signaled initially so first beginFrame doesn't block)
            try
            {
                vk::FenceCreateInfo fenceInfo{vk::FenceCreateFlagBits::eSignaled};
                frames[i].fence = device.getLogicalDevice().createFence(fenceInfo);
            }
            catch (const vk::SystemError& err)
            {
                vfLogError("Failed to create async compute fence: {}", err.what());
                cleanUp();
                return;
            }
        }

        try
        {
            computeTimeline = createTimeline();
            graphicsTimeline = createTimeline();
        }
        catch (const vk::SystemError& err)
        {
            vfLogError("Failed to create timeline semaphore: {}", err.what());
            cleanUp();
            return;
        }

        enabled = true;
        vfLogInfo("Async compute manager initialized (queue family={})", computeQueueFamily);
    }

    void AsyncComputeManager::cleanUp()
    {
        // Always clean up any resources that were created, even if init failed partway
        waitIdle();

        for (auto& frame : frames)
        {
            frame.commandBuffer.reset();
            frame.commandPool.reset();
            if (frame.fence)
            {
                device.getLogicalDevice().destroyFence(frame.fence);
                frame.fence = nullptr;
            }
        }

        for (vk::Semaphore* timeline : {&computeTimeline, &graphicsTimeline})
        {
            if (*timeline)
            {
                device.getLogicalDevice().destroySemaphore(*timeline);
                *timeline = nullptr;
            }
        }
        computeValues = {};
        graphicsValues = {};

        enabled = false;
    }

    vk::Semaphore AsyncComputeManager::createTimeline() const
    {
        vk::SemaphoreTypeCreateInfo timelineCreateInfo{};
        timelineCreateInfo.semaphoreType = vk::SemaphoreType::eTimeline;
        timelineCreateInfo.initialValue = 0;

        vk::SemaphoreCreateInfo semaphoreInfo{};
        semaphoreInfo.pNext = &timelineCreateInfo;
        return device.getLogicalDevice().createSemaphore(semaphoreInfo);
    }

    vk::CommandBuffer AsyncComputeManager::beginFrame(uint32_t frameIndex)
    {
        if (!enabled) return nullptr;

        uint32_t fi = frameIndex % MAX_FRAMES_IN_FLIGHT;
        auto& frame = frames[fi];

        // Wait for the GPU to finish with this frame slot's command buffer
        // before resetting it (prevents corrupting a buffer still in flight)
        static_cast<void>(device.getLogicalDevice().waitForFences(1, &frame.fence, VK_TRUE, UINT64_MAX));
        static_cast<void>(device.getLogicalDevice().resetFences(1, &frame.fence));

        frame.commandBuffer->reset(vk::CommandBufferResetFlagBits::eReleaseResources);

        vk::CommandBufferBeginInfo beginInfo{};
        beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
        frame.commandBuffer->begin(beginInfo);

        return frame.commandBuffer.get();
    }

    void AsyncComputeManager::submitComputeWork(uint32_t frameIndex)
    {
        if (!enabled) return;

        uint32_t fi = frameIndex % MAX_FRAMES_IN_FLIGHT;
        auto& frame = frames[fi];
        frame.commandBuffer->end();

        // The previous scene part still reads what this work overwrites. All commands wait: transfers, compute and ray
        // queries touch those resources, and none of them could start earlier.
        const uint64_t waitValue = graphicsValues.submitted();
        const vk::PipelineStageFlags waitStage = vk::PipelineStageFlagBits::eAllCommands;
        const uint64_t signalValue = computeValues.next();

        vk::TimelineSemaphoreSubmitInfo timelineInfo{};
        timelineInfo.waitSemaphoreValueCount = 1;
        timelineInfo.pWaitSemaphoreValues = &waitValue;
        timelineInfo.signalSemaphoreValueCount = 1;
        timelineInfo.pSignalSemaphoreValues = &signalValue;

        vk::SubmitInfo submitInfo{};
        submitInfo.pNext = &timelineInfo;
        submitInfo.waitSemaphoreCount = 1;
        submitInfo.pWaitSemaphores = &graphicsTimeline;
        submitInfo.pWaitDstStageMask = &waitStage;
        submitInfo.commandBufferCount = 1;
        vk::CommandBuffer cmd = frame.commandBuffer.get();
        submitInfo.pCommandBuffers = &cmd;
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = &computeTimeline;

        // Submit with per-frame fence — beginFrame waits on this before resetting the buffer.
        {
            std::lock_guard lock(device.getGraphicsQueueMutex());
            device.getAsyncComputeQueue().submit(submitInfo, frame.fence);
        }
        computeValues.commit(signalValue);
    }

    void AsyncComputeManager::signalAfterEarlierViews()
    {
        if (!enabled) return;

        // An empty batch: its signal waits for every command submitted to the graphics queue before it.
        const uint64_t signalValue = graphicsValues.next();

        vk::TimelineSemaphoreSubmitInfo timelineInfo{};
        timelineInfo.signalSemaphoreValueCount = 1;
        timelineInfo.pSignalSemaphoreValues = &signalValue;

        vk::SubmitInfo submitInfo{};
        submitInfo.pNext = &timelineInfo;
        submitInfo.signalSemaphoreCount = 1;
        submitInfo.pSignalSemaphores = &graphicsTimeline;

        device.submitGraphics(submitInfo);
        graphicsValues.commit(signalValue);
    }

    void AsyncComputeManager::waitIdle()
    {
        if (!computeTimeline || !graphicsTimeline) return;

        const std::array<vk::Semaphore, 2> timelines = {computeTimeline, graphicsTimeline};
        const std::array<uint64_t, 2> values = {computeValues.submitted(), graphicsValues.submitted()};

        vk::SemaphoreWaitInfo waitInfo{};
        waitInfo.semaphoreCount = static_cast<uint32_t>(timelines.size());
        waitInfo.pSemaphores = timelines.data();
        waitInfo.pValues = values.data();

        static_cast<void>(device.getLogicalDevice().waitSemaphores(waitInfo, UINT64_MAX));
    }
}
