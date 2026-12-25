#pragma once

#include "../PostProcessEffect.hpp"
#include <chrono>
#include <cmath>
#include <memory>

namespace core
{
    class Device;
    class Shader;
}

namespace render::postprocess
{
    // The grain's time in milliseconds, wrapped every 100 s. Real time on purpose: grain is a camera effect. Wrapped in
    // double, because the steady clock may count from boot: as float its milliseconds move in steps of 8 and more after
    // a day, and the grain repeats frames.
    [[nodiscard]] inline float filmGrainTime(std::chrono::steady_clock::duration sinceEpoch) noexcept
    {
        const double milliseconds = std::chrono::duration<double, std::milli>(sinceEpoch).count();
        return static_cast<float>(std::fmod(milliseconds, 100000.0));
    }

    class FilmGrainEffect : public PostProcessEffect
    {
    private:
        core::Device& device;
        std::shared_ptr<core::Shader> shader;
        vk::Pipeline graphicsPipeline;
        vk::PipelineLayout pipelineLayout;
        vk::DescriptorSetLayout inputDescriptorSetLayout;

        float currentIntensity = 0.1f;
        float currentSize = 1.6f;

    public:
        explicit FilmGrainEffect(core::Device& device);

        void init(vk::Format colorFormat, vk::Extent2D extent) override;
        void cleanup() override;
        void recreate(vk::Format colorFormat, vk::Extent2D extent) override;

        void record(const vk::CommandBuffer& commandBuffer,
                    vk::DescriptorSet inputDescriptorSet) override;

        void updateParameters(const ::postprocess::PostProcessSettings& settings) override;

        ::postprocess::EffectType getType() const override { return ::postprocess::EffectType::FilmGrain; }
        uint32_t getPriority() const override { return 500; }
        bool isPreUpscale() const override { return false; }

    private:
        void loadShader();
        void createDescriptorSetLayout();
        void createPipeline(vk::Format colorFormat, vk::Extent2D extent);
    };
}
