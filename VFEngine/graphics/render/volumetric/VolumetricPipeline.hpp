#pragma once

#include "VolumetricTypes.hpp"
#include "VolumetricGridManager.hpp"
#include "VolumetricLightInjection.hpp"
#include "VolumetricTemporalFilter.hpp"
#include "VolumetricRayMarch.hpp"
#include "postprocess/PostProcessTypes.hpp"
#include "render/ShaderPhase.hpp"
#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <memory>

namespace core
{
    class Device;
}

namespace render::volumetric
{
    class VolumetricPipeline
    {
    private:
        core::Device& device;

        std::unique_ptr<VolumetricGridManager> gridManager;
        std::unique_ptr<VolumetricLightInjection> lightInjection;
        std::unique_ptr<VolumetricTemporalFilter> temporalFilter;
        std::unique_ptr<VolumetricRayMarch> rayMarch;

        glm::mat4 prevViewProjection{1.0f};
        uint32_t frameIndex = 0;
        render::ShaderClockStep noiseClock;
        double noiseOffset = 0.0;
        // VK-1805: complete integrations (inject + temporal + ray-march) since this object was created.
        // 0 = never integrated. cleanup() keeps it, so the composite's gate can never mistake a rebuilt,
        // still empty volume for the one it composited last (see VolumetricIntegrationGate.hpp).
        uint64_t integratedSerial = 0;
        bool enabled = false;
        bool initialized = false;

    public:
        explicit VolumetricPipeline(core::Device& device);
        ~VolumetricPipeline();

        VolumetricPipeline(const VolumetricPipeline&) = delete;
        VolumetricPipeline& operator=(const VolumetricPipeline&) = delete;

        void init(VolumetricQuality quality,
                  vk::DescriptorSetLayout clusterGridLayout,
                  vk::DescriptorSetLayout lightBufferLayout,
                  vk::DescriptorSetLayout lightCullingLayout,
                  vk::DescriptorSetLayout shadowDataLayout,
                  vk::DescriptorSetLayout shadowTextureLayout,
                  vk::DescriptorSetLayout fogVolumeLayout,
                  vk::DescriptorSetLayout giSamplingLayout);
        void cleanup();
        void recreate(VolumetricQuality quality,
                      vk::DescriptorSetLayout clusterGridLayout,
                      vk::DescriptorSetLayout lightBufferLayout,
                      vk::DescriptorSetLayout lightCullingLayout,
                      vk::DescriptorSetLayout shadowDataLayout,
                      vk::DescriptorSetLayout shadowTextureLayout,
                      vk::DescriptorSetLayout fogVolumeLayout,
                      vk::DescriptorSetLayout giSamplingLayout);

        // VK-1805: true when dispatch() would run all three passes with these shadow sets. Ask before update():
        // update() swaps the temporal history, which must not happen for a frame that integrates nothing.
        [[nodiscard]] bool canIntegrate(vk::DescriptorSet shadowDataDescSet,
                                        vk::DescriptorSet shadowTextureDescSet) const;

        // `sunShadowsValid` false = the sun's shadow map was not rendered this frame (a frame without
        // geometry): the inject pass leaves the sun unshadowed instead of sampling stale pages.
        // `shaderTime` is the clock the noise drifts on (VK-1904).
        void update(const glm::mat4& viewProj, const glm::mat4& invViewProj,
                    const glm::vec3& cameraPos, float nearPlane, float farPlane,
                    const ::postprocess::VolumetricFogSettings& settings,
                    bool sunShadowsValid, double shaderTime);

        void dispatch(vk::CommandBuffer cmd,
                      vk::DescriptorSet clusterGridDescSet,
                      vk::DescriptorSet lightBufferDescSet,
                      vk::DescriptorSet lightCullingDescSet,
                      vk::DescriptorSet shadowDataDescSet,
                      vk::DescriptorSet shadowTextureDescSet,
                      vk::DescriptorSet fogVolumeDescSet,
                      vk::DescriptorSet giSamplingDescSet);

        void setEnabled(bool value) { enabled = value; }
        [[nodiscard]] bool isEnabled() const { return enabled && initialized; }
        [[nodiscard]] bool isInitialized() const { return initialized; }
        [[nodiscard]] uint64_t getIntegratedSerial() const { return integratedSerial; }

        [[nodiscard]] vk::ImageView getIntegratedVolumeImageView() const;
        [[nodiscard]] vk::Image getIntegratedVolumeImage() const;
        [[nodiscard]] vk::Sampler getVolumeSampler() const;
        [[nodiscard]] const VolumetricGridDimensions& getDimensions() const;
    };
}
