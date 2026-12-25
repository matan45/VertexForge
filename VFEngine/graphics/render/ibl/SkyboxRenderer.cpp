#include "SkyboxRenderer.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/Shader.hpp"
#include "../../core/OffScreen.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/DynamicRenderingHelpers.hpp"
#include "print/Log.hpp"

namespace render::ibl
{
    SkyboxRenderer::SkyboxRenderer(core::Device& device, core::SwapChain& swapChain,
                                   core::OffscreenResources& offscreenResources)
        : device{device}, swapChain{swapChain}, offscreenResources{offscreenResources}
    {
        skyboxShader = std::make_shared<core::Shader>(device);
        skyboxShader->readShader("../../resources/shaders/ibl/skybox.glsl");
    }

    void SkyboxRenderer::init(const ImageData& irradianceCube)
    {
        skyboxImage = irradianceCube;

        // Dynamic rendering format for pipeline creation
        vk::Format colorFormat = swapChain.getSceneColorFormat();

        // VertexBuffer
        std::vector<vk::VertexInputBindingDescription> vertexInputBindingDescriptiones;
        vk::VertexInputBindingDescription vertexInputBindingDescription1;
        vertexInputBindingDescription1.binding = 0;
        vertexInputBindingDescription1.stride = sizeof(glm::vec3);
        vertexInputBindingDescription1.inputRate = vk::VertexInputRate::eVertex;
        vertexInputBindingDescriptiones.push_back(vertexInputBindingDescription1);

        std::vector<vk::VertexInputAttributeDescription> vertexInputAttributes;
        vertexInputAttributes.push_back({0, 0, vk::Format::eR32G32B32Sfloat, 0});

        vk::PipelineVertexInputStateCreateInfo vertexInputInfo{};
        vertexInputInfo.vertexBindingDescriptionCount = 1;
        vertexInputInfo.pVertexBindingDescriptions = vertexInputBindingDescriptiones.data();
        vertexInputInfo.vertexAttributeDescriptionCount = static_cast<uint32_t>(vertexInputAttributes.size());
        vertexInputInfo.pVertexAttributeDescriptions = vertexInputAttributes.data();

        // DEFINE THE VERTEX BUFFER - use skyboxVertices for rendering from inside
        core::BufferInfoRequest vertexCubeVerticesBufferRequest(device.getLogicalDevice(), device.getPhysicalDevice());
        vertexCubeVerticesBufferRequest.size = sizeof(skyboxVertices[0]) * skyboxVertices.size();
        vertexCubeVerticesBufferRequest.usage = vk::BufferUsageFlagBits::eVertexBuffer;
        vertexCubeVerticesBufferRequest.properties = vk::MemoryPropertyFlagBits::eHostVisible |
            vk::MemoryPropertyFlagBits::eHostCoherent;
        core::BufferUtilities::createBuffer(vertexCubeVerticesBufferRequest, vertexBuffer, vertexBufferAllocation, device.getMemoryManager());

        void* data = vertexBufferAllocation.mappedPtr;
        if (!data)
        {
            vfLogError("failed to map memory");
        }
        else
        {
            memcpy(data, skyboxVertices.data(), vertexCubeVerticesBufferRequest.size);
        }

        std::vector<vk::DescriptorSetLayoutBinding> bindings(2);

        bindings[0].binding = 0;
        bindings[0].descriptorType = vk::DescriptorType::eUniformBuffer;
        bindings[0].descriptorCount = 1;
        bindings[0].stageFlags = vk::ShaderStageFlagBits::eVertex;
        bindings[0].pImmutableSamplers = nullptr;

        bindings[1].binding = 1;
        bindings[1].descriptorType = vk::DescriptorType::eCombinedImageSampler;
        bindings[1].descriptorCount = 1;
        bindings[1].stageFlags = vk::ShaderStageFlagBits::eFragment;
        bindings[1].pImmutableSamplers = nullptr;

        vk::DescriptorSetLayoutCreateInfo layoutInfo;
        layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
        layoutInfo.pBindings = bindings.data();

        descriptorSetLayout = device.getLogicalDevice().createDescriptorSetLayout(layoutInfo);

        createFrameResources();

        // GraphicsPipeline
        vk::PipelineInputAssemblyStateCreateInfo inputAssembly;
        inputAssembly.topology = vk::PrimitiveTopology::eTriangleList;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        vk::Viewport viewport;
        viewport.x = 0.0f;
        viewport.y = 0.0f;
        viewport.width = static_cast<float>(swapChain.getSwapchainExtent().width);
        viewport.height = static_cast<float>(swapChain.getSwapchainExtent().height);
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;

        vk::Rect2D scissor;
        scissor.offset = vk::Offset2D(0, 0);
        scissor.extent = vk::Extent2D(swapChain.getSwapchainExtent().width, swapChain.getSwapchainExtent().height);

        vk::PipelineViewportStateCreateInfo viewportState;
        viewportState.viewportCount = 1;
        viewportState.pViewports = &viewport;
        viewportState.scissorCount = 1;
        viewportState.pScissors = &scissor;

        vk::PipelineRasterizationStateCreateInfo rasterizer;
        rasterizer.depthClampEnable = VK_FALSE;
        rasterizer.rasterizerDiscardEnable = VK_FALSE;
        rasterizer.polygonMode = vk::PolygonMode::eFill;
        rasterizer.lineWidth = 1.0f;
        rasterizer.cullMode = vk::CullModeFlagBits::eNone;  // No culling for skybox
        rasterizer.frontFace = vk::FrontFace::eCounterClockwise;
        rasterizer.depthBiasEnable = VK_FALSE;

        vk::PipelineMultisampleStateCreateInfo multisampling;
        multisampling.sampleShadingEnable = VK_FALSE;
        multisampling.rasterizationSamples = vk::SampleCountFlagBits::e1;

        vk::PipelineColorBlendAttachmentState colorBlendAttachment;
        colorBlendAttachment.colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG
            | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        colorBlendAttachment.blendEnable = VK_FALSE;

        vk::PipelineColorBlendStateCreateInfo colorBlending;
        colorBlending.logicOpEnable = VK_FALSE;
        colorBlending.attachmentCount = 1;
        colorBlending.pAttachments = &colorBlendAttachment;

        std::array<vk::DynamicState, 3> dynamicStates = {
            vk::DynamicState::eViewport,
            vk::DynamicState::eScissor,
            vk::DynamicState::eRasterizationSamplesEXT
        };
        vk::PipelineDynamicStateCreateInfo dynamicState{};
        dynamicState.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
        dynamicState.pDynamicStates = dynamicStates.data();

        vk::PipelineLayoutCreateInfo pipelineLayoutInfo;
        pipelineLayoutInfo.setLayoutCount = 1;
        pipelineLayoutInfo.pSetLayouts = &descriptorSetLayout;
        pipelineLayout = device.getLogicalDevice().createPipelineLayout(pipelineLayoutInfo);

        vk::GraphicsPipelineCreateInfo pipelineInfo;
        pipelineInfo.stageCount = static_cast<uint32_t>(skyboxShader->getShaderStages().size());
        pipelineInfo.pStages = skyboxShader->getShaderStages().data();
        pipelineInfo.pVertexInputState = &vertexInputInfo;
        pipelineInfo.pInputAssemblyState = &inputAssembly;
        pipelineInfo.pViewportState = &viewportState;
        pipelineInfo.pRasterizationState = &rasterizer;
        pipelineInfo.pMultisampleState = &multisampling;
        pipelineInfo.pColorBlendState = &colorBlending;
        pipelineInfo.pDynamicState = &dynamicState;
        pipelineInfo.layout = pipelineLayout;

        vk::PipelineRenderingCreateInfo pipelineRenderingInfo{};
        pipelineRenderingInfo.colorAttachmentCount = 1;
        pipelineRenderingInfo.pColorAttachmentFormats = &colorFormat;
        pipelineInfo.pNext = &pipelineRenderingInfo;

        graphicsPipeline = device.getLogicalDevice().createGraphicsPipeline(nullptr, pipelineInfo).value;

        initialized = true;
    }

    void SkyboxRenderer::createFrameResources()
    {
        // Descriptor pool: one set per swapchain image
        const uint32_t imageCount = swapChain.getImageCount();
        std::vector<vk::DescriptorPoolSize> poolSizes(2);
        poolSizes[0].type = vk::DescriptorType::eCombinedImageSampler;
        poolSizes[0].descriptorCount = imageCount;
        poolSizes[1].type = vk::DescriptorType::eUniformBuffer;
        poolSizes[1].descriptorCount = imageCount;

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
        poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
        poolInfo.pPoolSizes = poolSizes.data();
        poolInfo.maxSets = imageCount;

        descriptorPool = device.getLogicalDevice().createDescriptorPool(poolInfo);

        uniformBuffers.create(device, imageCount, sizeof(UniformBufferObject), vk::BufferUsageFlagBits::eUniformBuffer);

        const std::vector<vk::DescriptorSetLayout> layouts(imageCount, descriptorSetLayout);
        vk::DescriptorSetAllocateInfo allocInfo;
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = imageCount;
        allocInfo.pSetLayouts = layouts.data();

        descriptorSets = device.getLogicalDevice().allocateDescriptorSets(allocInfo);

        vk::DescriptorImageInfo imageInfo;
        imageInfo.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        imageInfo.imageView = skyboxImage.imageView;
        imageInfo.sampler = skyboxImage.sampler;

        for (uint32_t i = 0; i < imageCount; ++i)
        {
            vk::DescriptorBufferInfo uboBufferInfo;
            uboBufferInfo.buffer = uniformBuffers.get(i);
            uboBufferInfo.offset = 0;
            uboBufferInfo.range = sizeof(UniformBufferObject);

            std::array<vk::WriteDescriptorSet, 2> writes;
            writes[0].dstSet = descriptorSets[i];
            writes[0].dstBinding = 0;
            writes[0].descriptorType = vk::DescriptorType::eUniformBuffer;
            writes[0].descriptorCount = 1;
            writes[0].pBufferInfo = &uboBufferInfo;

            writes[1].dstSet = descriptorSets[i];
            writes[1].dstBinding = 1;
            writes[1].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            writes[1].descriptorCount = 1;
            writes[1].pImageInfo = &imageInfo;

            device.getLogicalDevice().updateDescriptorSets(writes, nullptr);
        }
    }

    void SkyboxRenderer::destroyFrameResources()
    {
        uniformBuffers.destroy(device);

        device.getLogicalDevice().freeDescriptorSets(descriptorPool, descriptorSets);
        descriptorSets.clear();

        device.getLogicalDevice().destroyDescriptorPool(descriptorPool);
        descriptorPool = nullptr;
    }

    void SkyboxRenderer::recreate()
    {
        // Only the image count matters: the viewport is dynamic and the scene colour format never changes.
        if (!initialized || uniformBuffers.count() == swapChain.getImageCount()) return;

        destroyFrameResources();
        createFrameResources();
    }

    void SkyboxRenderer::renderSkyGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const
    {
        // The camera switches the display on also before init() (the dynamic sky owns the ambient, so the HDR's
        // skybox waits): there are no descriptor sets then.
        if (isDisplay && initialized)
        {
            updateUniformBuffer(imageIndex, viewMatrix, projectionMatrix);

            // Pre-resolve pass: render into the multisampled scene color when MSAA is on.
            vk::ImageView colorView = offscreenResources.msaaEnabled()
                ? offscreenResources.colorImagesMSAA[imageIndex].colorImageView
                : offscreenResources.colorImages[imageIndex].colorImageView;

            core::DynamicRenderingInfo renderingInfo{};
            renderingInfo.extent = swapChain.getSwapchainExtent();
            renderingInfo.colorAttachments = {
                core::colorLoad(colorView)
            };

            core::beginDynamicRendering(commandBuffer, renderingInfo);
            commandBuffer.setRasterizationSamplesEXT(offscreenResources.sampleCount);

            // Bind the graphics pipeline
            commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, graphicsPipeline);

            // Set dynamic viewport and scissor to current swapchain extent
            vk::Viewport viewport;
            viewport.x = 0.0f;
            viewport.y = 0.0f;
            viewport.width = static_cast<float>(swapChain.getSwapchainExtent().width);
            viewport.height = static_cast<float>(swapChain.getSwapchainExtent().height);
            viewport.minDepth = 0.0f;
            viewport.maxDepth = 1.0f;
            commandBuffer.setViewport(0, 1, &viewport);

            vk::Rect2D scissor;
            scissor.offset = vk::Offset2D(0, 0);
            scissor.extent = swapChain.getSwapchainExtent();
            commandBuffer.setScissor(0, 1, &scissor);

            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout, 0,
                descriptorSets[imageIndex % descriptorSets.size()],
                {});

            // Bind vertex buffer
            vk::DeviceSize offsets[] = {0};
            commandBuffer.bindVertexBuffers(0, vertexBuffer, offsets);
            commandBuffer.draw(static_cast<uint32_t>(skyboxVertices.size()), 1, 0, 0);
            render::FrameDrawStats::count(render::DrawCategory::Sky);

            core::endDynamicRendering(commandBuffer);
        }
    }

    void SkyboxRenderer::renderToTarget(const vk::CommandBuffer& commandBuffer,
                                         const SkyboxTargetParams& target,
                                         vk::DescriptorSet targetDescriptorSet) const
    {
        if (!initialized || !targetDescriptorSet)
            return;

        core::DynamicRenderingInfo renderingInfo{};
        renderingInfo.extent = vk::Extent2D{target.width, target.height};
        renderingInfo.colorAttachments = {
            core::colorClear(target.colorImageView, vk::ClearColorValue{std::array{target.clearColor.r, target.clearColor.g, target.clearColor.b, target.clearColor.a}})
        };

        core::beginDynamicRendering(commandBuffer, renderingInfo);
        // RenderTexture targets are single-sample.
        commandBuffer.setRasterizationSamplesEXT(vk::SampleCountFlagBits::e1);

        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, graphicsPipeline);

        vk::Viewport viewport{0.0f, 0.0f,
                               static_cast<float>(target.width), static_cast<float>(target.height),
                               0.0f, 1.0f};
        commandBuffer.setViewport(0, 1, &viewport);

        vk::Rect2D scissor{{0, 0}, {target.width, target.height}};
        commandBuffer.setScissor(0, 1, &scissor);

        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout, 0,
            targetDescriptorSet, {});

        vk::DeviceSize offsets[] = {0};
        commandBuffer.bindVertexBuffers(0, vertexBuffer, offsets);
        commandBuffer.draw(static_cast<uint32_t>(skyboxVertices.size()), 1, 0, 0);

        core::endDynamicRendering(commandBuffer);
    }

    vk::DescriptorSet SkyboxRenderer::createExternalDescriptorSet(vk::Buffer externalCameraUBO,
                                                                   vk::DescriptorPool externalPool) const
    {
        if (!initialized || !externalCameraUBO || !externalPool)
            return {};

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = externalPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;

        vk::DescriptorSet outSet = device.getLogicalDevice().allocateDescriptorSets(allocInfo)[0];

        vk::DescriptorBufferInfo uboBufferInfo{};
        uboBufferInfo.buffer = externalCameraUBO;
        uboBufferInfo.offset = 0;
        uboBufferInfo.range = sizeof(UniformBufferObject);

        vk::WriteDescriptorSet uboWrite{};
        uboWrite.dstSet = outSet;
        uboWrite.dstBinding = 0;
        uboWrite.dstArrayElement = 0;
        uboWrite.descriptorType = vk::DescriptorType::eUniformBuffer;
        uboWrite.descriptorCount = 1;
        uboWrite.pBufferInfo = &uboBufferInfo;

        vk::DescriptorImageInfo imageInfo{};
        imageInfo.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        imageInfo.imageView = skyboxImage.imageView;
        imageInfo.sampler = skyboxImage.sampler;

        vk::WriteDescriptorSet imageWrite{};
        imageWrite.dstSet = outSet;
        imageWrite.dstBinding = 1;
        imageWrite.dstArrayElement = 0;
        imageWrite.descriptorType = vk::DescriptorType::eCombinedImageSampler;
        imageWrite.descriptorCount = 1;
        imageWrite.pImageInfo = &imageInfo;

        std::array<vk::WriteDescriptorSet, 2> descriptorWrites = {uboWrite, imageWrite};
        device.getLogicalDevice().updateDescriptorSets(descriptorWrites, nullptr);

        return outSet;
    }

    void SkyboxRenderer::updateUniformBuffer(uint32_t imageIndex, const glm::mat4& viewMatrix,
                                             const glm::mat4& projectionMatrix) const
    {
        UniformBufferObject ubo;
        ubo.view = viewMatrix;
        ubo.projection = projectionMatrix;

        uniformBuffers.write(imageIndex, &ubo, sizeof(ubo));
    }

    void SkyboxRenderer::cleanUp()
    {
        if (!initialized)
        {
            return;
        }

        device.getLogicalDevice().destroyBuffer(vertexBuffer);
        device.getMemoryManager().free(vertexBufferAllocation); vertexBufferAllocation = {};
        vertexBuffer = nullptr;

        destroyFrameResources();

        device.getLogicalDevice().destroyPipeline(graphicsPipeline);
        graphicsPipeline = nullptr;

        device.getLogicalDevice().destroyPipelineLayout(pipelineLayout);
        pipelineLayout = nullptr;

        device.getLogicalDevice().destroyDescriptorSetLayout(descriptorSetLayout);
        descriptorSetLayout = nullptr;

        initialized = false;
    }

    void SkyboxRenderer::cleanUpShader()
    {
        skyboxShader->cleanUp();
    }
}
