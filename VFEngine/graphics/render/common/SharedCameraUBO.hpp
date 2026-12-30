#pragma once

#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>
#include "../../core/VulkanMemoryManager.hpp"
#include <glm/glm.hpp>
#include "CameraTypes.hpp"

namespace core
{
    class Device;
}

namespace render::common
{
    class SharedCameraUBO
    {
    private:
        core::Device& device;
        vk::Buffer buffer;
        core::VulkanAllocation allocation;
        CameraUBO data{};

    public:
        explicit SharedCameraUBO(core::Device& device);
        ~SharedCameraUBO();

        SharedCameraUBO(const SharedCameraUBO&) = delete;
        SharedCameraUBO& operator=(const SharedCameraUBO&) = delete;

        void init();
        void cleanup();

        void update(const glm::mat4& view, const glm::mat4& projection,
                    const glm::vec3& cameraPos, float time,
                    float snowAccumulation = 0.0f, float wetness = 0.0f,
                    const glm::vec4& iblTintIntensity = glm::vec4(1.0f),          // VK-1574
                    const glm::vec4& iblRotation = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f));
        // Writes the camera of the last update(). Outside a render pass, before anything of the frame reads it.
        void recordUpload(vk::CommandBuffer cmd) const;

        vk::Buffer getBuffer() const { return buffer; }
    };
}
