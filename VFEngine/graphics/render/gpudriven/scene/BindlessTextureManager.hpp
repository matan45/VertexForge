#pragma once

#include "../GPUDrivenTypes.hpp"
#include "SceneUpdateDelay.hpp"
#include <vulkan/vulkan.hpp>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace core {
    class Device;
}

namespace render::gpudriven {

    class BindlessTextureManager {
    private:
        core::Device& device;
        
        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;
        vk::DescriptorSet descriptorSet;
        
        mutable std::mutex textureMutex;
        std::unordered_map<std::string, uint32_t> texturePathToIndex;
        uint32_t nextTextureIndex = 1; // Index 0 is reserved for default texture
        std::vector<uint32_t> freeIndices;
        SceneUpdateDelay<uint32_t> releasedSlots; // no key any more, but submitted frames may still name them
        bool tableFullLogged = false;

        uint32_t requestedMaxTextures = MAX_BINDLESS_TEXTURES;
        uint32_t effectiveMaxTextures = MAX_BINDLESS_TEXTURES;
        bool initialized = false;
        bool defaultTextureSet = false;
        vk::ImageView defaultImageView;
        vk::Sampler defaultSampler;

    public:
        explicit BindlessTextureManager(core::Device& device, uint32_t maxTextures = MAX_BINDLESS_TEXTURES);
        ~BindlessTextureManager();

        BindlessTextureManager(const BindlessTextureManager&) = delete;
        BindlessTextureManager& operator=(const BindlessTextureManager&) = delete;

        void init();

        void cleanup();

        uint32_t registerTexture(const std::string& path, vk::ImageView imageView, vk::Sampler sampler);

        // Re-point an already-registered slot at a new view/sampler (e.g. a reloaded texture).
        // Requires UpdateAfterBind (set on this manager) and that the slot is not referenced by
        // an in-flight submission at the time of the write.
        void updateTexture(uint32_t index, vk::ImageView imageView, vk::Sampler sampler);

        // Gives the slot back at once, so only for a caller that knows that no submitted frame names it any more.
        void unregisterTexture(const std::string& path);

        // VK-1926: for a slot that submitted frames may still name. The key is free at once: registering it again
        // takes another slot. This one keeps its descriptor until onSceneUpdate hands it out, so the caller keeps the
        // image for as long.
        void releaseTexture(const std::string& path);

        // Once per scene update, before anything asks for a slot.
        void onSceneUpdate();

        uint32_t getTextureIndex(const std::string& path) const;

        void setDefaultTexture(vk::ImageView imageView, vk::Sampler sampler);

        vk::DescriptorSetLayout getDescriptorSetLayout() const { return descriptorSetLayout; }

        vk::DescriptorSet getDescriptorSet() const { return descriptorSet; }

        uint32_t getRegisteredTextureCount() const { return nextTextureIndex - 1 - static_cast<uint32_t>(freeIndices.size()); }

        vk::ImageView getDefaultImageView() const { return defaultImageView; }
        vk::Sampler getDefaultSampler() const { return defaultSampler; }
        bool hasDefaultTexture() const { return defaultTextureSet; }

    private:
        void createDescriptorSetLayout();
        void createDescriptorPool();
        void allocateDescriptorSet();
        void updateDescriptor(uint32_t index, vk::ImageView imageView, vk::Sampler sampler);
    };

}
