#pragma once

#include "GITypes.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <array>
#include <vector>

namespace core
{
    class Device;
}

namespace render::gi
{
    // The cascade buffer as the shaders read it.
    struct CascadeInfoBlock
    {
        static constexpr uint32_t maxCascades = 8;

        glm::uvec4 count{0};    // x = number of cascades
        std::array<GPUCascadeInfo, maxCascades> cascades{};
    };
    static_assert(sizeof(CascadeInfoBlock) == 16 + CascadeInfoBlock::maxCascades * sizeof(GPUCascadeInfo));

    class ProbeStorageBuffer
    {
    private:
        core::Device& device;

        // Ping-pong probe data SSBOs (frame N-1 read, frame N write)
        vk::Buffer probeBufferA;
        core::VulkanAllocation probeAllocationA;
        vk::Buffer probeBufferB;
        core::VulkanAllocation probeAllocationB;

        vk::Buffer probeStagingBuffer;
        core::VulkanAllocation probeStagingAllocation;
        void* probeStagingMapped = nullptr;

        vk::Buffer cascadeInfoBuffer;
        core::VulkanAllocation cascadeInfoAllocation;
        CascadeInfoBlock cascadeBlock;

        vk::DescriptorSetLayout probeDataLayout;
        vk::DescriptorSetLayout cascadeInfoLayout;
        vk::DescriptorSetLayout samplingLayout;  // Combined layout for fragment shader GI sampling
        vk::DescriptorSetLayout computeSamplingLayout; // Combined layout for compute shader GI sampling
        vk::DescriptorPool descriptorPool;
        vk::DescriptorSet probeDataDescSetA;  // Read from A
        vk::DescriptorSet probeDataDescSetB;  // Read from B
        vk::DescriptorSet cascadeInfoDescSet;
        vk::DescriptorSet samplingDescSetA;   // Fragment sampling: read A + cascade
        vk::DescriptorSet samplingDescSetB;   // Fragment sampling: read B + cascade
        vk::DescriptorSet computeSamplingDescSetA; // Compute sampling: read A + cascade
        vk::DescriptorSet computeSamplingDescSetB; // Compute sampling: read B + cascade

        uint32_t probeCount = 0;
        uint32_t cascadeCount = 0;
        uint32_t currentReadBuffer = 0; // 0 = A, 1 = B
        bool initialized = false;

    public:
        explicit ProbeStorageBuffer(core::Device& device);
        ~ProbeStorageBuffer();

        ProbeStorageBuffer(const ProbeStorageBuffer&) = delete;
        ProbeStorageBuffer& operator=(const ProbeStorageBuffer&) = delete;

        void init(uint32_t maxProbes, uint32_t maxCascades);
        void cleanup();

        void setCascadeInfo(const std::vector<CascadeLevel>& cascades);
        // Writes what setCascadeInfo() was given last. Outside a render pass.
        void recordCascadeInfo(vk::CommandBuffer cmd) const;
        void uploadToGPU(vk::CommandBuffer cmd);

        void swapBuffers();

        vk::Buffer getReadBuffer() const { return currentReadBuffer == 0 ? probeBufferA : probeBufferB; }
        vk::Buffer getWriteBuffer() const { return currentReadBuffer == 0 ? probeBufferB : probeBufferA; }

        vk::DescriptorSetLayout getProbeDataLayout() const { return probeDataLayout; }
        vk::DescriptorSet getProbeDataDescSet() const
        {
            return currentReadBuffer == 0 ? probeDataDescSetA : probeDataDescSetB;
        }
        vk::DescriptorSet getProbeWriteDescSet() const
        {
            return currentReadBuffer == 0 ? probeDataDescSetB : probeDataDescSetA;
        }

        vk::DescriptorSetLayout getCascadeInfoLayout() const { return cascadeInfoLayout; }
        vk::DescriptorSet getCascadeInfoDescSet() const { return cascadeInfoDescSet; }

        // Combined sampling layout/set for fragment shaders (set 11)
        vk::DescriptorSetLayout getSamplingLayout() const { return samplingLayout; }
        vk::DescriptorSet getSamplingDescSet() const
        {
            return currentReadBuffer == 0 ? samplingDescSetA : samplingDescSetB;
        }

        // Combined sampling layout/set for compute shaders (volumetric fog GI injection)
        vk::DescriptorSetLayout getComputeSamplingLayout() const { return computeSamplingLayout; }
        vk::DescriptorSet getComputeSamplingDescSet() const
        {
            return currentReadBuffer == 0 ? computeSamplingDescSetA : computeSamplingDescSetB;
        }

        uint32_t getProbeCount() const { return probeCount; }
        bool isInitialized() const { return initialized; }

    private:
        void createBuffers();
        void createDescriptorLayouts();
        void createDescriptorPool();
        void allocateDescriptorSets();
        void updateDescriptors();
        void destroyBuffers();
    };
}
