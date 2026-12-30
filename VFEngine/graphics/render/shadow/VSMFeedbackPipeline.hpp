#pragma once

#include "VSMTypes.hpp"
#include "../common/FrameReadback.hpp"
#include "../../core/GraphicsConstants.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <array>
#include <memory>
#include <vector>

namespace core
{
    class Device;
    class Shader;
}

namespace render::shadow
{
    struct alignas(16) FeedbackParams
    {
        glm::mat4 invViewProjection;
        glm::vec4 screenParams; // width, height, 1/width, 1/height
        uint32_t lightCount;
        uint32_t pad0;
        uint32_t pad1;
        uint32_t pad2;
    };
    static_assert(sizeof(FeedbackParams) == 96, "FeedbackParams must be 96 bytes");

    class VSMFeedbackPipeline
    {
    private:
        core::Device& device;

        vk::Pipeline computePipeline;
        vk::PipelineLayout pipelineLayout;
        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;
        // One set per frame in flight: dispatch() writes the next one, because the depth view changes with the viewport.
        std::array<vk::DescriptorSet, core::MAX_FRAMES_IN_FLIGHT> descriptorSets{};
        uint32_t nextDescriptorSet = 0;
        std::unique_ptr<core::Shader> shader;

        // Feedback buffer (device-local, one uint per possible page entry)
        vk::Buffer feedbackBuffer;
        core::VulkanAllocation feedbackAllocation;

        common::FrameReadback feedbackReadback;

        // Camera/params UBO
        vk::Buffer paramsBuffer;
        core::VulkanAllocation paramsAllocation;

        // Depth sampler for reading depth buffer
        vk::Sampler depthSampler;

        uint32_t totalFeedbackEntries = 0;
        bool initialized = false;

    public:
        explicit VSMFeedbackPipeline(core::Device& device);
        ~VSMFeedbackPipeline();

        VSMFeedbackPipeline(const VSMFeedbackPipeline&) = delete;
        VSMFeedbackPipeline& operator=(const VSMFeedbackPipeline&) = delete;

        void init(uint32_t maxFeedbackEntries);
        void cleanup();

        void clearFeedbackBuffer(vk::CommandBuffer cmd);
        void dispatch(vk::CommandBuffer cmd,
                      vk::ImageView depthView,
                      vk::Buffer shadowDataBuffer, vk::DeviceSize shadowDataSize,
                      uint32_t lightCount,
                      const glm::mat4& invViewProjection,
                      uint32_t screenWidth, uint32_t screenHeight);
        void copyResultsToStaging(vk::CommandBuffer cmd);

        // Once per frame, before copyResultsToStaging(). Empty when no finished result is waiting.
        [[nodiscard]] std::vector<uint32_t> readbackResults(uint32_t count);

        [[nodiscard]] bool isInitialized() const { return initialized; }

    private:
        void createBuffers();
        void createComputePipeline();
        void createDescriptorSets();
        void createDepthSampler();
    };
}
