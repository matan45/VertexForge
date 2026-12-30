#pragma once

#include <vulkan/vulkan.hpp>
#include "../../core/VulkanMemoryManager.hpp"
#include "render/ShaderPhase.hpp"
#include <glm/glm.hpp>

namespace vegetation
{
    struct WindConfig;
}

namespace core
{
    class Device;
}

namespace render::vegetation
{
    struct GPUWindData
    {
        glm::vec4 directionAndSpeed;    // xyz=direction, w=speed
        glm::vec4 gustParams;           // x=strength, y=frequency, z=turbulenceScale, w=0
        glm::vec4 windPhases;           // x=sway (rad), y=gust (turns), z=turbulence (cells), w=0
    };

    class WindSystem
    {
    private:
        core::Device* device = nullptr;

        vk::Buffer buffer;
        core::VulkanAllocation allocation;
        GPUWindData data{};
        render::ShaderClockStep clock;
        render::WindPhases phases;

        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;
        vk::DescriptorSet descriptorSet;

    public:
        WindSystem() = default;
        ~WindSystem();

        WindSystem(const WindSystem&) = delete;
        WindSystem& operator=(const WindSystem&) = delete;

        void init(core::Device& device);
        // shaderTime: the shader clock (VK-1904), so the wind stops, slows and steps with the game.
        void update(double shaderTime, const ::vegetation::WindConfig& config);
        // Writes the last update(). Outside a render pass.
        void recordUpload(vk::CommandBuffer cmd) const;
        void cleanup();

        vk::Buffer getBuffer() const { return buffer; }
        const GPUWindData& getData() const { return data; }
        vk::DescriptorSetLayout getDescriptorSetLayout() const { return descriptorSetLayout; }
        vk::DescriptorSet getDescriptorSet() const { return descriptorSet; }
    };
}
