#pragma once
#include "../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <atomic>
#include <vector>
#include <memory>
#include "math/Frustum.hpp"

namespace core
{
    class Device;
    class SwapChain;
    class Shader;
}

namespace render::occlusion
{
    struct HiZPushConstants
    {
        int32_t outputWidth;
        int32_t outputHeight;
        int32_t inputWidth;
        int32_t inputHeight;
        int32_t isFirstMip;
        int32_t padding;
    };

    class HiZBuffer
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;

        vk::Image hiZImage;
        core::VulkanAllocation hiZAllocation;
        vk::ImageView hiZImageView; // Full mip chain view
        std::vector<vk::ImageView> mipViews; // Per-mip views for compute shader
        vk::Sampler hiZSampler;

        vk::Pipeline computePipeline;
        vk::PipelineLayout pipelineLayout;
        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;
        std::vector<vk::DescriptorSet> descriptorSets; // One per mip level transition

        vk::Image sourceDepthImage;
        vk::ImageView sourceDepthView;
        vk::Sampler depthSampler;

        std::unique_ptr<core::Shader> shader;

        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t mipLevels = 0;
        vk::Format depthFormat = vk::Format::eUndefined;

        bool initialized = false;

        // One counter for all buffers, so an object that replaces another never repeats a value.
        inline static std::atomic<uint32_t> lastGeneration{0};
        uint32_t generation = 0;

    public:
        explicit HiZBuffer(core::Device& device, core::SwapChain& swapChain);
        ~HiZBuffer();

        void init(vk::Image depthImage, vk::ImageView depthImageView, vk::Format depthFormat);

        void generate(vk::CommandBuffer cmd);

        vk::ImageView getHiZImageView() const { return hiZImageView; }
        vk::Sampler getHiZSampler() const { return hiZSampler; }
        uint32_t getMipLevels() const { return mipLevels; }

        // Another value after every init(), never 0. Whoever wrote the view into a descriptor set compares this and not
        // the view: the driver may give a new view the handle of a destroyed one (VK-1982).
        uint32_t getGeneration() const { return generation; }

        void cleanup();

        bool isInitialized() const { return initialized; }

    private:
        void createHiZImage();
        void createHiZSampler();
        void createComputePipeline();
        void createDescriptorSets();

        vk::ImageAspectFlags getDepthAspectMask() const;
        void transitionDepthToShaderRead(vk::CommandBuffer cmd);
        void transitionDepthToAttachment(vk::CommandBuffer cmd);
        void generateMipLevel(vk::CommandBuffer cmd, uint32_t mipIndex,
                              uint32_t inputWidth, uint32_t inputHeight,
                              uint32_t outputWidth, uint32_t outputHeight);
    };
}
