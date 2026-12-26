#pragma once
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>
#include "GraphicsConstants.hpp"
#include "AsyncComputeSync.hpp"
#include <array>

namespace core
{
    class Device;

    // Manages async compute queue submission with timeline semaphore synchronization.
    //
    // VK-1905: the async passes (light culling, grass, GI probes, atmosphere, clouds, VFX) overwrite the single copy
    // of what the scene passes read. So the two queues wait for each other:
    //  - the compute work waits on graphicsTimeline for the scene part of the previous frame. The rest of that frame
    //    (upscaling, post-processing, UI) reads none of it and overlaps with the compute work;
    //  - the scene part of this frame waits on computeTimeline.
    // Used by the thread that renders; waitIdle() by whoever stopped that thread.
    class AsyncComputeManager
    {
    private:
        Device& device;

        struct FrameResources
        {
            vk::UniqueCommandPool commandPool;
            vk::UniqueCommandBuffer commandBuffer;
            vk::Fence fence{nullptr}; // CPU fence to ensure buffer is not in-flight before reset
        };
        std::array<FrameResources, MAX_FRAMES_IN_FLIGHT> frames;

        vk::Semaphore computeTimeline{nullptr};
        vk::Semaphore graphicsTimeline{nullptr};
        TimelineCounter computeValues;
        TimelineCounter graphicsValues;

        bool enabled = false;

    public:
        explicit AsyncComputeManager(Device& device);
        ~AsyncComputeManager() = default;

        void init();
        void cleanUp();

        bool isEnabled() const { return enabled; }

        // Begin recording async compute commands for this frame.
        // Waits on the per-frame fence to ensure the previous use of this slot is complete.
        vk::CommandBuffer beginFrame(uint32_t frameIndex);

        // Ends the recording and submits it behind the last submitted graphicsTimeline value.
        void submitComputeWork(uint32_t frameIndex);

        // A view (render texture, probe face) was submitted since the previous frame's scene part, and it reads the
        // same buffers. Makes the next compute submit wait for it too.
        void signalAfterEarlierViews();

        // For the submit that holds the scene part: it signals the next value, and reports it once it was submitted.
        vk::Semaphore getGraphicsTimelineSemaphore() const { return graphicsTimeline; }
        uint64_t getNextGraphicsValue() const { return graphicsValues.next(); }
        void onGraphicsSubmitted(uint64_t value) { graphicsValues.commit(value); }

        // Get sync info for graphics submit (waits on async compute completion)
        vk::Semaphore getComputeTimelineSemaphore() const { return computeTimeline; }
        uint64_t getComputeWaitValue() const { return computeValues.submitted(); }

        // Wait for all submitted async compute and scene work from CPU (used during resize/cleanup)
        void waitIdle();

    private:
        vk::Semaphore createTimeline() const;
    };
}
