#include "TextPipeline.hpp"
#include "../../core/Device.hpp"
#include "../../core/SwapChain.hpp"
#include "../../core/Shader.hpp"
#include "../../core/OffScreen.hpp"
#include "../../core/DynamicRenderingHelpers.hpp"
#include "../../core/ImageUtilities.hpp"
#include "text/TextLayout.hpp"
#include "text/TextEffects.hpp"
#include "text/FontStyleFace.hpp"
#include "resource/Types.hpp"
#include <algorithm>

namespace render::text
{
    namespace
    {
        struct WorldFaceSlots
        {
            ::text::FaceSet faceSet;
            const resource::FontData* faces[8] = {};
            const std::string* keys[8] = {};
            uint32_t synthesizedBits[8] = {};
            float sdfEdge[8] = {};
            float sdfSmooth[8] = {};
            ::text::TextEffectInstance effect[8] = {};
            uint8_t fallbackCount = 0;
        };

        // A fallback slot is one layout actually populated. Every caller must test
        // the same range as resolveWorldGlyphSlot below, or a glyph can be batched
        // under the primary while still being styled as a fallback.
        bool isFallbackSlot(const WorldFaceSlots& slots, uint8_t faceIndex) noexcept
        {
            return faceIndex >= 4 &&
                   faceIndex < static_cast<uint8_t>(4 + slots.fallbackCount);
        }

        uint8_t resolveWorldGlyphSlot(const WorldFaceSlots& slots,
                                      uint8_t faceIndex) noexcept
        {
            if (faceIndex == 0) return 0;
            if (isFallbackSlot(slots, faceIndex)) return faceIndex;
            return 0;
        }
    }

    TextPipeline::TextPipeline(core::Device& device, core::SwapChain& swapChain,
                               core::OffscreenResources& offscreenResources)
        : device{device}
        , swapChain{swapChain}
        , offscreenResources{offscreenResources}
        , bufferManager{device}
        , fontCache{device}
    {
    }

    TextPipeline::~TextPipeline() = default;

    void TextPipeline::init()
    {
        loadShader();
        createDescriptorSetLayout();
        createDescriptorPool();

        bufferManager.init();
        fontCache.init();

        createDefaultDescriptorSet();
        createPipeline();

        initialized = true;
    }

    void TextPipeline::loadShader()
    {
        textShader = std::make_shared<core::Shader>(device);
        textShader->readShader("../../resources/shaders/text/text.glsl");
    }

    void TextPipeline::recreate()
    {
        device.getLogicalDevice().destroyPipeline(graphicsPipeline);
        device.getLogicalDevice().destroyPipelineLayout(pipelineLayout);

        createPipeline();
    }

    void TextPipeline::cleanUp()
    {
        auto& dev = device.getLogicalDevice();

        if (graphicsPipeline) dev.destroyPipeline(graphicsPipeline);
        if (pipelineLayout) dev.destroyPipelineLayout(pipelineLayout);

        fontDescriptorSets.clear();
        lastAtlasGeneration = fontCache.atlasGeneration();
        fontBatches.clear();
        preparedInstances.clear();
        totalInstanceCount = 0;

        if (descriptorPool)
        {
            dev.destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
        }
        if (descriptorSetLayout) dev.destroyDescriptorSetLayout(descriptorSetLayout);

        bufferManager.cleanUp();
        fontCache.cleanUp();

        if (textShader)
        {
            textShader->cleanUp();
            textShader.reset();
        }

        initialized = false;
    }

    void TextPipeline::updateCameraUBO(const glm::mat4& view, const glm::mat4& projection,
                                        const glm::vec3& cameraPos) const
    {
        bufferManager.updateCameraUBO(view, projection, cameraPos);
    }

    void TextPipeline::setTextDrawList(const std::vector<TextRenderData>& textEntities)
    {
        fontBatches.clear();
        preparedInstances.clear();
        totalInstanceCount = 0;

        // Ahead of the empty check: this also drains reimport invalidations, which must
        // happen whether or not there is world text on screen this frame.
        fontCache.processPendingLoads();
        refreshFontDescriptorSetsIfStale();

        if (textEntities.empty())
        {
            return;
        }

        // Request any fonts that aren't loaded yet
        for (const auto& textEntity : textEntities)
        {
            if (!textEntity.fontPath.empty())
            {
                fontCache.requestFont(textEntity.fontPath);
            }
        }

        // Group glyphs by their resolved atlas. A single entity may span its
        // primary, multiple fallback atlases, and procedural tofu.
        std::unordered_map<std::string, std::vector<TextCharInstance>> fontInstances;

        for (const auto& textEntity : textEntities)
        {
            // VK-1628: falls back to the default font when this one is missing or
            // still loading. Everything below keys off fontKey, never fontPath.
            // VK-1636: and to a real Bold / Italic sibling face when the family ships
            // one, in which case the shader stops synthesizing that axis. The world
            // text pipeline has no rich text, so one face per entity is enough.
            const uint32_t requestedStyleBits =
                ::text::styleBitsFromFontStyle(static_cast<uint8_t>(textEntity.fontStyle));
            const TextFontCache::StyledFontResolution styled =
                fontCache.resolveStyledFont(textEntity.fontPath, requestedStyleBits);

            const std::string& fontKey = *styled.key;
            const CachedFont* cached = fontCache.getFont(fontKey);
            if (!cached || !cached->fontData)
            {
                continue;
            }

            const auto& fontData = *cached->fontData;
            WorldFaceSlots slots;
            slots.faceSet.faces[0] = &fontData;
            slots.faces[0] = &fontData;
            slots.keys[0] = styled.key;
            slots.synthesizedBits[0] = styled.synthesizedBits;

            const std::string& regularPrimary =
                fontCache.resolveFontKey(textEntity.fontPath);
            const auto fallbacks = fontCache.resolveFallbackFaces(regularPrimary);
            slots.fallbackCount = fallbacks.count;
            for (uint8_t i = 0; i < fallbacks.count; ++i)
            {
                const uint8_t slot = static_cast<uint8_t>(4 + i);
                slots.faceSet.fallback[i] = fallbacks.faces[i];
                slots.faces[slot] = fallbacks.faces[i];
                slots.keys[slot] = fallbacks.keys[i];
                slots.synthesizedBits[slot] = requestedStyleBits;
            }

            for (uint8_t slot = 0; slot < 8; ++slot)
            {
                const resource::FontData* face = slots.faces[slot];
                if (!face) continue;

                slots.sdfEdge[slot] = face->sdfParams.edgeValue;
                slots.sdfSmooth[slot] = resource::sdfSmoothWidth(*face);
                const float effectScale =
                    static_cast<float>(face->metadata.baseFontSize) > 0.0f
                        ? textEntity.fontSize /
                            static_cast<float>(face->metadata.baseFontSize)
                        : 0.0f;
                slots.effect[slot] = ::text::buildTextEffectInstance(
                    textEntity.effects, effectScale, slots.sdfSmooth[slot] > 0.0f);
            }

            // VK-1637: the box rules - which box, which wrap width, which gate - are pure,
            // so they live in utilities/text where the CPU-only test suite can reach them;
            // this TU is Vulkan-bound. clipSupported is false because this pipeline issues
            // no vk::CommandBuffer::setScissor, so TextOverflow::Clip degrades to Overflow
            // while still round-tripping losslessly through the scene file.
            ::text::TextBoxRequest boxRequest;
            boxRequest.maxWidth = textEntity.maxWidth;
            boxRequest.rectHeight = textEntity.rectHeight;
            boxRequest.wordWrap = textEntity.wordWrap;
            boxRequest.overflow = static_cast<uint8_t>(textEntity.overflow);
            boxRequest.horizontal = textEntity.horizontalAlignment;
            boxRequest.vertical = textEntity.verticalAlignment;
            boxRequest.clipSupported = false;
            boxRequest.requireHeightForVAlign = true;
            const ::text::TextBoxPolicy box = ::text::resolveTextBox(boxRequest);

            // Layout text using shared text layout engine
            auto layout = ::text::layoutTextStyled(
                slots.faceSet,
                textEntity.text,
                {},
                textEntity.fontSize,
                box.wrapWidth,
                textEntity.lineSpacing,
                textEntity.letterSpacing
            );

            // VK-1637: per-line ellipsis, BEFORE alignment - the ordering UITextPipeline
            // uses, pinned by tests/test_textlayout_alignment.cpp - so a truncated line
            // centres on its truncated width rather than its original one. Being per-line,
            // it covers both wrap states: every wrapped line, or the single un-wrapped one.
            if (box.ellipsis)
            {
                ::text::applyEllipsis(layout, fontData, textEntity.fontSize,
                                      box.ellipsisWidth, textEntity.letterSpacing,
                                      ::text::baselineShiftForFaceSet(
                                          slots.faceSet, textEntity.fontSize));
                if (layout.glyphs.empty())
                {
                    // Before fontInstances[fontKey] below, so a fully truncated entity
                    // never creates an empty batch bucket.
                    continue;
                }
            }

            // VK-1632: alignment lives in utilities/text now, shared with UITextPipeline.
            const auto lineMetrics = ::text::computeLineMetrics(
                slots.faceSet, textEntity.fontSize, textEntity.lineSpacing);

            ::text::AlignParams alignParams;
            alignParams.horizontal = box.horizontal;
            alignParams.vertical = box.vertical;
            // boundingBox.x is only known after layout, which is why resolveTextBox hands
            // back the flag rather than the width.
            alignParams.contentSize = glm::vec2(
                box.alignToInkWidth ? layout.boundingBox.x : box.alignWidth,
                box.alignHeight);
            alignParams.lineHeight = lineMetrics.lineHeight;
            alignParams.singleLineHeight = lineMetrics.singleLineHeight;

            ::text::applyAlignment(layout, alignParams);

            // The batch key is fully determined by the resolved slot, so resolve each
            // bucket once per entity instead of hashing a path string per glyph.
            // unordered_map never invalidates element pointers on rehash, so these
            // stay valid as later glyphs insert new keys.
            std::vector<TextCharInstance>* slotBuckets[8] = {};

            for (const auto& glyph : layout.glyphs)
            {
                const bool tofu = glyph.faceIndex == ::text::TOFU_FACE_INDEX;
                const uint8_t slot = resolveWorldGlyphSlot(slots, glyph.faceIndex);
                const bool fallback = isFallbackSlot(slots, glyph.faceIndex);
                const ::text::TextEffectInstance& effect = slots.effect[slot];

                TextCharInstance inst{};
                inst.worldPosition = textEntity.worldPosition;
                inst.fontSize = textEntity.fontSize;
                inst.charOffset = glyph.offset;
                inst.charSize = glyph.size;
                inst.uvRect = glyph.uvRect;
                inst.color = textEntity.color;
                inst.renderMode = textEntity.renderMode;
                inst.entityId = textEntity.entityId;
                inst.sdfEdge = tofu ? 0.0f : slots.sdfEdge[slot];
                inst.sdfSmooth = tofu ? 0.0f : slots.sdfSmooth[slot];
                inst.styleFlags = tofu ? ::text::STYLE_TOFU
                    : (fallback ? requestedStyleBits : slots.synthesizedBits[slot]);
                inst.effectParams = tofu ? glm::vec4(0.0f) : effect.params;
                inst.effectColors = tofu ? glm::uvec4(0u) : effect.colors;
                inst.effectMargin = tofu ? 0.0f : effect.marginPx;

                // Tofu has no atlas. resolveWorldGlyphSlot maps it to slot 0, whose key
                // IS fontKey, so it batches under the primary and the existing
                // descriptor/draw structure stays intact; the shader returns before
                // sampling that descriptor.
                std::vector<TextCharInstance>*& bucket = slotBuckets[slot];
                if (!bucket)
                {
                    bucket = &fontInstances[*slots.keys[slot]];
                }
                bucket->push_back(inst);
            }
        }

        // Build ordered instance list and batch list
        for (auto& [fontPath, instances] : fontInstances)
        {
            if (instances.empty())
            {
                continue;
            }

            FontBatch batch;
            batch.fontPath = fontPath;
            batch.firstInstance = static_cast<uint32_t>(preparedInstances.size());
            batch.instanceCount = static_cast<uint32_t>(instances.size());
            fontBatches.push_back(std::move(batch));

            preparedInstances.insert(preparedInstances.end(), instances.begin(), instances.end());
        }

        totalInstanceCount = static_cast<uint32_t>(preparedInstances.size());

        // Create/update descriptor sets for each font batch
        for (const auto& batch : fontBatches)
        {
            getOrCreateFontDescriptorSet(batch.fontPath);
        }
    }

    void TextPipeline::uploadInstances(uint32_t imageIndex)
    {
        if (initialized) bufferManager.updateInstanceBuffer(imageIndex, preparedInstances);
    }

    void TextPipeline::recordCommandBuffer(const vk::CommandBuffer& commandBuffer,
                                            uint32_t imageIndex) const
    {
        const vk::Buffer instanceBuffer = bufferManager.getInstanceBuffer(imageIndex);
        if (!initialized || totalInstanceCount == 0 || !instanceBuffer)
        {
            return;
        }

        core::ImageUtilities::transitionImageLayout(commandBuffer,
            offscreenResources.colorImages[imageIndex].colorImage,
            vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageAspectFlagBits::eColor);

        auto colorAttach = core::colorLoad(offscreenResources.colorImages[imageIndex].colorImageView);
        auto depthAttach = core::depthLoad(offscreenResources.depthImage.depthImageView);

        core::DynamicRenderingInfo info{};
        info.extent = swapChain.getSwapchainExtent();
        info.colorAttachments = {colorAttach};
        info.depthAttachment = depthAttach;

        core::beginDynamicRendering(commandBuffer, info);

        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, graphicsPipeline);

        vk::Buffer vertexBuffers[] = {bufferManager.getQuadVertexBuffer(), instanceBuffer};
        vk::DeviceSize offsets[] = {0, 0};
        commandBuffer.bindVertexBuffers(0, 2, vertexBuffers, offsets);
        commandBuffer.bindIndexBuffer(bufferManager.getQuadIndexBuffer(), 0, vk::IndexType::eUint16);

        glm::vec2 viewportSize(
            static_cast<float>(swapChain.getSwapchainExtent().width),
            static_cast<float>(swapChain.getSwapchainExtent().height)
        );

        for (const auto& batch : fontBatches)
        {
            auto it = fontDescriptorSets.find(batch.fontPath);
            vk::DescriptorSet descSet = (it != fontDescriptorSets.end())
                ? it->second : defaultDescriptorSet;

            // The cache validates the atlas format and stores its shader-facing mode.
            const CachedFont* cached = fontCache.getFont(batch.fontPath);
            uint32_t glyphMode = cached ? cached->glyphMode : 0u;

            TextPushConstants pushConstants{};
            pushConstants.viewportSize = viewportSize;
            pushConstants.glyphMode = glyphMode;
            pushConstants.pxRange = cached ? cached->pxRange : 0.0f;

            commandBuffer.pushConstants(pipelineLayout,
                                         vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                                         0, sizeof(TextPushConstants), &pushConstants);

            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout,
                                              0, descSet, nullptr);

            commandBuffer.drawIndexed(6, batch.instanceCount, 0, 0, batch.firstInstance);
            render::FrameDrawStats::count(render::DrawCategory::UIText);
        }

        core::endDynamicRendering(commandBuffer);

        core::ImageUtilities::transitionImageLayout(commandBuffer,
            offscreenResources.colorImages[imageIndex].colorImage,
            vk::ImageLayout::eColorAttachmentOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::ImageAspectFlagBits::eColor);
    }

    void TextPipeline::recordCommandBufferGraphManaged(const vk::CommandBuffer& commandBuffer,
                                            uint32_t imageIndex) const
    {
        const vk::Buffer instanceBuffer = bufferManager.getInstanceBuffer(imageIndex);
        if (!initialized || totalInstanceCount == 0 || !instanceBuffer)
        {
            return;
        }

        auto colorAttach = core::colorLoad(offscreenResources.colorImages[imageIndex].colorImageView);
        auto depthAttach = core::depthLoad(offscreenResources.depthImage.depthImageView);

        core::DynamicRenderingInfo info{};
        info.extent = swapChain.getSwapchainExtent();
        info.colorAttachments = {colorAttach};
        info.depthAttachment = depthAttach;

        core::beginDynamicRendering(commandBuffer, info);

        commandBuffer.bindPipeline(vk::PipelineBindPoint::eGraphics, graphicsPipeline);

        vk::Buffer vertexBuffers[] = {bufferManager.getQuadVertexBuffer(), instanceBuffer};
        vk::DeviceSize offsets[] = {0, 0};
        commandBuffer.bindVertexBuffers(0, 2, vertexBuffers, offsets);
        commandBuffer.bindIndexBuffer(bufferManager.getQuadIndexBuffer(), 0, vk::IndexType::eUint16);

        glm::vec2 viewportSize(
            static_cast<float>(swapChain.getSwapchainExtent().width),
            static_cast<float>(swapChain.getSwapchainExtent().height)
        );

        for (const auto& batch : fontBatches)
        {
            auto it = fontDescriptorSets.find(batch.fontPath);
            vk::DescriptorSet descSet = (it != fontDescriptorSets.end())
                ? it->second : defaultDescriptorSet;

            // The cache validates the atlas format and stores its shader-facing mode.
            const CachedFont* cached = fontCache.getFont(batch.fontPath);
            uint32_t glyphMode = cached ? cached->glyphMode : 0u;

            TextPushConstants pushConstants{};
            pushConstants.viewportSize = viewportSize;
            pushConstants.glyphMode = glyphMode;
            pushConstants.pxRange = cached ? cached->pxRange : 0.0f;

            commandBuffer.pushConstants(pipelineLayout,
                                         vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                                         0, sizeof(TextPushConstants), &pushConstants);

            commandBuffer.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipelineLayout,
                                              0, descSet, nullptr);

            commandBuffer.drawIndexed(6, batch.instanceCount, 0, 0, batch.firstInstance);
            render::FrameDrawStats::count(render::DrawCategory::UIText);
        }

        core::endDynamicRendering(commandBuffer);
    }
}
