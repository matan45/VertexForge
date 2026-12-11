#pragma once

#include "DebugRendererBase.hpp"
#include "ImmediateDebugTypes.hpp"
#include "../../core/GraphicsConstants.hpp"
#include <glm/glm.hpp>
#include <array>
#include <memory>

namespace core
{
    class Shader;
}

namespace render::mesh
{
    struct ImmediateDebugPushConstants
    {
        glm::mat4 viewProj;
    };

    class ImmediateDebugRenderer : public DebugRendererBase
    {
    private:
        std::shared_ptr<core::Shader> shader;

        vk::Pipeline pipeline;
        vk::PipelineLayout pipelineLayout;

        // VK-1718: a ring of host-visible, persistently mapped vertex buffers. updateDrawList runs
        // once per frame on the main thread, after beginFrame waited for the frame slot's fence,
        // and writes the OLDEST slot: with MAX_FRAMES_IN_FLIGHT + 1 slots, its last reader finished
        // before that wait. One shared device-local buffer used to be rewritten (staging copy) and,
        // on growth, destroyed while an in-flight frame still read it
        // (VUID-vkDestroyBuffer-buffer-00922). An outgrown slot is retired through the deferred
        // deletion queue rather than destroyed at once.
        struct VertexSlot
        {
            vk::Buffer buffer;
            core::VulkanAllocation allocation;
            vk::DeviceSize capacity = 0;
        };
        static constexpr uint32_t VERTEX_SLOT_COUNT = core::MAX_FRAMES_IN_FLIGHT + 1;
        std::array<VertexSlot, VERTEX_SLOT_COUNT> vertexSlots{};
        uint32_t currentSlot = 0;          // the slot render() draws from
        uint32_t currentVertexCount = 0;

    public:
        explicit ImmediateDebugRenderer(core::Device& device, core::SwapChain& swapChain);
        ~ImmediateDebugRenderer();

        void init(vk::Format colorFormat, vk::Format depthFormat);
        void recreate(vk::Format colorFormat, vk::Format depthFormat);
        void cleanUp();
        void cleanUpShader();

        void updateDrawList(const ImmediateDebugDrawList& drawList);

        void render(const vk::CommandBuffer& commandBuffer,
                    const glm::mat4& view,
                    const glm::mat4& projection) const;

        [[nodiscard]] bool hasData() const { return currentVertexCount > 0; }

    private:
        void loadShader();
        void createPipeline(vk::Format colorFormat, vk::Format depthFormat);
        void destroyVertexBuffers();
        void retireVertexSlot(VertexSlot& slot);
    };
}
