#pragma once

#include "GPUVFXTypes.hpp"
#include "VFXPerFrameContents.hpp"
#include "vfx/VFXChildSpawn.hpp" // VK-1501: child-region capacities (single source of truth)
#include "../../../core/RenderManager.hpp"
#include "../../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <vector>
#include <array>
#include <unordered_set>

namespace core
{
    class Device;
}

namespace render::vfx
{
    class GPUVFXBufferManager
    {
    private:
        core::Device& device;

        vk::Buffer particleBuffer;
        core::VulkanAllocation particleAllocation;

        vk::Buffer configBuffer;
        core::VulkanAllocation configAllocation;
        VFXPerFrameContents configContents;

        vk::Buffer stateBuffer;
        core::VulkanAllocation stateAllocation;

        std::array<vk::Buffer, core::MAX_FRAMES_IN_FLIGHT> stateStagingBuffers{};
        std::array<core::VulkanAllocation, core::MAX_FRAMES_IN_FLIGHT> stateStagingAllocations{};
        std::array<void*, core::MAX_FRAMES_IN_FLIGHT> stateStagingMapped{};
        VFXPerFrameContents stateContents;

        vk::Buffer drawCommandBuffer;
        core::VulkanAllocation drawCommandAllocation;

        vk::Buffer lutBuffer;
        core::VulkanAllocation lutAllocation;
        VFXPerFrameContents lutContents;

        vk::Buffer ribbonRingBuffer;
        core::VulkanAllocation ribbonRingAllocation;
        vk::Buffer ribbonHeadBuffer;
        core::VulkanAllocation ribbonHeadAllocation;

        vk::Buffer eventBuffer;
        core::VulkanAllocation eventAllocation;
        std::array<vk::Buffer, core::MAX_FRAMES_IN_FLIGHT> eventReadbackBuffers{};
        std::array<core::VulkanAllocation, core::MAX_FRAMES_IN_FLIGHT> eventReadbackAllocations{};
        std::array<void*, core::MAX_FRAMES_IN_FLIGHT> eventReadbackMapped{};
        std::array<uint32_t, core::MAX_FRAMES_IN_FLIGHT> eventReadbackTick{}; // tickCount when each was recorded
        std::vector<GPUVFXEvent> finishedEvents; // of the frames the GPU has finished, for the next readbackEvents()
        uint32_t finishedRawEventCount = 0;

        vk::Buffer colliderBuffer;
        core::VulkanAllocation colliderAllocation;
        VFXPerFrameContents colliderContents;

        vk::Buffer terrainBuffer;
        core::VulkanAllocation terrainAllocation;
        VFXPerFrameContents terrainContents;

        vk::Buffer spawnRequestBuffer;
        core::VulkanAllocation spawnRequestAllocation;
        std::array<vk::Buffer, core::MAX_FRAMES_IN_FLIGHT> spawnRequestStagingBuffers{};
        std::array<core::VulkanAllocation, core::MAX_FRAMES_IN_FLIGHT> spawnRequestStagingAllocations{};
        std::array<void*, core::MAX_FRAMES_IN_FLIGHT> spawnRequestStagingMapped{};
        VFXPerFrameContents spawnRequestContents;

        // VK-1501: GPU event->child request ring (binding 11). Single device-local, GPU-written
        // buffer (no staging), ping-ponged into two frame-parity halves internally.
        vk::Buffer childSpawnBuffer;
        core::VulkanAllocation childSpawnAllocation;

        uint32_t maxParticles = 0;
        uint32_t maxEmitters = 0;
        uint32_t currentFrameIndex = 0; // the copy of the frame being recorded; only beginRecord() changes it
        uint32_t tickCount = 0;         // simulation ticks so far
        bool tickPending = false;       // a tick that no recorded frame has simulated yet
        bool simulating = false;        // the frame being recorded simulates a tick
        std::unordered_set<uint32_t> changedIndexCounts; // slots whose mesh was reloaded since the last simulated tick
        bool initialized = false;
        bool particleBufferCleared = false;
        bool childSpawnCleared = false; // VK-1501: one-time zero of both counter halves on first use
        uint32_t lastRawEventCount = 0;

        uint32_t allocatedParticleCount = 0;
        uint32_t activeEmitterCount = 0;
        std::vector<bool> emitterSlots;
        std::vector<uint32_t> emitterParticleOffsets;
        std::vector<uint32_t> emitterParticleCounts;

        struct FreeBlock
        {
            uint32_t offset;
            uint32_t count;
        };
        std::vector<FreeBlock> freeList;

    public:
        explicit GPUVFXBufferManager(core::Device& device);
        ~GPUVFXBufferManager();

        GPUVFXBufferManager(const GPUVFXBufferManager&) = delete;
        GPUVFXBufferManager& operator=(const GPUVFXBufferManager&) = delete;

        bool init(uint32_t maxParticles = GPUVFXConstants::MAX_GPU_PARTICLES,
                  uint32_t maxEmitters = GPUVFXConstants::MAX_EMITTERS);
        void cleanup();
        bool isInitialized() const { return initialized; }

        vk::Buffer getParticleBuffer() const { return particleBuffer; }
        GPUVFXFrameBuffer getConfigBuffer() const { return {configBuffer, getConfigBufferSize(), &currentFrameIndex}; }
        vk::Buffer getStateBuffer() const { return stateBuffer; }
        vk::Buffer getDrawCommandBuffer() const { return drawCommandBuffer; }
        GPUVFXFrameBuffer getLUTBuffer() const { return {lutBuffer, getLUTBufferSize(), &currentFrameIndex}; }
        vk::Buffer getRibbonRingBuffer() const { return ribbonRingBuffer; }
        vk::Buffer getRibbonHeadBuffer() const { return ribbonHeadBuffer; }
        vk::Buffer getEventBuffer() const { return eventBuffer; }
        GPUVFXFrameBuffer getColliderBuffer() const { return {colliderBuffer, getColliderBufferSize(), &currentFrameIndex}; }
        GPUVFXFrameBuffer getTerrainBuffer() const { return {terrainBuffer, getTerrainBufferSize(), &currentFrameIndex}; }
        vk::Buffer getSpawnRequestBuffer() const { return spawnRequestBuffer; }
        vk::Buffer getChildSpawnBuffer() const { return childSpawnBuffer; }

        GPUVFXBufferSet getBufferSet() const
        {
            return {particleBuffer, getConfigBuffer(), stateBuffer, drawCommandBuffer,
                    getLUTBuffer(), ribbonRingBuffer, ribbonHeadBuffer, eventBuffer,
                    getColliderBuffer(), getTerrainBuffer(), spawnRequestBuffer, childSpawnBuffer};
        }

        // The size of ONE copy for the config, LUT, collider and terrain buffers, which hold MAX_FRAMES_IN_FLIGHT.
        vk::DeviceSize getParticleBufferSize() const;
        vk::DeviceSize getConfigBufferSize() const;
        vk::DeviceSize getStateBufferSize() const;
        vk::DeviceSize getDrawCommandBufferSize() const;
        vk::DeviceSize getLUTBufferSize() const;
        vk::DeviceSize getRibbonRingBufferSize() const;
        vk::DeviceSize getRibbonHeadBufferSize() const;
        vk::DeviceSize getEventBufferSize() const;
        vk::DeviceSize getColliderBufferSize() const;
        vk::DeviceSize getTerrainBufferSize() const;
        vk::DeviceSize getSpawnRequestBufferSize() const;
        vk::DeviceSize getChildSpawnBufferSize() const;

        void updateSceneColliders(const std::vector<GPUCollider>& colliders, uint32_t count);
        void updateTerrainHeightfield(const GPUTerrainHeightfield& header,
                                       const float* heights, uint32_t heightCount);
        void clearTerrainHeightfield();

        void clearEventBuffer(vk::CommandBuffer cmd);
        // VK-1501: zero the given parity half's per-region counters before parents append into it.
        // The first call zeroes BOTH halves so frame 0's reader can't observe garbage.
        void clearChildSpawnCounters(vk::CommandBuffer cmd, uint32_t writeHalf);
        void copyEventBufferToReadback(vk::CommandBuffer cmd);
        // The events of every frame the GPU finished since the last call.
        std::vector<GPUVFXEvent> readbackEvents(uint32_t& outEventCount);
        uint32_t getLastRawEventCount() const { return lastRawEventCount; }

        void updateEmitterConfig(uint32_t emitterIndex, const GPUEmitterConfig& config);
        // VK-1898: only the index count of the draw; the rest of the config is written by the next simulation tick.
        void updateEmitterDrawIndexCount(uint32_t emitterIndex, uint32_t indexCount);
        void updateEmitterState(uint32_t emitterIndex, const GPUEmitterState& state);
        void updateEmitterLUT(uint32_t emitterIndex, const std::vector<glm::vec4>& lutData);

        void resetActiveCount(vk::CommandBuffer cmd, uint32_t emitterIndex);
        void resetAllActiveCounts(vk::CommandBuffer cmd);
        // Called once per recorded frame, before anything else that uses a per-frame copy: it moves on to the frame's
        // own copies. Without a tick since the last recorded frame (Play is paused) it uploads an empty state, and
        // the frame's dispatches change nothing.
        void uploadStateBuffer(vk::CommandBuffer cmd);
        GPUVFXSpawnRequest* mapSpawnRequestStaging();
        void uploadSpawnRequestBuffer(vk::CommandBuffer cmd);
        void clearDrawCommands(vk::CommandBuffer cmd);
        // VK-1460: zero a single emitter's draw command (used by the selective per-frame
        // clear so temporally-throttled emitters keep their command on off-frames).
        void clearDrawCommand(vk::CommandBuffer cmd, uint32_t emitterIndex);
        // Removes what the last owners of these slots left: their particles and their ribbon heads. The first call
        // clears the whole particle buffer.
        void clearNewSlots(vk::CommandBuffer cmd, const std::unordered_set<uint32_t>& slots);

        struct EmitterAllocation
        {
            uint32_t emitterIndex;
            uint32_t particleOffset;
            uint32_t particleCount;
        };

        EmitterAllocation allocateEmitter(uint32_t particleCount);
        void freeEmitter(uint32_t emitterIndex);

        uint32_t getMaxParticles() const { return maxParticles; }
        uint32_t getMaxEmitters() const { return maxEmitters; }
        uint32_t getAllocatedParticleCount() const { return allocatedParticleCount; }
        uint32_t getActiveEmitterCount() const { return activeEmitterCount; }

        uint32_t getFreeBlockCount() const { return static_cast<uint32_t>(freeList.size()); }
        float getFragmentationPercent() const;

        void resetParticleBufferClearedFlag() { particleBufferCleared = false; }
        void resetAllocator()
        {
            allocatedParticleCount = 0;
            activeEmitterCount = 0;
            std::fill(emitterSlots.begin(), emitterSlots.end(), false);
            freeList.clear();
            freeList.push_back({0, maxParticles});
            // The slots get new owners at once: events still on their way belong to the old ones.
            finishedEvents.clear();
            eventReadbackTick.fill(tickCount - core::MAX_FRAMES_IN_FLIGHT - 1);
        }

        // The end of a simulation tick on the main thread; the next recorded frame simulates it.
        void advanceFrame()
        {
            ++tickCount;
            tickPending = true;
        }
        uint32_t getCurrentFrameIndex() const { return currentFrameIndex; }

    private:
        bool createParticleBuffer();
        bool createConfigBuffer();
        bool createStateBuffer();
        bool createDrawCommandBuffer();
        bool createLUTBuffer();
        bool createRibbonBuffers();
        bool createEventBuffers();
        bool createColliderBuffer();
        bool createTerrainBuffer();
        bool createSpawnRequestBuffer();
        bool createChildSpawnBuffer();
        void destroyBuffers();
        void beginRecord();
        void collectFinishedEvents();
    };
}
