#pragma once

#include "VolumetricTypes.hpp"
#include "../../core/RenderManager.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <array>

namespace core
{
    class Device;
}

namespace render::volumetric
{
    class FogVolumeBufferManager
    {
    private:
        core::Device& device;

        // The buffer as the shader reads it.
        struct FogVolumeBlock
        {
            glm::uvec4 count{0};    // x = number of volumes
            std::array<GPUFogVolume, MAX_FOG_VOLUMES> volumes{};
        };
        static constexpr vk::DeviceSize HEADER_SIZE = 16;
        static_assert(sizeof(FogVolumeBlock) == HEADER_SIZE + MAX_FOG_VOLUMES * sizeof(GPUFogVolume));

        vk::Buffer fogVolumeBuffer;
        core::VulkanAllocation fogVolumeAllocation;
        FogVolumeBlock block;

        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;
        vk::DescriptorSet descriptorSet;

        bool initialized = false;

    public:
        explicit FogVolumeBufferManager(core::Device& device);
        ~FogVolumeBufferManager();

        FogVolumeBufferManager(const FogVolumeBufferManager&) = delete;
        FogVolumeBufferManager& operator=(const FogVolumeBufferManager&) = delete;

        void init();
        void cleanup();

        void updateFromScene();
        // Writes the volumes of updateFromScene(). Outside a render pass.
        void uploadToGPU(vk::CommandBuffer cmd) const;

        [[nodiscard]] vk::DescriptorSetLayout getDescriptorSetLayout() const { return descriptorSetLayout; }
        [[nodiscard]] vk::DescriptorSet getDescriptorSet() const { return descriptorSet; }
        [[nodiscard]] uint32_t getVolumeCount() const { return block.count.x; }
        [[nodiscard]] bool isInitialized() const { return initialized; }

    private:
        void createBuffer();
        void destroyBuffer();
        void createDescriptorSetLayout();
        void createDescriptorPool();
        void allocateDescriptorSet();
        void updateDescriptors();
    };
}
