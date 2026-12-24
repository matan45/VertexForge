#include "ImmediateDebugRenderer.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/Shader.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/PipelineUtilities.hpp"
#include "../../core/RenderManager.hpp"
#include "../../core/DeferredDeletionQueue.hpp"
#include <cstring>

namespace render::mesh
{
    ImmediateDebugRenderer::ImmediateDebugRenderer(core::Device& device, core::SwapChain& swapChain)
        : DebugRendererBase{device, swapChain}
    {
    }

    ImmediateDebugRenderer::~ImmediateDebugRenderer() = default;

    void ImmediateDebugRenderer::init(vk::Format colorFormat, vk::Format depthFormat)
    {
        loadShader();
        createPipeline(colorFormat, depthFormat);
        initialized = true;
    }

    void ImmediateDebugRenderer::recreate(vk::Format colorFormat, vk::Format depthFormat)
    {
        destroyPipelineAndLayout(pipeline, pipelineLayout);
        createPipeline(colorFormat, depthFormat);
    }

    void ImmediateDebugRenderer::cleanUp()
    {
        destroyPipelineAndLayout(pipeline, pipelineLayout);
        destroyVertexBuffers();
        initialized = false;
    }

    void ImmediateDebugRenderer::cleanUpShader()
    {
        if (shader)
        {
            shader->cleanUp();
        }
    }

    void ImmediateDebugRenderer::loadShader()
    {
        shader = std::make_shared<core::Shader>(device);
        shader->readShader("../../resources/shaders/tools/immediate_debug.glsl");
    }

    void ImmediateDebugRenderer::createPipeline(vk::Format colorFormat, vk::Format depthFormat)
    {
        vk::VertexInputBindingDescription binding{};
        binding.binding = 0;
        binding.stride = sizeof(DebugLineVertex);
        binding.inputRate = vk::VertexInputRate::eVertex;

        std::array<vk::VertexInputAttributeDescription, 2> attributes{};
        attributes[0].binding = 0;
        attributes[0].location = 0;
        attributes[0].format = vk::Format::eR32G32B32Sfloat;
        attributes[0].offset = offsetof(DebugLineVertex, position);
        attributes[1].binding = 0;
        attributes[1].location = 1;
        attributes[1].format = vk::Format::eR32G32B32A32Sfloat;
        attributes[1].offset = offsetof(DebugLineVertex, color);

        core::GraphicsPipelineConfig config{};
        config.device = device.getLogicalDevice();
        config.colorAttachmentFormats = {colorFormat};
        config.depthAttachmentFormat = depthFormat;
        config.extent = swapChain.getSwapchainExtent();
        config.shaderStages = shader->getShaderStages();
        config.vertexBindings = {binding};
        config.vertexAttributes = {attributes[0], attributes[1]};
        config.topology = vk::PrimitiveTopology::eLineList;
        config.pushConstantSize = sizeof(ImmediateDebugPushConstants);
        config.pushConstantStages = vk::ShaderStageFlagBits::eVertex;
        config.cullMode = vk::CullModeFlagBits::eNone;
        config.depthTestEnable = true;
        config.depthCompareOp = vk::CompareOp::eLessOrEqual;
        config.depthWriteEnable = false;
        config.blendEnable = true;

        config.dynamicSampleCount = true;
        auto result = core::PipelineUtilities::createGraphicsPipeline(config);
        pipeline = result.pipeline;
        pipelineLayout = result.pipelineLayout;
    }

    // Shutdown only (cleanUp): nothing is in flight any more, so the buffers go at once.
    void ImmediateDebugRenderer::destroyVertexBuffers()
    {
        for (VertexSlot& slot : vertexSlots)
        {
            destroyBufferPair(slot.buffer, slot.allocation);
            slot.capacity = 0;
        }
        currentSlot = 0;
        currentVertexCount = 0;
        currentSlotDrawn = false;
    }

    // VK-1718: a slot outgrown at runtime. Nothing reads it any more (see VertexSlot), but the
    // deferred deletion queue frees it only after the frames in flight have retired, whatever the
    // frame pacing turns out to be.
    void ImmediateDebugRenderer::retireVertexSlot(VertexSlot& slot)
    {
        if (slot.buffer || slot.allocation)
        {
            if (auto* deletionQueue = core::RenderManager::getGlobalDeletionQueue())
                deletionQueue->queueBuffer(slot.buffer, slot.allocation, device.getMemoryManager());
            else
                destroyBufferPair(slot.buffer, slot.allocation);
        }
        slot = VertexSlot{};
    }

    void ImmediateDebugRenderer::updateDrawList(const ImmediateDebugDrawList& drawList)
    {
        if (drawList.empty())
        {
            currentVertexCount = 0;
            return;
        }

        const uint32_t vertexCount = static_cast<uint32_t>(drawList.vertexCount());
        const vk::DeviceSize bufferSize = static_cast<vk::DeviceSize>(vertexCount) * sizeof(DebugLineVertex);

        // The oldest slot: the one render() used MAX_FRAMES_IN_FLIGHT + 1 drawn frames ago. A slot no
        // frame drew is written again (VK-1891).
        const uint32_t slotIndex = currentSlotDrawn ? (currentSlot + 1) % VERTEX_SLOT_COUNT : currentSlot;
        VertexSlot& slot = vertexSlots[slotIndex];

        if (bufferSize > slot.capacity || !slot.allocation.mappedPtr)
        {
            retireVertexSlot(slot);

            const vk::DeviceSize allocSize = bufferSize + bufferSize / 2;

            core::BufferInfoRequest request(device.getLogicalDevice(), device.getPhysicalDevice());
            request.size = allocSize;
            request.usage = vk::BufferUsageFlagBits::eVertexBuffer;
            request.properties = vk::MemoryPropertyFlagBits::eHostVisible |
                                 vk::MemoryPropertyFlagBits::eHostCoherent;
            core::BufferUtilities::createBuffer(request, slot.buffer, slot.allocation, device.getMemoryManager());

            if (!slot.buffer || !slot.allocation.mappedPtr)
            {
                retireVertexSlot(slot);
                currentVertexCount = 0;
                return;
            }
            slot.capacity = allocSize;
        }

        // Host-coherent: visible to the vertex fetch of the next queue submission, no flush needed.
        std::memcpy(slot.allocation.mappedPtr, drawList.lineVertices.data(), static_cast<size_t>(bufferSize));
        currentSlot = slotIndex;
        currentVertexCount = vertexCount;
        currentSlotDrawn = false;
    }

    void ImmediateDebugRenderer::render(const vk::CommandBuffer& commandBuffer,
                                         const glm::mat4& view,
                                         const glm::mat4& projection) const
    {
        const vk::Buffer vertexBuffer = vertexSlots[currentSlot].buffer;
        if (!initialized || currentVertexCount == 0 || !pipeline || !vertexBuffer)
        {
            return;
        }

        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);

        vk::Buffer vertexBuffers[] = {vertexBuffer};
        vk::DeviceSize offsets[] = {0};
        commandBuffer.bindVertexBuffers(0, 1, vertexBuffers, offsets);

        ImmediateDebugPushConstants pushConstants{};
        pushConstants.viewProj = projection * view;

        commandBuffer.pushConstants(pipelineLayout,
            vk::ShaderStageFlagBits::eVertex,
            0, sizeof(ImmediateDebugPushConstants), &pushConstants);

        commandBuffer.draw(currentVertexCount, 1, 0, 0);
        currentSlotDrawn = true;
    }
}
