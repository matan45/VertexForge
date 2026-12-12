#pragma once

#include "GPUDrivenTypes.hpp"
#include "../../core/GraphicsConstants.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

// VK-1813: the GPU culling counters Debug > Culling Stats shows, read back without stalling the GPU. The main view
// copies its counters into a per-frame-slot buffer after the scene pass (CullingStatsReadback), and the copy is read
// once that slot's fence has been waited. Header-only and free of Vulkan calls so the CPU-only Tests project pins the
// layout, the aggregation and the slot latch (test_culling_stats_readback.cpp).
namespace render::gpudriven
{
    // The counters of the most recent completed main-view frame. `batches` holds only the per-frame fields the batch
    // draw counts produce (visibleObjects, drawCalls, objectsLOD0..3, culledBy*); totalObjects and totalInstances
    // are CPU-side and stay zero here.
    struct CullingStatsSnapshot
    {
        GPUDrivenStats batches{};
        MeshletCullingStats meshlets{};
        TerrainCullingStats terrain{};
    };

    // Byte layout of one readback slot: meshlet counters, terrain counters (all 64 bytes, heartbeat included), then
    // one BatchDrawStats per (batch, shader group) section.
    namespace cullingStatsSlot
    {
        constexpr std::size_t kMeshletOffset = 0;
        constexpr std::size_t kTerrainOffset = 32;
        constexpr std::size_t kBatchOffset = 96;
        constexpr std::size_t kMaxBatchSections = std::size_t{MAX_BATCH_COUNT} * MAX_SHADER_GROUPS;

        static_assert(kMeshletOffset + sizeof(MeshletCullingStats) <= kTerrainOffset);
        static_assert(kTerrainOffset % alignof(TerrainCullingStats) == 0);
        static_assert(kTerrainOffset + sizeof(TerrainCullingStats) <= kBatchOffset);
        static_assert(kBatchOffset % alignof(BatchDrawStats) == 0);
        // vkCmdFillBuffer (an absent source is recorded as zeros) needs offsets and sizes that are multiples of 4.
        static_assert(kTerrainOffset % 4 == 0 && kBatchOffset % 4 == 0);
        static_assert(sizeof(MeshletCullingStats) % 4 == 0 && sizeof(TerrainCullingStats) % 4 == 0);
        static_assert(sizeof(BatchDrawStats) % 4 == 0);

        // Bytes one slot needs for `batchBytes` of batch draw counts.
        [[nodiscard]] constexpr std::size_t slotBytes(std::size_t batchBytes) noexcept
        {
            return kBatchOffset + batchBytes;
        }
    }

    // The per-frame totals of the batch draw counts, exactly as IndirectBatchManager::readBackAggregatedStats summed
    // them before VK-1813: a section with at least one draw is one draw call.
    [[nodiscard]] constexpr GPUDrivenStats aggregateBatchDrawStats(std::span<const BatchDrawStats> sections) noexcept
    {
        GPUDrivenStats aggregated{};
        for (const BatchDrawStats& section : sections)
        {
            if (section.drawCount > 0)
            {
                aggregated.drawCalls++;
            }
            aggregated.visibleObjects += section.drawCount;
            aggregated.objectsLOD0 += section.lodCount0;
            aggregated.objectsLOD1 += section.lodCount1;
            aggregated.objectsLOD2 += section.lodCount2;
            aggregated.objectsLOD3 += section.lodCount3;
            aggregated.culledByFrustum += section.culledByFrustum;
            aggregated.culledByOcclusion += section.culledByOcclusion;
            aggregated.culledByDistance += section.culledByDistance;
        }
        return aggregated;
    }

    // Which slot holds a completed copy newer than the one published. Slots follow the swapchain image index
    // (imageIndex % MAX_FRAMES_IN_FLIGHT), so with three swapchain images consecutive frames can reuse a slot
    // (0, 1, 0, 0, 1): every recorded copy gets a serial, and a completed copy is published only when it is newer
    // than the published one, so the counters never step back to an older frame. Used by the one thread that
    // records the copies and waits the fences (OffScreenViewPort::render), so it needs no lock.
    class CullingStatsSlotLatch
    {
    public:
        static constexpr uint32_t kSlotCount = core::MAX_FRAMES_IN_FLIGHT;

        // A copy into `slot` was recorded. Returns its serial, or 0 for a slot out of range.
        uint64_t onRecorded(uint32_t slot) noexcept
        {
            if (slot >= kSlotCount)
            {
                return 0;
            }
            recorded[slot] = ++lastRecorded;
            return recorded[slot];
        }

        // The fence of `slot` was waited, so the copy recorded there (if any) has completed. True when that copy is
        // newer than the one published last: the caller publishes it. Either way the slot holds nothing afterwards.
        bool onFenceWaited(uint32_t slot) noexcept
        {
            if (slot >= kSlotCount)
            {
                return false;
            }
            const uint64_t serial = std::exchange(recorded[slot], uint64_t{0});
            if (serial == 0 || serial <= published)
            {
                return false;
            }
            published = serial;
            return true;
        }

        [[nodiscard]] uint64_t publishedSerial() const noexcept { return published; }

    private:
        std::array<uint64_t, kSlotCount> recorded{}; // 0 = no copy recorded since the slot's fence was waited
        uint64_t lastRecorded = 0;
        uint64_t published = 0;
    };
}
