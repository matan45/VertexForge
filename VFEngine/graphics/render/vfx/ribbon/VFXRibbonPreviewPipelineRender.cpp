#include "VFXRibbonPreviewPipeline.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/SwapChain.hpp"
#include "../../../core/OffScreen.hpp"
#include "../../../core/Texture.hpp"
#include "../../../core/TextureReloadSource.hpp"
#include "../../../core/RenderManager.hpp"
#include "../../../core/DynamicRenderingHelpers.hpp"
#include "asset/AssetPathMatch.hpp"
#include "print/Log.hpp"
#include <filesystem>
#include <utility>

namespace render::vfx
{
    void VFXRibbonPreviewPipeline::updateCameraUBO(const glm::mat4& view, const glm::mat4& projection,
                                                     const glm::vec3& cameraPos, float time)
    {
        camera = VFXCameraUBO{};
        camera.view = view;
        camera.projection = projection;
        camera.cameraPos = cameraPos;
        camera.time = time;
    }

    void VFXRibbonPreviewPipeline::setRibbonSegments(uint32_t imageIndex, const std::vector<VFXRibbonSegmentData>& segments)
    {
        instanceBuffers.upload(device, core::RenderManager::getGlobalDeletionQueue(), imageIndex, segments);
        currentInstanceCount = static_cast<uint32_t>(segments.size());
    }

    void VFXRibbonPreviewPipeline::setTexture(const std::string& texturePath)
    {
        // A texture that could not be loaded is tried again.
        if (texturePath == currentTexturePath && (customTexture || texturePath.empty()))
        {
            return;
        }

        device.getLogicalDevice().waitIdle();

        customTexture.reset();
        currentTexturePath = texturePath; // also when it cannot be loaded: a reimport may repair it

        if (texturePath.empty() || !std::filesystem::exists(texturePath))
        {
            if (!texturePath.empty())
            {
                vfLogWarning("VFX ribbon preview texture not found: {}", texturePath);
            }
            updateDescriptorSets();
            return;
        }

        try
        {
            customTexture = std::make_unique<core::Texture>(device);
            if (!customTexture->loadTextureFromFile(texturePath, vk::Format::eR8G8B8A8Srgb, false))
            {
                customTexture.reset(); // it has no image to bind
            }
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to load VFX ribbon preview texture '{}': {}", texturePath, e.what());
            customTexture.reset();
        }

        updateDescriptorSets();
    }

    bool VFXRibbonPreviewPipeline::usesTexture(const std::string& path) const
    {
        return asset::isSameAsset(currentTexturePath, path);
    }

    bool VFXRibbonPreviewPipeline::reloadTexture(core::TextureReloadSource& source)
    {
        if (!source.matches(currentTexturePath)) return false;

        auto fresh = customTexture ? source.create(customTexture->getRequestedFormat())
                                   : source.create(vk::Format::eR8G8B8A8Srgb);
        if (!fresh) return false;

        const auto old = std::exchange(customTexture, std::move(fresh));
        updateDescriptorSets();
        return true;
    }

    void VFXRibbonPreviewPipeline::setRenderingConfig(float alphaClipThreshold, ::vfx::VFXBlendMode blendMode,
                                                        float ribbonWidth,
                                                        const glm::vec3& glowColor,
                                                        float emissiveIntensity,
                                                        float uvScrollSpeedU, float uvScrollSpeedV)
    {
        pushConstants.alphaClipThreshold = alphaClipThreshold;
        pushConstants.blendMode = ::vfx::blendModeToGpuValue(blendMode);
        pushConstants.ribbonWidth = ribbonWidth;
        pushConstants.glowColorR = glowColor.r;
        pushConstants.glowColorG = glowColor.g;
        pushConstants.glowColorB = glowColor.b;
        pushConstants.emissiveIntensity = emissiveIntensity;
        pushConstants.uvScrollSpeedU = uvScrollSpeedU;
        pushConstants.uvScrollSpeedV = uvScrollSpeedV;
    }

    void VFXRibbonPreviewPipeline::updateDescriptorSets()
    {
        vk::DescriptorImageInfo textureImageInfo{};
        textureImageInfo.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        if (customTexture)
        {
            textureImageInfo.imageView = customTexture->getImageView();
            textureImageInfo.sampler = customTexture->getSampler();
        }
        else
        {
            textureImageInfo.imageView = defaultTextureImageView;
            textureImageInfo.sampler = textureSampler;
        }

        for (uint32_t image = 0; image < descriptorSets.size(); ++image)
        {
            vk::DescriptorBufferInfo cameraInfo{};
            cameraInfo.buffer = cameraBuffers.get(image);
            cameraInfo.offset = 0;
            cameraInfo.range = sizeof(VFXCameraUBO);

            std::array<vk::WriteDescriptorSet, 2> descriptorWrites{};
            descriptorWrites[0].dstSet = descriptorSets[image];
            descriptorWrites[0].dstBinding = 0;
            descriptorWrites[0].descriptorType = vk::DescriptorType::eUniformBuffer;
            descriptorWrites[0].descriptorCount = 1;
            descriptorWrites[0].pBufferInfo = &cameraInfo;

            descriptorWrites[1].dstSet = descriptorSets[image];
            descriptorWrites[1].dstBinding = 1;
            descriptorWrites[1].descriptorType = vk::DescriptorType::eCombinedImageSampler;
            descriptorWrites[1].descriptorCount = 1;
            descriptorWrites[1].pImageInfo = &textureImageInfo;

            device.getLogicalDevice().updateDescriptorSets(descriptorWrites, nullptr);
        }
    }

    void VFXRibbonPreviewPipeline::recordCommandBuffer(const vk::CommandBuffer& commandBuffer,
                                                         uint32_t imageIndex) const
    {
        if (!initialized)
        {
            return;
        }

        auto colorAttach = core::colorClear(
            offscreenResources.colorImages[imageIndex].colorImageView,
            vk::ClearColorValue(std::array<float, 4>{0.1f, 0.1f, 0.1f, 1.0f}));
        auto depthAttach = core::depthClear(
            offscreenResources.depthImage.depthImageView, 1.0f, 0);

        core::DynamicRenderingInfo dynInfo{};
        dynInfo.extent = offscreenResources.extent;
        dynInfo.colorAttachments = {colorAttach};
        dynInfo.depthAttachment = depthAttach;

        core::beginDynamicRendering(commandBuffer, dynInfo);
        recordDraws(commandBuffer, imageIndex);
        core::endDynamicRendering(commandBuffer);
    }

    void VFXRibbonPreviewPipeline::recordDraws(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const
    {
        const vk::Buffer instanceBuffer = instanceBuffers.get(imageIndex);
        if (!initialized || currentInstanceCount == 0 || !instanceBuffer)
        {
            return;
        }

        cameraBuffers.write(imageIndex, &camera, sizeof(camera));

        // VK-1472: Multiply blend selects the dedicated variant; the others share the premultiplied pipeline.
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics,
                                   (pushConstants.blendMode == 3u && multiplyPipeline) ? multiplyPipeline : graphicsPipeline);

        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout,
                                          0, descriptorSets[imageIndex % descriptorSets.size()], nullptr);

        vk::Buffer vertexBuffers[] = {quadVertexBuffer, instanceBuffer};
        vk::DeviceSize offsets[] = {0, 0};
        commandBuffer.bindVertexBuffers(0, 2, vertexBuffers, offsets);

        commandBuffer.bindIndexBuffer(quadIndexBuffer, 0, vk::IndexType::eUint16);

        commandBuffer.pushConstants(pipelineLayout,
                                    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                                    0, sizeof(VFXRibbonPreviewPushConstants), &pushConstants);

        commandBuffer.drawIndexed(VFXConstants::QUAD_INDEX_COUNT, currentInstanceCount, 0, 0, 0);
    }
}
