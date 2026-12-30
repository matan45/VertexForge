#include "GPUDrivenRenderer.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "scene/BindlessTextureManager.hpp"
#include "scene/TextureStreamManager.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <limits>
#include <string_view>
#include <unordered_map>

namespace render::gpudriven
{
    void GPUDrivenRenderer::initBillboardSubsystems(vk::DescriptorSetLayout iblDescriptorSetLayout,
                                                      const std::vector<vk::Format>& colorFormats, vk::Format depthFormat)
    {
        billboard.bufferManager = std::make_unique<BillboardBufferManager>();
        billboard.bufferManager->init(device);

        billboard.streamManager = std::make_unique<BillboardStreamManager>();
        billboard.streamManager->init(device);

        billboard.meshShaderPipeline = std::make_unique<BillboardMeshShaderPipeline>();
        billboard.meshShaderPipeline->init(
            device,
            vk::DescriptorSetLayout{},  // Camera layout created internally
            bindlessTextures->getDescriptorSetLayout(),
            colorFormats, depthFormat
        );

        if (billboard.meshShaderPipeline->isInitialized())
        {
            // Wire up instance buffer descriptors
            billboard.meshShaderPipeline->updateInstanceDescriptors(
                billboard.bufferManager->getInstanceBuffer(),
                billboard.bufferManager->getCountBuffer()
            );

            // Wire up camera UBO
            billboard.meshShaderPipeline->updateCameraDescriptor(cameraBuffer->getBuffer());

            // Wire up bindless texture descriptor
            billboard.meshShaderPipeline->updateSharedDescriptors(
                bindlessTextures->getDescriptorSet()
            );

            billboard.initialized = true;
            vfLogInfo("GPUDrivenRenderer: Billboard subsystems initialized");
        }
        else
        {
            vfLogError("GPUDrivenRenderer: Failed to initialize billboard subsystems");
        }
    }

    void GPUDrivenRenderer::updateBillboards(const std::vector<BillboardInstanceGPU>& instances)
    {
        if (!initialized || !billboard.initialized) return;

        billboard.stats.totalInstances = static_cast<uint32_t>(instances.size());

        if (instances.empty())
        {
            billboard.bufferManager->clear();
            billboard.stats.visibleInstances = 0;
            return;
        }

        billboard.bufferManager->setInstances(instances);
    }

    void GPUDrivenRenderer::updateBillboards(std::vector<BillboardInstanceGPU> instances,
                                              const std::vector<std::string>& texturePaths)
    {
        if (!initialized || !billboard.initialized) return;

        // Many markers share a texture, so each path is resolved and reported once.
        struct Use
        {
            uint32_t slot = 0; // the default texture
            float distance = std::numeric_limits<float>::max();
        };
        std::unordered_map<std::string_view, Use> uses;

        const size_t pathCount = std::min(instances.size(), texturePaths.size());
        for (size_t i = 0; i < instances.size(); ++i)
        {
            instances[i].bindlessTextureIndex = 0;
            if (i >= pathCount || texturePaths[i].empty()) continue;

            const auto [use, isNew] = uses.try_emplace(texturePaths[i]);
            if (isNew)
            {
                const uint32_t slot = resolveTextureSlot({texturePaths[i], true});
                if (slot != INVALID_TEXTURE_INDEX) use->second.slot = slot;
            }
            instances[i].bindlessTextureIndex = use->second.slot;
            // The camera is still the last frame's, which is good enough to choose a mip.
            use->second.distance = std::min(use->second.distance,
                                            glm::length(glm::vec3(instances[i].positionAndScale) - cachedCamera.position));
        }
        if (textureStreamManager)
        {
            for (const auto& [path, use] : uses) textureStreamManager->reportUse({path, true}, use.distance);
        }

        updateBillboards(instances);
    }

    void GPUDrivenRenderer::renderBillboardDraw(vk::CommandBuffer cmd, vk::DescriptorSet iblDescriptorSet,
                                                  float time, uint32_t screenWidth, uint32_t screenHeight)
    {
        if (!initialized || !billboard.initialized) return;

        uint32_t count = billboard.bufferManager->getInstanceCount();
        if (count == 0) return;

        // Update shared descriptor sets
        billboard.meshShaderPipeline->updateSharedDescriptors(
            bindlessTextures->getDescriptorSet()
        );

        // Set viewport and scissor
        float dispatchWidth, dispatchHeight;
        if (screenWidth > 0 && screenHeight > 0)
        {
            dispatchWidth = static_cast<float>(screenWidth);
            dispatchHeight = static_cast<float>(screenHeight);
        }
        else
        {
            auto extent = swapChain.getSwapchainExtent();
            dispatchWidth = static_cast<float>(extent.width);
            dispatchHeight = static_cast<float>(extent.height);
        }

        vk::Viewport viewport{0.0f, 0.0f, dispatchWidth, dispatchHeight, 0.0f, 1.0f};
        vk::Rect2D scissor{{0, 0}, {static_cast<uint32_t>(dispatchWidth), static_cast<uint32_t>(dispatchHeight)}};

        cmd.setViewport(0, 1, &viewport);
        cmd.setScissor(0, 1, &scissor);

        billboard.meshShaderPipeline->dispatch(cmd, count, time);

        billboard.stats.visibleInstances = count;
    }

}
