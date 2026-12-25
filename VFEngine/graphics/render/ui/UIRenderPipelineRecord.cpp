#include "UIRenderPipeline.hpp"
#include "UITextureKeys.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/Shader.hpp"
#include "../../core/Texture.hpp"
#include "../../core/TextureReloadSource.hpp"
#include "../../core/OffScreen.hpp"
#include "../../core/DynamicRenderingHelpers.hpp"
#include "../../core/ImageUtilities.hpp"
#include "resource/Types.hpp"
#include "asset/AssetPathMatch.hpp"
#include "print/Log.hpp"
#include <filesystem>
#include <algorithm>
#include <unordered_set>
#include <utility>

namespace render::ui
{
    bool UIRenderPipeline::loadTexture(const std::string& texturePath)
    {
        if (textureCache.contains(texturePath)) return true;

        if (textureCache.size() >= MAX_UI_TEXTURES)
        {
            vfLogWarning("UI texture limit reached ({}), cannot load: {}", MAX_UI_TEXTURES, texturePath);
            return false;
        }

        if (!std::filesystem::exists(texturePath))
        {
            vfLogWarning("UI texture file not found: {}", texturePath);
            return false;
        }

        auto texture = std::make_unique<core::Texture>(device);
        texture->loadTextureFromFile(texturePath, vk::Format::eR8G8B8A8Unorm, false);

        if (!texture->getImageView())
        {
            vfLogError("Failed to load UI texture: {}", texturePath);
            return false;
        }

        uint32_t bindlessIndex = uiBindless.registerTexture(texturePath, texture->getImageView(), texture->getSampler());
        if (bindlessIndex == render::gpudriven::INVALID_TEXTURE_INDEX)
        {
            vfLogWarning("UI bindless table full, cannot register: {}", texturePath);
            return false;
        }

        TextureEntry entry;
        entry.texture = std::move(texture);
        entry.bindlessIndex = bindlessIndex;
        textureCache.emplace(texturePath, std::move(entry));

        return true;
    }

    bool UIRenderPipeline::usesTexture(const std::string& path) const
    {
        return std::any_of(textureCache.begin(), textureCache.end(),
            [&path](const auto& entry) { return asset::isSameAsset(entry.first, path); });
    }

    bool UIRenderPipeline::reloadTexture(core::TextureReloadSource& source)
    {
        bool reloaded = false;
        for (auto& [path, entry] : textureCache)
        {
            if (!source.matches(path)) continue;
            auto fresh = source.create(entry.texture->getRequestedFormat());
            if (!fresh) continue;

            uiBindless.updateTexture(entry.bindlessIndex, fresh->getImageView(), fresh->getSampler());
            entry.texture = std::move(fresh);
            reloaded = true;
        }
        return reloaded;
    }

    void UIRenderPipeline::registerExternalTexture(const std::string& key, uint32_t imageIndex,
                                                     vk::ImageView imageView, vk::Sampler externalSampler)
    {
        if (!initialized || !imageView || !externalSampler) return;
        if (imageIndex >= swapChain.getImageCount()) return;

        // Each (key, imageIndex) gets its own stable bindless slot, since the view can differ
        // per swapchain image. The per-image suffix keeps the slots distinct in the bindless
        // table (which dedups by path). Re-pointing the current image's slot is safe: RenderManager
        // waited imagesInFlight[imageIndex] before invoking the preRenderCallback that drives this,
        // and a frame only ever draws the slot of its own image (VK-1895, uploadInstances), so no
        // in-flight command buffer references the slot, and UpdateAfterBind permits the write.
        auto it = externalTextureCache.find(key);
        if (it != externalTextureCache.end())
        {
            auto& entry = it->second;
            if (imageIndex >= entry.bindlessIndices.size())
            {
                // VK-1895: the swapchain was recreated with more images than this entry was made for.
                entry.bindlessIndices.resize(swapChain.getImageCount(), render::gpudriven::INVALID_TEXTURE_INDEX);
                entry.imageViews.resize(swapChain.getImageCount());
                entry.samplers.resize(swapChain.getImageCount());
            }

            if (entry.bindlessIndices[imageIndex] == render::gpudriven::INVALID_TEXTURE_INDEX)
            {
                entry.bindlessIndices[imageIndex] =
                    uiBindless.registerTexture(key + "#" + std::to_string(imageIndex), imageView, externalSampler);
                entry.imageViews[imageIndex] = imageView;
                entry.samplers[imageIndex] = externalSampler;
            }
            else if (entry.imageViews[imageIndex] != imageView || entry.samplers[imageIndex] != externalSampler)
            {
                uiBindless.updateTexture(entry.bindlessIndices[imageIndex], imageView, externalSampler);
                entry.imageViews[imageIndex] = imageView;
                entry.samplers[imageIndex] = externalSampler;
            }
            return;
        }

        if (externalTextureCache.size() >= MAX_EXTERNAL_TEXTURES)
        {
            // Silent drop here means a synthetic RTT/plugin UIImage renders nothing (the record
            // path skips unregistered synthetic keys) with no diagnostic — warn once per key.
            static std::unordered_set<std::string> warnedKeys;
            if (warnedKeys.insert(key).second)
                vfLogWarning("UI external texture cache full ({}), dropping '{}'. Raise "
                             "MAX_EXTERNAL_TEXTURES or unregister unused RTT/plugin textures.",
                             MAX_EXTERNAL_TEXTURES, key);
            return;
        }

        ExternalTextureEntry entry;
        entry.bindlessIndices.assign(swapChain.getImageCount(), render::gpudriven::INVALID_TEXTURE_INDEX);
        entry.imageViews.resize(swapChain.getImageCount());
        entry.samplers.resize(swapChain.getImageCount());
        entry.bindlessIndices[imageIndex] =
            uiBindless.registerTexture(key + "#" + std::to_string(imageIndex), imageView, externalSampler);
        entry.imageViews[imageIndex] = imageView;
        entry.samplers[imageIndex] = externalSampler;
        externalTextureCache[key] = std::move(entry);
    }

    void UIRenderPipeline::unregisterExternalTexture(const std::string& key)
    {
        auto it = externalTextureCache.find(key);
        if (it != externalTextureCache.end())
        {
            for (uint32_t i = 0; i < it->second.bindlessIndices.size(); ++i)
            {
                if (it->second.bindlessIndices[i] != render::gpudriven::INVALID_TEXTURE_INDEX)
                    uiBindless.unregisterTexture(key + "#" + std::to_string(i));
            }
            externalTextureCache.erase(it);
        }
    }

    void UIRenderPipeline::clearExternalTextures()
    {
        for (auto& [key, entry] : externalTextureCache)
        {
            for (uint32_t i = 0; i < entry.bindlessIndices.size(); ++i)
            {
                if (entry.bindlessIndices[i] != render::gpudriven::INVALID_TEXTURE_INDEX)
                    uiBindless.unregisterTexture(key + "#" + std::to_string(i));
            }
        }
        externalTextureCache.clear();
    }

    void UIRenderPipeline::setUIImageDrawList(const std::vector<UIImageRenderData>& images)
    {
        scissorGroups.clear();
        totalInstanceCount = 0;
        preparedInstances.clear();
        externalRefs.clear();

        if (images.empty()) return;

        preparedInstances.reserve(images.size());

        UIScissorGroup* currentGroup = nullptr;
        glm::ivec4 currentScissor{-1};

        for (const auto& image : images)
        {
            if (image.texturePath.empty()) continue;

            std::string resolvedPath = image.texturePath;

            uint32_t textureIndex = 0;
            if (isSyntheticUITextureKey(resolvedPath) || externalTextureCache.contains(resolvedPath))
            {
                // VK-1895: this runs on the main thread, before the frame's swapchain image is acquired, so
                // the image's slot is looked up later, in uploadInstances. A texture that is not registered
                // by then draws nothing.
                externalRefs.push_back({static_cast<uint32_t>(preparedInstances.size()), resolvedPath});
            }
            else
            {
                // A file texture that fails to load/register (e.g. the bindless table is
                // saturated) falls back to the white default at index 0, so the element
                // keeps its place in the layout instead of silently vanishing.
                textureIndex = loadTexture(resolvedPath)
                    ? textureCache.at(resolvedPath).bindlessIndex
                    : 0;
            }

            glm::ivec4 scissorKey{
                static_cast<int32_t>(image.scissorRect.x), static_cast<int32_t>(image.scissorRect.y),
                static_cast<int32_t>(image.scissorRect.z), static_cast<int32_t>(image.scissorRect.w)
            };

            if (!currentGroup || scissorKey != currentScissor || currentGroup->overlay != image.overlay)
            {
                scissorGroups.emplace_back();
                currentGroup = &scissorGroups.back();
                currentGroup->scissorRect = glm::vec4(scissorKey);
                currentGroup->overlay = image.overlay;
                currentScissor = scissorKey;
            }

            // Bindless: texture no longer splits batches. Batches break only on stencil state.
            bool canExtend = false;
            if (!currentGroup->batches.empty())
            {
                auto& lastBatch = currentGroup->batches.back();
                canExtend = (lastBatch.stencilOp == image.stencilOp
                          && lastBatch.stencilRef == image.stencilRef
                          && lastBatch.discardColor == image.discardColor
                          && lastBatch.alphaThreshold == image.alphaThreshold);
            }

            UIImageInstance inst{};
            inst.posAndSize = glm::vec4(image.position, image.size);
            inst.colorTint = image.colorTint;
            inst.uvRect = image.uvRect;
            inst.textureIndex = textureIndex;

            if (canExtend)
            {
                currentGroup->batches.back().instanceCount++;
            }
            else
            {
                UITextureBatch batch;
                batch.firstInstance = static_cast<uint32_t>(preparedInstances.size());
                batch.instanceCount = 1;
                batch.stencilOp = image.stencilOp;
                batch.stencilRef = image.stencilRef;
                batch.discardColor = image.discardColor;
                batch.alphaThreshold = image.alphaThreshold;
                currentGroup->batches.push_back(std::move(batch));
            }

            preparedInstances.push_back(inst);
        }

        totalInstanceCount = static_cast<uint32_t>(preparedInstances.size());
    }

    void UIRenderPipeline::uploadInstances(uint32_t imageIndex)
    {
        if (!initialized || preparedInstances.empty()) return;

        if (externalRefs.empty())
        {
            bufferManager.updateInstanceBuffer(imageIndex, preparedInstances);
            return;
        }

        resolveExternalInstances(preparedInstances, externalRefs, imageIndex,
            [this](const std::string& key) -> const std::vector<uint32_t>*
            {
                const auto it = externalTextureCache.find(key);
                return it != externalTextureCache.end() ? &it->second.bindlessIndices : nullptr;
            },
            resolvedInstances);
        bufferManager.updateInstanceBuffer(imageIndex, resolvedInstances);
    }

    void UIRenderPipeline::recordCommandBuffer(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const
    {
        const vk::Buffer instanceBuffer = bufferManager.getInstanceBuffer(imageIndex);
        if (!initialized || totalInstanceCount == 0 || !instanceBuffer) return;

        bool hasDisplay = !offscreenResources.displayColorImages.empty();
        auto& colorSrc = hasDisplay ? offscreenResources.displayColorImages : offscreenResources.colorImages;

        core::ImageUtilities::transitionImageLayout(commandBuffer,
            colorSrc[imageIndex].colorImage,
            vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageAspectFlagBits::eColor);

        auto colorAttach = core::colorLoad(colorSrc[imageIndex].colorImageView);
        auto stencilAttach = core::stencilClear(offscreenResources.uiStencilImage.stencilImageView, 0);

        core::DynamicRenderingInfo info{};
        info.extent = swapChain.getDisplayExtent();
        info.colorAttachments = {colorAttach};
        info.stencilAttachment = stencilAttach;

        core::beginDynamicRendering(commandBuffer, info);

        // The UI pipelines now use a dynamic viewport (VK-1435); set it here too so this
        // (display-extent) path stays valid. Behavior-preserving: same extent as before.
        vk::Viewport viewport{0.0f, 0.0f,
                              static_cast<float>(swapChain.getDisplayExtent().width),
                              static_cast<float>(swapChain.getDisplayExtent().height),
                              0.0f, 1.0f};
        commandBuffer.setViewport(0, 1, &viewport);

        vk::Pipeline currentPipeline = nullptr;

        vk::Buffer vertexBuffers[] = {bufferManager.getQuadVertexBuffer(), instanceBuffer};
        vk::DeviceSize offsets[] = {0, 0};
        commandBuffer.bindVertexBuffers(0, 2, vertexBuffers, offsets);
        commandBuffer.bindIndexBuffer(bufferManager.getQuadIndexBuffer(), 0, vk::IndexType::eUint16);

        // Bind the UI bindless texture table once for the whole pass; batches index into it.
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout, 0,
                                         uiBindless.getDescriptorSet(), nullptr);

        glm::vec2 viewportSize(static_cast<float>(swapChain.getDisplayExtent().width),
                               static_cast<float>(swapChain.getDisplayExtent().height));

        for (const auto& group : scissorGroups)
        {
            vk::Rect2D scissor{};
            if (group.scissorRect.z > 0.0f && group.scissorRect.w > 0.0f)
            {
                scissor.offset.x = static_cast<int32_t>(group.scissorRect.x);
                scissor.offset.y = static_cast<int32_t>(group.scissorRect.y);
                scissor.extent.width = static_cast<uint32_t>(group.scissorRect.z);
                scissor.extent.height = static_cast<uint32_t>(group.scissorRect.w);
            }
            else
            {
                scissor.offset = vk::Offset2D{0, 0};
                scissor.extent = swapChain.getDisplayExtent();
            }
            commandBuffer.setScissor(0, 1, &scissor);

            for (const auto& batch : group.batches)
            {
                vk::Pipeline targetPipeline;
                switch (batch.stencilOp)
                {
                case UIStencilOp::Write:  targetPipeline = batch.discardColor ? pipelineStencilIncNoColor : pipelineStencilIncColor; break;
                case UIStencilOp::Test:   targetPipeline = pipelineStencilTest; break;
                case UIStencilOp::Restore: targetPipeline = pipelineStencilDecNoColor; break;
                default: targetPipeline = pipelineNormal; break;
                }

                if (targetPipeline != currentPipeline)
                {
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, targetPipeline);
                    currentPipeline = targetPipeline;
                }

                if (batch.stencilOp != UIStencilOp::None)
                    commandBuffer.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, batch.stencilRef);

                UIPushConstants pushConstants{};
                pushConstants.viewportSize = viewportSize;
                pushConstants.alphaThreshold = batch.alphaThreshold;
                pushConstants.flags = (batch.stencilOp == UIStencilOp::Write) ? 1u : 0u;

                commandBuffer.pushConstants(pipelineLayout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                                             0, sizeof(UIPushConstants), &pushConstants);
                commandBuffer.drawIndexed(6, batch.instanceCount, 0, 0, batch.firstInstance);
                render::FrameDrawStats::count(render::DrawCategory::UI);
            }
        }

        core::endDynamicRendering(commandBuffer);

        core::ImageUtilities::transitionImageLayout(commandBuffer,
            colorSrc[imageIndex].colorImage,
            vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::ImageAspectFlagBits::eColor);
    }

    void UIRenderPipeline::recordCommandBufferGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex,
                                                           bool overlayPass) const
    {
        // Main swapchain UI path: record at the display extent (byte-identical to the previous
        // hardcoded behavior, now that the viewport is a dynamic state set to the same extent).
        recordCommandBufferGraphManaged(commandBuffer, imageIndex, swapChain.getDisplayExtent(), overlayPass);
    }

    void UIRenderPipeline::recordCommandBufferGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex,
                                                           vk::Extent2D targetExtent, bool overlayPass) const
    {
        const vk::Buffer instanceBuffer = bufferManager.getInstanceBuffer(imageIndex);
        if (!initialized || totalInstanceCount == 0 || !instanceBuffer) return;

        bool anyGroupInPass = false;
        for (const auto& group : scissorGroups)
        {
            if (group.overlay == overlayPass) { anyGroupInPass = true; break; }
        }
        if (!anyGroupInPass) return;

        bool hasDisplay = !offscreenResources.displayColorImages.empty();
        auto& colorSrc = hasDisplay ? offscreenResources.displayColorImages : offscreenResources.colorImages;

        auto colorAttach = core::colorLoad(colorSrc[imageIndex].colorImageView);
        auto stencilAttach = core::stencilClear(offscreenResources.uiStencilImage.stencilImageView, 0);

        core::DynamicRenderingInfo info{};
        info.extent = targetExtent;
        info.colorAttachments = {colorAttach};
        info.stencilAttachment = stencilAttach;

        core::beginDynamicRendering(commandBuffer, info);

        // Dynamic viewport matches the render extent (full target, y-down). The main path passes
        // the display extent, so this reproduces the previously-baked static viewport exactly.
        vk::Viewport viewport{0.0f, 0.0f,
                              static_cast<float>(targetExtent.width), static_cast<float>(targetExtent.height),
                              0.0f, 1.0f};
        commandBuffer.setViewport(0, 1, &viewport);

        vk::Pipeline currentPipeline = nullptr;

        vk::Buffer vertexBuffers[] = {bufferManager.getQuadVertexBuffer(), instanceBuffer};
        vk::DeviceSize offsets[] = {0, 0};
        commandBuffer.bindVertexBuffers(0, 2, vertexBuffers, offsets);
        commandBuffer.bindIndexBuffer(bufferManager.getQuadIndexBuffer(), 0, vk::IndexType::eUint16);

        // Bind the UI bindless texture table once for the whole pass; batches index into it.
        commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout, 0,
                                         uiBindless.getDescriptorSet(), nullptr);

        glm::vec2 viewportSize(static_cast<float>(targetExtent.width),
                               static_cast<float>(targetExtent.height));

        for (const auto& group : scissorGroups)
        {
            if (group.overlay != overlayPass) continue;

            vk::Rect2D scissor{};
            if (group.scissorRect.z > 0.0f && group.scissorRect.w > 0.0f)
            {
                scissor.offset.x = static_cast<int32_t>(group.scissorRect.x);
                scissor.offset.y = static_cast<int32_t>(group.scissorRect.y);
                scissor.extent.width = static_cast<uint32_t>(group.scissorRect.z);
                scissor.extent.height = static_cast<uint32_t>(group.scissorRect.w);
            }
            else
            {
                scissor.offset = vk::Offset2D{0, 0};
                scissor.extent = targetExtent;
            }
            commandBuffer.setScissor(0, 1, &scissor);

            for (const auto& batch : group.batches)
            {
                vk::Pipeline targetPipeline;
                switch (batch.stencilOp)
                {
                case UIStencilOp::Write:  targetPipeline = batch.discardColor ? pipelineStencilIncNoColor : pipelineStencilIncColor; break;
                case UIStencilOp::Test:   targetPipeline = pipelineStencilTest; break;
                case UIStencilOp::Restore: targetPipeline = pipelineStencilDecNoColor; break;
                default: targetPipeline = pipelineNormal; break;
                }

                if (targetPipeline != currentPipeline)
                {
                    commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, targetPipeline);
                    currentPipeline = targetPipeline;
                }

                if (batch.stencilOp != UIStencilOp::None)
                    commandBuffer.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, batch.stencilRef);

                UIPushConstants pushConstants{};
                pushConstants.viewportSize = viewportSize;
                pushConstants.alphaThreshold = batch.alphaThreshold;
                pushConstants.flags = (batch.stencilOp == UIStencilOp::Write) ? 1u : 0u;

                commandBuffer.pushConstants(pipelineLayout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                                             0, sizeof(UIPushConstants), &pushConstants);
                commandBuffer.drawIndexed(6, batch.instanceCount, 0, 0, batch.firstInstance);
                render::FrameDrawStats::count(render::DrawCategory::UI);
            }
        }

        core::endDynamicRendering(commandBuffer);
    }
}
