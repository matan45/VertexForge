#include "GPUVFXBufferManager.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/BufferUtilities.hpp"
#include "print/Log.hpp"
#include <utility>

namespace render::vfx
{
    void GPUVFXBufferManager::updateEmitterConfig(uint32_t emitterIndex, const GPUEmitterConfig& config)
    {
        if (!initialized || emitterIndex >= maxEmitters)
        {
            if (initialized)
                vfLogWarning("GPUVFXBufferManager::updateEmitterConfig: invalid emitterIndex {}", emitterIndex);
            return;
        }

        static_cast<GPUEmitterConfig*>(configContents.data())[emitterIndex] = config;
        configContents.markChanged(emitterIndex * sizeof(GPUEmitterConfig), sizeof(GPUEmitterConfig));
    }

    void GPUVFXBufferManager::updateEmitterDrawIndexCount(uint32_t emitterIndex, uint32_t indexCount)
    {
        if (!initialized || emitterIndex >= maxEmitters)
        {
            if (initialized)
                vfLogWarning("GPUVFXBufferManager::updateEmitterDrawIndexCount: invalid emitterIndex {}", emitterIndex);
            return;
        }

        void* configMapped = configContents.data();
        static_cast<GPUEmitterConfig*>(configMapped)[emitterIndex].drawIndexCount = indexCount;
        configContents.markChanged(emitterIndex * sizeof(GPUEmitterConfig), sizeof(GPUEmitterConfig));
        changedIndexCounts.insert(emitterIndex);
    }

    void GPUVFXBufferManager::updateEmitterState(uint32_t emitterIndex, const GPUEmitterState& state)
    {
        if (!initialized || emitterIndex >= maxEmitters)
        {
            if (initialized)
                vfLogWarning("GPUVFXBufferManager::updateEmitterState: invalid emitterIndex {}", emitterIndex);
            return;
        }

        static_cast<GPUEmitterState*>(stateContents.data())[emitterIndex] = state;
        stateContents.markChanged(emitterIndex * sizeof(GPUEmitterState), sizeof(GPUEmitterState));
    }

    void GPUVFXBufferManager::updateEmitterLUT(uint32_t emitterIndex, const std::vector<glm::vec4>& lutData)
    {
        if (!initialized || emitterIndex >= maxEmitters)
        {
            if (initialized)
                vfLogWarning("GPUVFXBufferManager::updateEmitterLUT: invalid emitterIndex {}", emitterIndex);
            return;
        }

        constexpr uint32_t entriesPerEmitter = GPUVFXConstants::LUT_CHANNELS * GPUVFXConstants::LUT_RESOLUTION;
        uint32_t offset = emitterIndex * entriesPerEmitter;
        uint32_t copyCount = std::min(static_cast<uint32_t>(lutData.size()), entriesPerEmitter);

        auto* dst = static_cast<glm::vec4*>(lutContents.data()) + offset;
        std::memcpy(dst, lutData.data(), copyCount * sizeof(glm::vec4));
        lutContents.markChanged(offset * sizeof(glm::vec4), copyCount * sizeof(glm::vec4));
    }

    void GPUVFXBufferManager::updateSceneColliders(const std::vector<GPUCollider>& colliders, uint32_t count)
    {
        if (!initialized)
        {
            return;
        }

        uint32_t copyCount = std::min(count, GPUVFXConstants::MAX_SCENE_COLLIDERS);
        if (copyCount > 0)
        {
            std::memcpy(colliderContents.data(), colliders.data(), copyCount * sizeof(GPUCollider));
        }

        if (copyCount < GPUVFXConstants::MAX_SCENE_COLLIDERS)
        {
            auto* dst = static_cast<uint8_t*>(colliderContents.data()) + copyCount * sizeof(GPUCollider);
            std::memset(dst, 0, (GPUVFXConstants::MAX_SCENE_COLLIDERS - copyCount) * sizeof(GPUCollider));
        }
        colliderContents.markChanged(0, getColliderBufferSize());
    }

    void GPUVFXBufferManager::updateTerrainHeightfield(const GPUTerrainHeightfield& header,
                                                        const float* heights, uint32_t heightCount)
    {
        if (!initialized)
        {
            return;
        }

        std::memcpy(terrainContents.data(), &header, sizeof(GPUTerrainHeightfield));
        size_t changedBytes = sizeof(GPUTerrainHeightfield);

        if (heights && heightCount > 0)
        {
            uint32_t maxHeights = (GPUVFXConstants::MAX_TERRAIN_HEIGHTFIELD_BYTES -
                                   static_cast<uint32_t>(sizeof(GPUTerrainHeightfield))) / sizeof(float);
            uint32_t copyCount = std::min(heightCount, maxHeights);
            auto* dst = static_cast<uint8_t*>(terrainContents.data()) + sizeof(GPUTerrainHeightfield);
            std::memcpy(dst, heights, copyCount * sizeof(float));
            changedBytes += copyCount * sizeof(float);
        }
        terrainContents.markChanged(0, changedBytes);
    }

    void GPUVFXBufferManager::clearTerrainHeightfield()
    {
        if (!initialized)
        {
            return;
        }

        static_cast<GPUTerrainHeightfield*>(terrainContents.data())->enabled = 0;
        terrainContents.markChanged(0, sizeof(GPUTerrainHeightfield));
    }

    void GPUVFXBufferManager::beginRecord()
    {
        // At most one other frame is still in flight, and it reads the other copies: this frame's were last used by
        // the frame before that one, whose fence the render thread has waited for.
        currentFrameIndex = (currentFrameIndex + 1) % core::MAX_FRAMES_IN_FLIGHT;

        const auto flushInto = [this](VFXPerFrameContents& contents, const core::VulkanAllocation& copies,
                                      vk::DeviceSize copySize)
        {
            contents.flush(currentFrameIndex, static_cast<std::byte*>(copies.mappedPtr) + currentFrameIndex * copySize);
        };
        flushInto(configContents, configAllocation, getConfigBufferSize());
        flushInto(lutContents, lutAllocation, getLUTBufferSize());
        flushInto(colliderContents, colliderAllocation, getColliderBufferSize());
        flushInto(terrainContents, terrainAllocation, getTerrainBufferSize());
        stateContents.flush(currentFrameIndex, stateStagingMapped[currentFrameIndex]);
        spawnRequestContents.flush(currentFrameIndex, spawnRequestStagingMapped[currentFrameIndex]);

        collectFinishedEvents();

        simulating = tickPending;
        tickPending = false;
        if (simulating)
        {
            changedIndexCounts.clear(); // the dispatches write whole new draw commands
        }
    }

    void GPUVFXBufferManager::resetActiveCount(vk::CommandBuffer cmd, uint32_t emitterIndex)
    {
        if (!initialized || emitterIndex >= maxEmitters)
        {
            return;
        }

        vk::DeviceSize stateOffset = static_cast<vk::DeviceSize>(emitterIndex) * sizeof(GPUEmitterState);
        vk::DeviceSize activeCountOffset = stateOffset + offsetof(GPUEmitterState, activeCount);

        cmd.fillBuffer(stateBuffer, activeCountOffset, sizeof(uint32_t), 0);

        vk::DeviceSize spawnCounterOffset = stateOffset + offsetof(GPUEmitterState, spawnCounter);
        cmd.fillBuffer(stateBuffer, spawnCounterOffset, sizeof(uint32_t), 0);
    }

    void GPUVFXBufferManager::resetAllActiveCounts(vk::CommandBuffer cmd)
    {
        if (!initialized)
        {
            return;
        }

        for (uint32_t i = 0; i < maxEmitters; ++i)
        {
            if (emitterSlots[i])
            {
                resetActiveCount(cmd, i);
            }
        }
    }

    void GPUVFXBufferManager::uploadStateBuffer(vk::CommandBuffer cmd)
    {
        if (!initialized || !stateBuffer)
        {
            return;
        }

        beginRecord();

        // Without a tick the last one must not run again. An emitter with maxParticles 0 simulates nothing: its
        // particles and its draw command stay as they are, and the next tick's upload brings its state back.
        if (!simulating)
        {
            cmd.fillBuffer(stateBuffer, 0, getStateBufferSize(), 0);
            return;
        }

        vk::BufferCopy copyRegion{};
        copyRegion.srcOffset = 0;
        copyRegion.dstOffset = 0;
        copyRegion.size = getStateBufferSize();

        cmd.copyBuffer(stateStagingBuffers[currentFrameIndex], stateBuffer, copyRegion);
    }

    GPUVFXSpawnRequest* GPUVFXBufferManager::mapSpawnRequestStaging()
    {
        if (!initialized)
        {
            return nullptr;
        }

        spawnRequestContents.markChanged(0, getSpawnRequestBufferSize());
        return static_cast<GPUVFXSpawnRequest*>(spawnRequestContents.data());
    }

    void GPUVFXBufferManager::uploadSpawnRequestBuffer(vk::CommandBuffer cmd)
    {
        if (!initialized || !spawnRequestStagingBuffers[currentFrameIndex] || !spawnRequestBuffer)
        {
            return;
        }

        vk::BufferCopy copyRegion{};
        copyRegion.srcOffset = 0;
        copyRegion.dstOffset = 0;
        copyRegion.size = getSpawnRequestBufferSize();

        cmd.copyBuffer(spawnRequestStagingBuffers[currentFrameIndex], spawnRequestBuffer, copyRegion);
    }

    void GPUVFXBufferManager::clearDrawCommands(vk::CommandBuffer cmd)
    {
        if (!initialized || !drawCommandBuffer)
        {
            return;
        }

        cmd.fillBuffer(drawCommandBuffer, 0, getDrawCommandBufferSize(), 0);
    }

    void GPUVFXBufferManager::clearDrawCommand(vk::CommandBuffer cmd, uint32_t emitterIndex)
    {
        if (!initialized || !drawCommandBuffer || emitterIndex >= maxEmitters)
        {
            return;
        }

        // sizeof(VFXDrawIndirectCommand) (20 bytes) is a multiple of 4, so both the offset
        // and size satisfy vkCmdFillBuffer's 4-byte alignment requirement.
        const vk::DeviceSize commandOffset = static_cast<vk::DeviceSize>(emitterIndex) * sizeof(VFXDrawIndirectCommand);

        // Without a tick no dispatch writes the cleared command again: a reloaded mesh changes only its index count.
        if (!simulating && changedIndexCounts.erase(emitterIndex) > 0)
        {
            cmd.fillBuffer(drawCommandBuffer, commandOffset + offsetof(VFXDrawIndirectCommand, indexCount), sizeof(uint32_t),
                           static_cast<const GPUEmitterConfig*>(configContents.data())[emitterIndex].drawIndexCount);
            return;
        }

        cmd.fillBuffer(drawCommandBuffer, commandOffset, sizeof(VFXDrawIndirectCommand), 0);
    }

    void GPUVFXBufferManager::clearNewSlots(vk::CommandBuffer cmd, const std::unordered_set<uint32_t>& slots)
    {
        if (!initialized)
        {
            return;
        }

        // Zeroed particles are dead: the simulation and the draws skip a particle of size 0.
        if (!particleBufferCleared)
        {
            cmd.fillBuffer(particleBuffer, 0, getParticleBufferSize(), 0);
        }

        for (const uint32_t slot : slots)
        {
            // The range of a slot that was freed again may be part of another slot's by now.
            if (slot >= maxEmitters || !emitterSlots[slot])
            {
                continue;
            }

            if (particleBufferCleared)
            {
                cmd.fillBuffer(particleBuffer,
                               static_cast<vk::DeviceSize>(emitterParticleOffsets[slot]) * sizeof(GPUParticle),
                               static_cast<vk::DeviceSize>(emitterParticleCounts[slot]) * sizeof(GPUParticle), 0);
            }
            // The head counts the trail points written so far, so a cleared one leaves nothing of the old ring to draw.
            cmd.fillBuffer(ribbonHeadBuffer, static_cast<vk::DeviceSize>(slot) * sizeof(uint32_t), sizeof(uint32_t), 0);
        }

        particleBufferCleared = true;
    }

    void GPUVFXBufferManager::clearEventBuffer(vk::CommandBuffer cmd)
    {
        if (!initialized || !eventBuffer)
        {
            return;
        }

        cmd.fillBuffer(eventBuffer, 0, sizeof(uint32_t), 0);
    }

    void GPUVFXBufferManager::clearChildSpawnCounters(vk::CommandBuffer cmd, uint32_t writeHalf)
    {
        // Without a tick the frame number has not moved on: the write half still holds the requests of the last tick,
        // which the next one reads.
        if (!initialized || !childSpawnBuffer || !simulating)
        {
            return;
        }

        // Counters live at the head of the buffer as [half0: R uints][half1: R uints]. R*4 is a
        // multiple of 4, so both the offset and size satisfy vkCmdFillBuffer's alignment.
        const vk::DeviceSize halfCounters =
            static_cast<vk::DeviceSize>(::vfx::child::CHILD_MAX_REGIONS) * sizeof(uint32_t);

        if (!childSpawnCleared)
        {
            // First use: zero BOTH parity halves so frame 0's reader can't observe garbage counts.
            cmd.fillBuffer(childSpawnBuffer, 0, halfCounters * 2u, 0);
            childSpawnCleared = true;
            return;
        }

        // Reset only the write half; the read half holds last frame's finalized counts.
        cmd.fillBuffer(childSpawnBuffer, (writeHalf & 1u) * halfCounters, halfCounters, 0);
    }

    void GPUVFXBufferManager::copyEventBufferToReadback(vk::CommandBuffer cmd)
    {
        if (!initialized || !eventBuffer || !eventReadbackBuffers[currentFrameIndex])
        {
            return;
        }

        vk::BufferCopy copyRegion{};
        copyRegion.srcOffset = 0;
        copyRegion.dstOffset = 0;
        copyRegion.size = getEventBufferSize();
        cmd.copyBuffer(eventBuffer, eventReadbackBuffers[currentFrameIndex], copyRegion);

        // A fence makes the copy available, but not visible to the host.
        vk::BufferMemoryBarrier toHost{};
        toHost.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        toHost.dstAccessMask = vk::AccessFlagBits::eHostRead;
        toHost.buffer = eventReadbackBuffers[currentFrameIndex];
        toHost.offset = 0;
        toHost.size = VK_WHOLE_SIZE;
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, {}, {toHost}, {});

        eventReadbackTick[currentFrameIndex] = tickCount;
    }

    void GPUVFXBufferManager::collectFinishedEvents()
    {
        // Frames without a GPU emitter record nothing, so this copy may be old: its emitter slots may have had new
        // owners since (the renderer gives a slot away three ticks after its effect ended).
        if (tickCount - eventReadbackTick[currentFrameIndex] > core::MAX_FRAMES_IN_FLIGHT)
        {
            return;
        }

        auto* data = static_cast<const uint8_t*>(eventReadbackMapped[currentFrameIndex]);
        const uint32_t rawCount = *reinterpret_cast<const uint32_t*>(data);
        finishedRawEventCount = std::max(finishedRawEventCount, rawCount);

        const uint32_t eventCount = std::min(rawCount, GPUVFXConstants::MAX_VFX_EVENTS_PER_FRAME);
        if (eventCount == 0)
        {
            return;
        }

        // std430: events[] starts at offset 16 due to struct alignment padding
        constexpr size_t EVENT_DATA_OFFSET = 16;
        const size_t first = finishedEvents.size();
        finishedEvents.resize(first + eventCount);
        std::memcpy(finishedEvents.data() + first, data + EVENT_DATA_OFFSET, eventCount * sizeof(GPUVFXEvent));
    }

    std::vector<GPUVFXEvent> GPUVFXBufferManager::readbackEvents(uint32_t& outEventCount)
    {
        outEventCount = static_cast<uint32_t>(finishedEvents.size());
        lastRawEventCount = std::exchange(finishedRawEventCount, 0u);
        return std::exchange(finishedEvents, {});
    }

    GPUVFXBufferManager::EmitterAllocation GPUVFXBufferManager::allocateEmitter(uint32_t particleCount)
    {
        EmitterAllocation allocation{};
        allocation.emitterIndex = UINT32_MAX;

        if (!initialized)
        {
            vfLogError("GPUVFXBufferManager::allocateEmitter: Not initialized");
            return allocation;
        }

        uint32_t freeSlot = UINT32_MAX;
        for (uint32_t i = 0; i < maxEmitters; ++i)
        {
            if (!emitterSlots[i])
            {
                freeSlot = i;
                break;
            }
        }

        if (freeSlot == UINT32_MAX)
        {
            vfLogError("GPUVFXBufferManager::allocateEmitter: No free emitter slots");
            return allocation;
        }

        // Initialize free list if empty (first allocation after init)
        if (freeList.empty() && allocatedParticleCount == 0)
        {
            freeList.push_back({0, maxParticles});
        }

        // First-fit search in free list
        uint32_t bestIdx = UINT32_MAX;
        for (uint32_t i = 0; i < static_cast<uint32_t>(freeList.size()); ++i)
        {
            if (freeList[i].count >= particleCount)
            {
                bestIdx = i;
                break;
            }
        }

        if (bestIdx == UINT32_MAX)
        {
            vfLogError("GPUVFXBufferManager::allocateEmitter: No contiguous particle block of size {} available",
                        particleCount);
            return allocation;
        }

        uint32_t particleOffset = freeList[bestIdx].offset;

        // Split or consume the free block
        if (freeList[bestIdx].count == particleCount)
        {
            freeList.erase(freeList.begin() + bestIdx);
        }
        else
        {
            freeList[bestIdx].offset += particleCount;
            freeList[bestIdx].count -= particleCount;
        }

        allocation.emitterIndex = freeSlot;
        allocation.particleOffset = particleOffset;
        allocation.particleCount = particleCount;

        emitterSlots[freeSlot] = true;
        emitterParticleOffsets[freeSlot] = particleOffset;
        emitterParticleCounts[freeSlot] = particleCount;
        allocatedParticleCount += particleCount;
        activeEmitterCount++;

        return allocation;
    }

    void GPUVFXBufferManager::freeEmitter(uint32_t emitterIndex)
    {
        if (!initialized || emitterIndex >= maxEmitters || !emitterSlots[emitterIndex])
        {
            return;
        }

        uint32_t offset = emitterParticleOffsets[emitterIndex];
        uint32_t count = emitterParticleCounts[emitterIndex];

        emitterSlots[emitterIndex] = false;
        allocatedParticleCount -= count;
        activeEmitterCount--;

        // Insert free block in sorted order and coalesce adjacent blocks
        FreeBlock newBlock{offset, count};

        // Find insertion point (sorted by offset)
        auto insertIt = freeList.begin();
        while (insertIt != freeList.end() && insertIt->offset < offset)
        {
            ++insertIt;
        }

        insertIt = freeList.insert(insertIt, newBlock);

        // Coalesce with next block
        auto nextIt = insertIt + 1;
        if (nextIt != freeList.end() &&
            insertIt->offset + insertIt->count == nextIt->offset)
        {
            insertIt->count += nextIt->count;
            freeList.erase(nextIt);
        }

        // Coalesce with previous block
        if (insertIt != freeList.begin())
        {
            auto prevIt = insertIt - 1;
            if (prevIt->offset + prevIt->count == insertIt->offset)
            {
                prevIt->count += insertIt->count;
                freeList.erase(insertIt);
            }
        }
    }

    float GPUVFXBufferManager::getFragmentationPercent() const
    {
        if (freeList.empty() || allocatedParticleCount == 0)
        {
            return 0.0f;
        }

        uint32_t totalFree = 0;
        uint32_t largestFree = 0;
        for (const auto& block : freeList)
        {
            totalFree += block.count;
            if (block.count > largestFree)
            {
                largestFree = block.count;
            }
        }

        if (totalFree == 0)
        {
            return 0.0f;
        }

        // Fragmentation = 1 - (largestFreeBlock / totalFree)
        return (1.0f - static_cast<float>(largestFree) / static_cast<float>(totalFree)) * 100.0f;
    }
}
