#pragma once

#include "VolumetricTypes.hpp"
#include <vulkan/vulkan.hpp>
#include <memory>

namespace core
{
    class Device;
    class Shader;
    struct VulkanAllocation;
}

namespace render::volumetric
{
    class VolumetricLightInjection
    {
    private:
        core::Device& device;

        std::unique_ptr<core::Shader> shader;

        vk::Pipeline computePipeline;
        vk::PipelineLayout pipelineLayout;

        // External descriptor set layouts (not owned)
        vk::DescriptorSetLayout volumetricGridLayout;   // Set 0
        vk::DescriptorSetLayout clusterGridLayout;       // Set 1
        vk::DescriptorSetLayout lightBufferLayout;       // Set 2
        vk::DescriptorSetLayout lightCullingLayout;      // Set 3
        vk::DescriptorSetLayout shadowDataLayout;        // Set 4
        vk::DescriptorSetLayout shadowTextureLayout;     // Set 5
        vk::DescriptorSetLayout fogVolumeLayout;          // Set 6
        vk::DescriptorSetLayout giSamplingLayout;           // Set 7
        vk::DescriptorSetLayout ownedGiDummyLayout;         // Owned fallback if GI not available
        vk::DescriptorPool ownedGiDummyPool;                    // Pool for dummy GI descriptor set
        vk::DescriptorSet giDummyDescSet;                       // Dummy GI descriptor set (zeroed buffers)
        vk::Buffer giDummyBuffer;                               // Small zeroed buffer for dummy bindings
        std::unique_ptr<core::VulkanAllocation> giDummyAllocation; // Allocation for dummy buffer

        VolumetricGridDimensions dims{};
        bool initialized = false;

    public:
        explicit VolumetricLightInjection(core::Device& device);
        ~VolumetricLightInjection();

        VolumetricLightInjection(const VolumetricLightInjection&) = delete;
        VolumetricLightInjection& operator=(const VolumetricLightInjection&) = delete;

        void init(const VolumetricGridDimensions& dimensions,
                  vk::DescriptorSetLayout volumetricGridDescLayout,
                  vk::DescriptorSetLayout clusterGridDescLayout,
                  vk::DescriptorSetLayout lightBufferDescLayout,
                  vk::DescriptorSetLayout lightCullingDescLayout,
                  vk::DescriptorSetLayout shadowDataDescLayout,
                  vk::DescriptorSetLayout shadowTextureDescLayout,
                  vk::DescriptorSetLayout fogVolumeDescLayout,
                  vk::DescriptorSetLayout giSamplingDescLayout);
        void cleanup();

        void dispatch(vk::CommandBuffer cmd,
                      vk::DescriptorSet volumetricGridDescSet,
                      vk::DescriptorSet clusterGridDescSet,
                      vk::DescriptorSet lightBufferDescSet,
                      vk::DescriptorSet lightCullingDescSet,
                      vk::DescriptorSet shadowDataDescSet,
                      vk::DescriptorSet shadowTextureDescSet,
                      vk::DescriptorSet fogVolumeDescSet,
                      vk::DescriptorSet giSamplingDescSet,
                      uint32_t frameIndex);

        [[nodiscard]] bool isInitialized() const { return initialized; }

        // VK-1805: true when dispatch() would record the pass. The shader statically uses the shadow sets
        // (sun light shafts), so it never dispatches without them. VolumetricPipeline asks first, so that a
        // skipped inject pass skips the whole integration instead of filtering a volume nobody wrote.
        [[nodiscard]] bool canDispatch(vk::DescriptorSet shadowDataDescSet,
                                       vk::DescriptorSet shadowTextureDescSet) const
        {
            return initialized && computePipeline && shadowDataDescSet && shadowTextureDescSet;
        }

    private:
        void createPipelineLayout();
        void createComputePipeline();
    };
}
