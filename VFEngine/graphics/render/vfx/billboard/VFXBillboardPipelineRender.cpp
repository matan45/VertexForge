#include "VFXBillboardPipeline.hpp"
#include "../quad/VFXQuadData.hpp"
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
    void VFXBillboardPipeline::updateCameraUBO(const glm::mat4& view, const glm::mat4& projection,
                                                const glm::vec3& cameraPos, float time)
    {
        camera = VFXCameraUBO{};
        camera.view = view;
        camera.projection = projection;
        camera.cameraPos = cameraPos;
        camera.time = time;
    }

    void VFXBillboardPipeline::setParticleInstances(uint32_t imageIndex, const std::vector<VFXInstanceData>& instances)
    {
        instanceBuffers.upload(device, core::RenderManager::getGlobalDeletionQueue(), imageIndex, instances);
        currentInstanceCount = static_cast<uint32_t>(instances.size());
    }

    void VFXBillboardPipeline::setTexture(const std::string& texturePath)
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
                vfLogWarning("VFX texture not found: {}", texturePath);
            }
            updateDescriptorSets();
            return;
        }

        try
        {
            customTexture = std::make_unique<core::Texture>(device);
            if (customTexture->loadTextureFromFile(texturePath, vk::Format::eR8G8B8A8Srgb, false))
            {
                vfLogInfo("VFX texture loaded: {}", texturePath);
            }
            else
            {
                customTexture.reset(); // it has no image to bind
            }
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to load VFX texture '{}': {}", texturePath, e.what());
            customTexture.reset();
        }

        updateDescriptorSets();
    }

    bool VFXBillboardPipeline::usesTexture(const std::string& path) const
    {
        return asset::isSameAsset(currentTexturePath, path);
    }

    bool VFXBillboardPipeline::reloadTexture(core::TextureReloadSource& source)
    {
        if (!source.matches(currentTexturePath)) return false;

        auto fresh = customTexture ? source.create(customTexture->getRequestedFormat())
                                   : source.create(vk::Format::eR8G8B8A8Srgb);
        if (!fresh) return false;

        const auto old = std::exchange(customTexture, std::move(fresh));
        updateDescriptorSets();
        return true;
    }

    void VFXBillboardPipeline::setFlipbookConfig(const VFXFlipbookConfig& config)
    {
        flipbookPC.flipbookRows = static_cast<float>(std::max(config.rows, 1));
        flipbookPC.flipbookColumns = static_cast<float>(std::max(config.columns, 1));
        flipbookPC.alphaClipThreshold = config.alphaClipThreshold;
        flipbookPC.blendMode = ::vfx::blendModeToGpuValue(config.blendMode);
        flipbookPC.renderMode = static_cast<uint32_t>(config.renderMode);
        flipbookPC.stretchMultiplier = config.stretchMultiplier;
        flipbookPC.glowColorR = config.glowColor.r;
        flipbookPC.glowColorG = config.glowColor.g;
        flipbookPC.glowColorB = config.glowColor.b;
        flipbookPC.emissiveIntensity = config.emissiveIntensity;
        flipbookPC.uvScrollSpeedU = config.uvScrollSpeedU;
        flipbookPC.uvScrollSpeedV = config.uvScrollSpeedV;
        flipbookPC.frameBlendMode = frameBlendModeFor(config.frameBlend, config.frameRate);
    }

    void VFXBillboardPipeline::recordCommandBuffer(const vk::CommandBuffer& commandBuffer,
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

    void VFXBillboardPipeline::recordDraws(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const
    {
        const vk::Buffer instanceBuffer = instanceBuffers.get(imageIndex);
        if (!initialized || currentInstanceCount == 0 || !instanceBuffer)
        {
            return;
        }

        cameraBuffers.write(imageIndex, &camera, sizeof(camera));

        // VK-1472: Multiply emitters bind the dedicated Multiply blend pipeline (shares the layout).
        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics,
                                   (flipbookPC.blendMode == 3u && multiplyPipeline) ? multiplyPipeline : graphicsPipeline);

        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout,
                                          0, descriptorSets[imageIndex % descriptorSets.size()], nullptr);

        vk::Buffer vertexBuffers[] = {quadVertexBuffer, instanceBuffer};
        vk::DeviceSize offsets[] = {0, 0};
        commandBuffer.bindVertexBuffers(0, 2, vertexBuffers, offsets);

        commandBuffer.bindIndexBuffer(quadIndexBuffer, 0, vk::IndexType::eUint16);

        commandBuffer.pushConstants(pipelineLayout,
                                    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                                    0, sizeof(VFXFlipbookPushConstants), &flipbookPC);

        commandBuffer.drawIndexed(VFXConstants::QUAD_INDEX_COUNT, currentInstanceCount, 0, 0, 0);
        render::FrameDrawStats::count(render::DrawCategory::VFX);
    }
}
