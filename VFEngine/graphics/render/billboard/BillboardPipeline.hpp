#pragma once

#include "BillboardTypes.hpp"
#include "BillboardBufferManager.hpp"
#include "BillboardAtlasManager.hpp"
#include <memory>
#include <vector>
#include <string>
#include <unordered_map>

namespace core
{
    class Device;
    class SwapChain;
    class Shader;
    class Texture;
    class TextureReloadSource;
    struct OffscreenResources;
}

namespace render::billboard
{
    struct CustomTextureBatch
    {
        std::string texturePath;
        uint32_t firstInstance = 0;
        uint32_t instanceCount = 0;
        float atlasGridSize = 1.0f; // 1.0 = full texture, >1 = grid atlas (impostor)
    };

    class BillboardPipeline
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;
        core::OffscreenResources& offscreenResources;

        bool initialized = false;

        std::shared_ptr<core::Shader> billboardShader;

        vk::Pipeline graphicsPipeline;
        vk::PipelineLayout pipelineLayout;
        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;
        vk::DescriptorSet atlasDescriptorSet;

        BillboardBufferManager bufferManager;
        BillboardAtlasManager atlasManager;

        struct CustomTextureEntry
        {
            std::unique_ptr<core::Texture> texture;
            vk::DescriptorSet descriptorSet;
        };
        struct ExternalTextureEntry
        {
            std::vector<vk::DescriptorSet> descriptorSets;
            std::vector<vk::ImageView> imageViews;
            std::vector<vk::Sampler> samplers;
        };
        std::unordered_map<std::string, CustomTextureEntry> customTextureCache;
        std::unordered_map<std::string, ExternalTextureEntry> externalTextureCache;
        static constexpr uint32_t MAX_CUSTOM_TEXTURES = 32;
        static constexpr uint32_t MAX_EXTERNAL_TEXTURES = 8;
        // The pool outlives a swapchain recreation, which may bring more images: it has sets for at least this many.
        static constexpr uint32_t MIN_POOL_IMAGES = 8;
        uint32_t poolImageCount = 0;

        uint32_t atlasInstanceCount = 0;
        std::vector<CustomTextureBatch> customBatches;
        std::vector<BillboardInstanceData> preparedInstances;

        bool distanceCullingEnabled_ = false;
        float maxBillboardDistSq_ = 0.0f;
        glm::vec3 cameraPos_{0.0f};

    public:
        explicit BillboardPipeline(core::Device& device, core::SwapChain& swapChain,
                                   core::OffscreenResources& offscreenResources);
        ~BillboardPipeline();

        void init();
        void recreate();
        void cleanUp();
        void setDeletionQueue(core::DeferredDeletionQueue* queue) { bufferManager.setDeletionQueue(queue); }

        bool loadAtlas(const std::string& atlasPath);

        void updateCameraUBO(const glm::mat4& view, const glm::mat4& projection,
                             const glm::vec3& cameraPos, float time);

        void setExternalCameraBuffer(vk::Buffer buffer) { bufferManager.setExternalCameraBuffer(buffer); }

        void setBillboardList(const std::vector<BillboardRenderData>& billboards);
        // VK-1895: copies the prepared list into the instance buffer of the image being rendered. Call it once
        // per rendered frame, after the wait for that image's previous frame and before recording.
        void uploadInstances(uint32_t imageIndex);

        void registerExternalTexture(const std::string& key, uint32_t imageIndex,
                                     vk::ImageView imageView, vk::Sampler externalSampler);
        void unregisterExternalTexture(const std::string& key);
        void clearExternalTextures();

        // VK-1900: the file behind path was rewritten. The caller has waited for the device.
        bool usesTexture(const std::string& path) const;
        bool reloadTexture(core::TextureReloadSource& source);

        void recordCommandBuffer(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;
        void recordCommandBufferGraphManaged(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;

        bool isInitialized() const { return initialized; }

        void setDistanceCullingEnabled(bool enabled) { distanceCullingEnabled_ = enabled; }
        void setMaxDrawDistance(float distance) { maxBillboardDistSq_ = distance * distance; }

    private:
        void loadShader();
        void createDescriptorSetLayout();
        void createDescriptorPool();
        void createDescriptorSet();
        void createPipeline();

        void updateDescriptorSet(vk::DescriptorSet dstSet, vk::ImageView imageView, vk::Sampler sampler);
        bool loadCustomTexture(const std::string& texturePath);
    };
}
