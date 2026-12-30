#include "SharedCameraUBO.hpp"
#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "UniformBufferUpdate.hpp"
#include "math/Frustum.hpp"

namespace render::common
{
    SharedCameraUBO::SharedCameraUBO(core::Device& device)
        : device(device)
    {
    }

    SharedCameraUBO::~SharedCameraUBO()
    {
        cleanup();
    }

    void SharedCameraUBO::init()
    {
        core::BufferInfoRequest request(device.getLogicalDevice(), device.getPhysicalDevice());
        request.usage = vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eTransferDst;
        request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
        request.size = sizeof(CameraUBO);

        core::BufferUtilities::createBuffer(request, buffer, allocation, device.getMemoryManager());
    }

    void SharedCameraUBO::cleanup()
    {
        // Already cleaned (buffer/allocation nulled by destroyBuffer) — don't
        // dereference `device`, which may be a dangling reference during teardown.
        if (!buffer && !allocation.isValid()) return;

        core::BufferUtilities::destroyBuffer(device.getLogicalDevice(), buffer, allocation, device.getMemoryManager());
    }

    void SharedCameraUBO::update(const glm::mat4& view, const glm::mat4& projection,
                                  const glm::vec3& cameraPos, float time,
                                  float snowAccumulation, float wetness,
                                  const glm::vec4& iblTintIntensity, const glm::vec4& iblRotation)
    {
        data.view = view;
        data.projection = projection;
        data.cameraPos = cameraPos;
        data.time = time;
        data.snowAccumulation = snowAccumulation;
        data.wetness = wetness;
        data.iblTintIntensity = iblTintIntensity; // VK-1574
        data.iblRotation = iblRotation;           // VK-1574
        math::extractFrustumPlanes(projection * view, data.frustumPlanes);
    }

    void SharedCameraUBO::recordUpload(vk::CommandBuffer cmd) const
    {
        if (!buffer) return;

        recordUniformUpdate(cmd, buffer, data,
                            vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eTaskShaderEXT |
                            vk::PipelineStageFlagBits::eMeshShaderEXT | vk::PipelineStageFlagBits::eFragmentShader);
    }
}
