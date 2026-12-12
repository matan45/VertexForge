#pragma once

#include "CullingStatsSnapshot.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <array>
#include <mutex>

namespace core
{
    class Device;
}

namespace render::gpudriven
{
    // The buffers one copy reads. A null buffer is recorded as zeros (no terrain pipeline, for example).
    struct CullingStatsSources
    {
        vk::Buffer meshletStats;                // MeshletCullingStats (MeshShaderPipeline)
        vk::Buffer terrainStats;                // TerrainCullingStats (TerrainMeshShaderPipeline)
        vk::Buffer batchDrawStats;              // one BatchDrawStats per section (IndirectBatchManager)
        vk::DeviceSize batchDrawStatsBytes = 0;
    };

    // VK-1813: reads the GPU culling counters back without waiting for the GPU. Owned by GPUDrivenRenderer.
    // Before, every Culling Stats poll (and the status bar's, four times a second) waited for the device to go idle
    // three times. Now the main view copies the counters into the buffer of its frame slot after the scene pass
    // (record), and the copy is moved to the CPU when that slot's fence has been waited (onFenceWaited), on the
    // thread that renders the view. The main thread reads the published counters (latest) under a lock: they are
    // those of the most recent completed main-view frame.
    class CullingStatsReadback
    {
    public:
        explicit CullingStatsReadback(core::Device& device);
        ~CullingStatsReadback();

        CullingStatsReadback(const CullingStatsReadback&) = delete;
        CullingStatsReadback& operator=(const CullingStatsReadback&) = delete;

        // One host-visible buffer per frame slot, for `batchBytes` of batch draw counts (fixed for the renderer's
        // lifetime: IndirectBatchManager::init allocates once). False when an allocation failed.
        bool init(vk::DeviceSize batchBytes);
        // The device must be idle.
        void cleanup();

        // Main view only, after the scene pass, outside any render pass, in the command buffer submitted with the
        // fence of `slot` (imageIndex % MAX_FRAMES_IN_FLIGHT).
        void record(vk::CommandBuffer cmd, uint32_t slot, const CullingStatsSources& sources);
        // Right after the fence of `slot` was waited: publishes the copy recorded there when it is the newest.
        void onFenceWaited(uint32_t slot);

        // Any thread.
        [[nodiscard]] CullingStatsSnapshot latest() const;

    private:
        struct Slot
        {
            vk::Buffer buffer;
            core::VulkanAllocation allocation;
        };

        core::Device& device;
        std::array<Slot, CullingStatsSlotLatch::kSlotCount> slots{};
        vk::DeviceSize batchCapacity = 0; // bytes of batch draw counts each slot holds
        CullingStatsSlotLatch latch;      // the recording thread only

        mutable std::mutex publishedMutex;
        CullingStatsSnapshot published{};
    };
}
