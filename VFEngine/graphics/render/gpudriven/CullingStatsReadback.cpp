#include "CullingStatsReadback.hpp"
#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>

// Windows defines MemoryBarrier as a macro - undefine it to use vk::MemoryBarrier
#ifdef MemoryBarrier
#undef MemoryBarrier
#endif

namespace render::gpudriven
{
    CullingStatsReadback::CullingStatsReadback(core::Device& device)
        : device(device)
    {
    }

    CullingStatsReadback::~CullingStatsReadback()
    {
        cleanup();
    }

    bool CullingStatsReadback::init(vk::DeviceSize batchBytes)
    {
        cleanup();

        batchCapacity = std::min<vk::DeviceSize>(batchBytes,
                                                 cullingStatsSlot::kMaxBatchSections * sizeof(BatchDrawStats));
        const vk::DeviceSize slotSize = cullingStatsSlot::slotBytes(batchCapacity);

        try
        {
            for (Slot& slot : slots)
            {
                core::BufferInfoRequest request(device.getLogicalDevice(), device.getPhysicalDevice());
                request.size = slotSize;
                request.usage = vk::BufferUsageFlagBits::eTransferDst;
                request.properties = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
                core::BufferUtilities::createBuffer(request, slot.buffer, slot.allocation, device.getMemoryManager());

                if (!slot.allocation.mappedPtr)
                {
                    vfLogError("CullingStatsReadback: readback buffer is not host-mapped; culling stats stay at zero");
                    cleanup();
                    return false;
                }
                std::memset(slot.allocation.mappedPtr, 0, static_cast<size_t>(slotSize));
            }
        }
        catch (const vk::SystemError& e)
        {
            vfLogError("CullingStatsReadback: failed to create the readback buffers - {}", e.what());
            cleanup();
            return false;
        }

        return true;
    }

    void CullingStatsReadback::cleanup()
    {
        const bool anyBuffer = std::any_of(slots.begin(), slots.end(), [](const Slot& slot)
        {
            return slot.buffer || slot.allocation.isValid();
        });
        if (anyBuffer)
        {
            // Normally already idle (GPUDrivenRenderer::cleanup waits first); never reached per frame.
            device.getLogicalDevice().waitIdle();
            for (Slot& slot : slots)
            {
                if (slot.buffer || slot.allocation.isValid())
                {
                    core::BufferUtilities::destroyBuffer(device.getLogicalDevice(), slot.buffer, slot.allocation,
                                                         device.getMemoryManager());
                }
                slot = {};
            }
        }

        batchCapacity = 0;
        latch = {};
        std::lock_guard lock(publishedMutex);
        published = {};
    }

    void CullingStatsReadback::record(vk::CommandBuffer cmd, uint32_t slot, const CullingStatsSources& sources)
    {
        if (slot >= slots.size() || !slots[slot].buffer)
            return;
        const vk::Buffer destination = slots[slot].buffer;

        // Every counter written earlier in the queue is complete and visible before the copy reads it: the task
        // stages' meshlet and terrain atomics, and the cull compute's batch draw counts. The task stage needs the
        // mesh shader feature, so it is named only when one of its buffers exists.
        vk::PipelineStageFlags writerStages = vk::PipelineStageFlagBits::eComputeShader;
        if (sources.meshletStats || sources.terrainStats)
            writerStages |= vk::PipelineStageFlagBits::eTaskShaderEXT;

        vk::MemoryBarrier toCopy{};
        toCopy.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
        toCopy.dstAccessMask = vk::AccessFlagBits::eTransferRead;
        cmd.pipelineBarrier(writerStages, vk::PipelineStageFlagBits::eTransfer, {}, toCopy, {}, {});

        // A missing source reads as zeros, as the old readback returned for a missing pipeline.
        const auto copyOrZero = [&](vk::Buffer source, vk::DeviceSize sourceBytes, vk::DeviceSize offset,
                                    vk::DeviceSize bytes)
        {
            if (bytes == 0)
                return;
            const vk::DeviceSize copied = source ? std::min(sourceBytes, bytes) : 0;
            if (copied > 0)
            {
                const vk::BufferCopy region{0, offset, copied};
                cmd.copyBuffer(source, destination, region);
            }
            if (copied < bytes)
                cmd.fillBuffer(destination, offset + copied, bytes - copied, 0);
        };
        copyOrZero(sources.meshletStats, sizeof(MeshletCullingStats), cullingStatsSlot::kMeshletOffset,
                   sizeof(MeshletCullingStats));
        copyOrZero(sources.terrainStats, sizeof(TerrainCullingStats), cullingStatsSlot::kTerrainOffset,
                   sizeof(TerrainCullingStats));
        copyOrZero(sources.batchDrawStats, sources.batchDrawStatsBytes, cullingStatsSlot::kBatchOffset, batchCapacity);

        // A fence wait alone does not make device writes visible to the host. The destination stages also hold
        // every later command until the copy has read the counters, so the next frame's clears (resetStats,
        // resetAllBatches) and atomics, and a render-texture view's terrain atomics, never overwrite them first.
        vk::BufferMemoryBarrier toHost{};
        toHost.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        toHost.dstAccessMask = vk::AccessFlagBits::eHostRead;
        toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toHost.buffer = destination;
        toHost.offset = 0;
        toHost.size = VK_WHOLE_SIZE;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                            vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost,
                            {}, {}, toHost, {});

        latch.onRecorded(slot);
    }

    void CullingStatsReadback::onFenceWaited(uint32_t slot)
    {
        if (!latch.onFenceWaited(slot))
            return;

        const void* mapped = slots[slot].allocation.mappedPtr;
        if (!mapped)
            return;
        const auto* bytes = static_cast<const std::byte*>(mapped);

        CullingStatsSnapshot snapshot{};
        std::memcpy(&snapshot.meshlets, bytes + cullingStatsSlot::kMeshletOffset, sizeof(MeshletCullingStats));
        std::memcpy(&snapshot.terrain, bytes + cullingStatsSlot::kTerrainOffset, sizeof(TerrainCullingStats));

        std::array<BatchDrawStats, cullingStatsSlot::kMaxBatchSections> sections{};
        const std::size_t sectionCount = static_cast<std::size_t>(batchCapacity / sizeof(BatchDrawStats));
        std::memcpy(sections.data(), bytes + cullingStatsSlot::kBatchOffset, sectionCount * sizeof(BatchDrawStats));
        snapshot.batches = aggregateBatchDrawStats(std::span<const BatchDrawStats>(sections.data(), sectionCount));

        std::lock_guard lock(publishedMutex);
        published = snapshot;
    }

    CullingStatsSnapshot CullingStatsReadback::latest() const
    {
        std::lock_guard lock(publishedMutex);
        return published;
    }
}
