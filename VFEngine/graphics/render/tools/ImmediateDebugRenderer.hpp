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
        // once per frame in the "Render" task, just before it wakes the render thread (VK-1891; the
        // task may run on a worker), and writes the OLDEST slot: with MAX_FRAMES_IN_FLIGHT + 1 slots,
        // the previous frame's render already waited for its last reader's fence. One shared
        // device-local buffer used to be rewritten (staging copy) and, on growth, destroyed while an
        // in-flight frame still read it (VUID-vkDestroyBuffer-buffer-00922). An outgrown slot is
        // retired through the deferred deletion queue rather than destroyed at once.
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
        // VK-1891: a frame the render thread skipped (no swapchain image) waits for no new fence, so it
        // must not use up a slot: updateDrawList moves on only when the current one was really drawn.
        mutable bool currentSlotDrawn = false;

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
