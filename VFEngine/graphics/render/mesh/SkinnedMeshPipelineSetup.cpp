#include "SkinnedMeshPipeline.hpp"
#include "../ibl/DefaultIBLTextureFactory.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/Shader.hpp"
#include "../../core/OffScreen.hpp"
#include "print/Log.hpp"

namespace render::mesh
{
    void SkinnedMeshPipeline::createDescriptorSetLayouts()
    {
        {
            std::vector<vk::DescriptorSetLayoutBinding> bindings(4);

            bindings[0].binding = 0;
            bindings[0].descriptorType = vk::DescriptorType::eUniformBuffer;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;

            bindings[1].binding = 1;
            bindings[1].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            bindings[1].descriptorCount = 1;
            bindings[1].stageFlags = vk::ShaderStageFlagBits::eFragment;

            bindings[2].binding = 2;
            bindings[2].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            bindings[2].descriptorCount = 1;
            bindings[2].stageFlags = vk::ShaderStageFlagBits::eFragment;

            bindings[3].binding = 3;
            bindings[3].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            bindings[3].descriptorCount = 1;
            bindings[3].stageFlags = vk::ShaderStageFlagBits::eFragment;

            vk::DescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
            layoutInfo.pBindings = bindings.data();

            cameraIBLDescriptorSetLayout = device.getLogicalDevice().createDescriptorSetLayout(layoutInfo);
        }

        {
            vk::DescriptorSetLayoutBinding textureBinding{};
            textureBinding.binding = 0;
            textureBinding.descriptorType = vk::DescriptorType::eCombinedImageSampler;
            textureBinding.descriptorCount = 16;
            textureBinding.stageFlags = vk::ShaderStageFlagBits::eFragment;

            vk::DescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.bindingCount = 1;
            layoutInfo.pBindings = &textureBinding;

            textureDescriptorSetLayout = device.getLogicalDevice().createDescriptorSetLayout(layoutInfo);
        }

        {
            vk::DescriptorSetLayoutBinding boneBinding{};
            boneBinding.binding = 0;
            boneBinding.descriptorType = vk::DescriptorType::eStorageBuffer;
            boneBinding.descriptorCount = 1;
            boneBinding.stageFlags = vk::ShaderStageFlagBits::eVertex;

            vk::DescriptorSetLayoutCreateInfo layoutInfo{};
            layoutInfo.bindingCount = 1;
            layoutInfo.pBindings = &boneBinding;

            boneDescriptorSetLayout = device.getLogicalDevice().createDescriptorSetLayout(layoutInfo);
        }
    }

    void SkinnedMeshPipeline::createDescriptorPools()
    {
        const uint32_t imageCount = swapChain.getImageCount();

        {
            std::array<vk::DescriptorPoolSize, 2> poolSizes{};
            poolSizes[0].type = vk::DescriptorType::eUniformBuffer;
            poolSizes[0].descriptorCount = imageCount;
            poolSizes[1].type = vk::DescriptorType::eCombinedImageSampler;
            poolSizes[1].descriptorCount = imageCount * 3; // irradiance, prefilter, brdfLUT

            vk::DescriptorPoolCreateInfo poolInfo{};
            poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
            poolInfo.pPoolSizes = poolSizes.data();
            poolInfo.maxSets = imageCount;

            cameraIBLDescriptorPool = device.getLogicalDevice().createDescriptorPool(poolInfo);
        }

        {
            vk::DescriptorPoolSize poolSize{};
            poolSize.type = vk::DescriptorType::eCombinedImageSampler;
            poolSize.descriptorCount = 16;

            vk::DescriptorPoolCreateInfo poolInfo{};
            poolInfo.poolSizeCount = 1;
            poolInfo.pPoolSizes = &poolSize;
            poolInfo.maxSets = 1;

            textureDescriptorPool = device.getLogicalDevice().createDescriptorPool(poolInfo);
        }

        {
            vk::DescriptorPoolSize poolSize{};
            poolSize.type = vk::DescriptorType::eStorageBuffer;
            poolSize.descriptorCount = imageCount;

            vk::DescriptorPoolCreateInfo poolInfo{};
            poolInfo.poolSizeCount = 1;
            poolInfo.pPoolSizes = &poolSize;
            poolInfo.maxSets = imageCount;

            boneDescriptorPool = device.getLogicalDevice().createDescriptorPool(poolInfo);
        }
    }

    void SkinnedMeshPipeline::createCameraUBO()
    {
        cameraBuffers.create(device, swapChain.getImageCount(), sizeof(CameraUBO),
                             vk::BufferUsageFlagBits::eUniformBuffer);
    }

    void SkinnedMeshPipeline::createBoneSSBO()
    {
        boneBuffers.create(device, swapChain.getImageCount(), sizeof(BoneMatricesSSBO),
                           vk::BufferUsageFlagBits::eStorageBuffer);

        for (glm::mat4& boneMatrix : bones.boneMatrices)
        {
            boneMatrix = glm::mat4(1.0f);
        }
        bones.activeBoneCount = 0;
    }

    void SkinnedMeshPipeline::createDescriptorSets()
    {
        {
            const std::vector<vk::DescriptorSetLayout> layouts(swapChain.getImageCount(), cameraIBLDescriptorSetLayout);
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = cameraIBLDescriptorPool;
            allocInfo.descriptorSetCount = static_cast<uint32_t>(layouts.size());
            allocInfo.pSetLayouts = layouts.data();

            cameraIBLDescriptorSets = device.getLogicalDevice().allocateDescriptorSets(allocInfo);

            // Bindings 1-3, in the order of the layout: irradiance, prefilter, BRDF LUT.
            const std::array<const ibl::ImageData*, 3> images = {
                &defaultIBLFactory->getIrradiance(), &defaultIBLFactory->getPrefilter(), &defaultIBLFactory->getBrdfLUT()
            };
            std::array<vk::DescriptorImageInfo, 3> imageInfos{};
            for (size_t i = 0; i < images.size(); ++i)
            {
                imageInfos[i].imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
                imageInfos[i].imageView = images[i]->imageView;
                imageInfos[i].sampler = images[i]->sampler;
            }

            for (uint32_t image = 0; image < cameraIBLDescriptorSets.size(); ++image)
            {
                vk::DescriptorBufferInfo cameraInfo{};
                cameraInfo.buffer = cameraBuffers.get(image);
                cameraInfo.offset = 0;
                cameraInfo.range = sizeof(CameraUBO);

                std::array<vk::WriteDescriptorSet, 4> descriptorWrites{};
                descriptorWrites[0].dstSet = cameraIBLDescriptorSets[image];
                descriptorWrites[0].dstBinding = 0;
                descriptorWrites[0].descriptorType = vk::DescriptorType::eUniformBuffer;
                descriptorWrites[0].descriptorCount = 1;
                descriptorWrites[0].pBufferInfo = &cameraInfo;
                for (uint32_t i = 0; i < imageInfos.size(); ++i)
                {
                    vk::WriteDescriptorSet& imageWrite = descriptorWrites[i + 1];
                    imageWrite.dstSet = cameraIBLDescriptorSets[image];
                    imageWrite.dstBinding = i + 1;
                    imageWrite.descriptorType = vk::DescriptorType::eCombinedImageSampler;
                    imageWrite.descriptorCount = 1;
                    imageWrite.pImageInfo = &imageInfos[i];
                }
                device.getLogicalDevice().updateDescriptorSets(descriptorWrites, nullptr);
            }
        }

        {
            const std::vector<vk::DescriptorSetLayout> layouts(swapChain.getImageCount(), boneDescriptorSetLayout);
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = boneDescriptorPool;
            allocInfo.descriptorSetCount = static_cast<uint32_t>(layouts.size());
            allocInfo.pSetLayouts = layouts.data();

            boneDescriptorSets = device.getLogicalDevice().allocateDescriptorSets(allocInfo);

            for (uint32_t image = 0; image < boneDescriptorSets.size(); ++image)
            {
                vk::DescriptorBufferInfo boneBufferInfo{};
                boneBufferInfo.buffer = boneBuffers.get(image);
                boneBufferInfo.offset = 0;
                boneBufferInfo.range = sizeof(BoneMatricesSSBO);

                vk::WriteDescriptorSet boneWrite{};
                boneWrite.dstSet = boneDescriptorSets[image];
                boneWrite.dstBinding = 0;
                boneWrite.descriptorType = vk::DescriptorType::eStorageBuffer;
                boneWrite.descriptorCount = 1;
                boneWrite.pBufferInfo = &boneBufferInfo;

                device.getLogicalDevice().updateDescriptorSets(boneWrite, nullptr);
            }
        }

        {
            vk::DescriptorSetAllocateInfo allocInfo{};
            allocInfo.descriptorPool = textureDescriptorPool;
            allocInfo.descriptorSetCount = 1;
            allocInfo.pSetLayouts = &textureDescriptorSetLayout;

            textureDescriptorSet = device.getLogicalDevice().allocateDescriptorSets(allocInfo)[0];

            std::array<vk::DescriptorImageInfo, 16> imageInfos;
            for (auto& info : imageInfos)
            {
                info.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
                info.imageView = defaultIBLFactory->getBrdfLUT().imageView;
                info.sampler = defaultIBLFactory->getBrdfLUT().sampler;
            }

            vk::WriteDescriptorSet textureWrite{};
            textureWrite.dstSet = textureDescriptorSet;
            textureWrite.dstBinding = 0;
            textureWrite.descriptorType = vk::DescriptorType::eCombinedImageSampler;
            textureWrite.descriptorCount = 16;
            textureWrite.pImageInfo = imageInfos.data();

            device.getLogicalDevice().updateDescriptorSets(textureWrite, nullptr);
        }
    }

    void SkinnedMeshPipeline::createPipelineLayout()
    {
        vk::PushConstantRange pushConstantRange{};
        pushConstantRange.stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment;
        pushConstantRange.offset = 0;
        pushConstantRange.size = sizeof(SkinnedMeshPushConstants);

        std::array<vk::DescriptorSetLayout, 3> setLayouts = {
            cameraIBLDescriptorSetLayout,
            textureDescriptorSetLayout,
            boneDescriptorSetLayout
        };

        vk::PipelineLayoutCreateInfo pipelineLayoutInfo{};
        pipelineLayoutInfo.setLayoutCount = static_cast<uint32_t>(setLayouts.size());
        pipelineLayoutInfo.pSetLayouts = setLayouts.data();
        pipelineLayoutInfo.pushConstantRangeCount = 1;
        pipelineLayoutInfo.pPushConstantRanges = &pushConstantRange;

        pipelineLayout = device.getLogicalDevice().createPipelineLayout(pipelineLayoutInfo);
    }

    void SkinnedMeshPipeline::createGraphicsPipeline()
    {
        graphicsPipeline = createPipelineVariant(vk::PolygonMode::eFill);
    }

    void SkinnedMeshPipeline::ensureWireframePipeline() const
    {
        if (wireframePipeline) return;
        // Mirrors WaterPipeline / TerrainMeshShaderPipeline: a second pipeline differing only in
        // polygonMode, sharing this pipeline's layout + shader. Built once on first wireframe use.
        wireframePipeline = createPipelineVariant(vk::PolygonMode::eLine);
    }

    vk::Pipeline SkinnedMeshPipeline::createPipelineVariant(vk::PolygonMode polygonMode) const
    {
        auto bindingDescription = SkinnedMeshVertexInput::getBindingDescription();
        auto attributeDescriptions = SkinnedMeshVertexInput::getAttributeDescriptions();

        vk::PipelineVertexInputStateCreateInfo vertexInputInfo{};
        vertexInputInfo.vertexBindingDescriptionCount = 1;
        vertexInputInfo.pVertexBindingDescriptions = &bindingDescription;
        vertexInputInfo.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributeDescriptions.size());
        vertexInputInfo.pVertexAttributeDescriptions = attributeDescriptions.data();

        vk::PipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.topology = vk::PrimitiveTopology::eTriangleList;
        inputAssembly.primitiveRestartEnable = VK_FALSE;

        vk::Viewport viewport{};
        viewport.x = 0.0f;
        viewport.y = 0.0f;
        viewport.width = static_cast<float>(swapChain.getSwapchainExtent().width);
        viewport.height = static_cast<float>(swapChain.getSwapchainExtent().height);
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;

        vk::Rect2D scissor{};
        scissor.offset = vk::Offset2D(0, 0);
        scissor.extent = swapChain.getSwapchainExtent();

        vk::PipelineViewportStateCreateInfo viewportState{};
        viewportState.viewportCount = 1;
        viewportState.pViewports = &viewport;
        viewportState.scissorCount = 1;
        viewportState.pScissors = &scissor;

        vk::PipelineRasterizationStateCreateInfo rasterizer{};
        rasterizer.depthClampEnable = VK_FALSE;
        rasterizer.rasterizerDiscardEnable = VK_FALSE;
        rasterizer.polygonMode = polygonMode;
        rasterizer.lineWidth = 1.0f;
        // A line-poly variant should not cull faces (so back edges of the wireframe still draw).
        rasterizer.cullMode = (polygonMode == vk::PolygonMode::eLine)
                                  ? vk::CullModeFlagBits::eNone
                                  : vk::CullModeFlagBits::eBack;
        rasterizer.frontFace = vk::FrontFace::eCounterClockwise;
        rasterizer.depthBiasEnable = VK_FALSE;

        vk::PipelineMultisampleStateCreateInfo multisampling{};
        multisampling.sampleShadingEnable = VK_FALSE;
        multisampling.rasterizationSamples = vk::SampleCountFlagBits::e1;

        vk::PipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.depthTestEnable = VK_TRUE;
        depthStencil.depthWriteEnable = VK_TRUE;
        depthStencil.depthCompareOp = vk::CompareOp::eLess;
        depthStencil.depthBoundsTestEnable = VK_FALSE;
        depthStencil.stencilTestEnable = VK_FALSE;

        vk::PipelineColorBlendAttachmentState colorBlendAttachment{};
        colorBlendAttachment.colorWriteMask = vk::ColorComponentFlagBits::eR |
            vk::ColorComponentFlagBits::eG |
            vk::ColorComponentFlagBits::eB |
            vk::ColorComponentFlagBits::eA;
        colorBlendAttachment.blendEnable = VK_FALSE;

        vk::PipelineColorBlendStateCreateInfo colorBlending{};
        colorBlending.logicOpEnable = VK_FALSE;
        colorBlending.attachmentCount = 1;
        colorBlending.pAttachments = &colorBlendAttachment;

        vk::GraphicsPipelineCreateInfo pipelineInfo{};
        pipelineInfo.stageCount = static_cast<uint32_t>(skinnedMeshShader->getShaderStages().size());
        pipelineInfo.pStages = skinnedMeshShader->getShaderStages().data();
        pipelineInfo.pVertexInputState = &vertexInputInfo;
        pipelineInfo.pInputAssemblyState = &inputAssembly;
        pipelineInfo.pViewportState = &viewportState;
        pipelineInfo.pRasterizationState = &rasterizer;
        pipelineInfo.pMultisampleState = &multisampling;
        pipelineInfo.pDepthStencilState = &depthStencil;
        pipelineInfo.pColorBlendState = &colorBlending;
        pipelineInfo.layout = pipelineLayout;
        pipelineInfo.subpass = 0;

        vk::Format colorFormat = swapChain.getSceneColorFormat();
        vk::Format depthFormat = swapChain.getSwapchainDepthStencilFormat();
        vk::PipelineRenderingCreateInfo renderingInfo{};
        renderingInfo.colorAttachmentCount = 1;
        renderingInfo.pColorAttachmentFormats = &colorFormat;
        renderingInfo.depthAttachmentFormat = depthFormat;
        pipelineInfo.pNext = &renderingInfo;

        return device.getLogicalDevice().createGraphicsPipeline(nullptr, pipelineInfo).value;
    }
}
