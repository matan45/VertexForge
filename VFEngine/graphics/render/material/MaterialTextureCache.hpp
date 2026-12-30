#pragma once
#include <vulkan/vulkan.hpp>
#include "../../core/RetryTable.hpp"
#include "../../core/TextureKey.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include "asset/AssetGUID.hpp"
#include "MaterialSetPool.hpp"
#include <array>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace core
{
    class Device;
    class Texture;
    class TextureFileMatch;
    class TextureReloadSource;
}

namespace render::mesh
{
    inline constexpr uint32_t DEFAULT_TEXTURE_SIZE = 1;
    inline constexpr std::array<uint8_t, 4> DEFAULT_TEXTURE_PIXELS = {255, 255, 255, 255}; // RGBA white
    struct MaterialTexturePaths
    {
        std::string albedo;
        std::string normal; 
        std::string orm;
        
        std::string metallic;
        std::string roughness;
        std::string ao;
        
        std::string emission;
        std::string height;
        
        // Additional texture slots for material graph use (mixing, animation, etc.)
        std::string texture8; 
        std::string texture9;
        std::string texture10; 
        std::string texture11; 
        std::string texture12; 
        std::string texture13; 
        std::string texture14;
        std::string texture15;
        
        bool usesORM() const { return !orm.empty(); }
        
        const std::string& getPath(int slotIndex) const
        {
            switch (slotIndex)
            {
            case 0: return albedo;
            case 1: return normal;
            case 2: return orm;
            case 3: return metallic;
            case 4: return roughness;
            case 5: return ao;
            case 6: return emission;
            case 7: return height;
            case 8: return texture8;
            case 9: return texture9;
            case 10: return texture10;
            case 11: return texture11;
            case 12: return texture12;
            case 13: return texture13;
            case 14: return texture14;
            case 15: return texture15;
            default: return albedo; // Fallback
            }
        }
    };

    class MaterialTextureCache
    {
    private:
        core::Device& device;
        vk::CommandPool commandPool;

        // Default texture (1x1 white) - managed separately for simplicity
        struct DefaultTexture
        {
            vk::Image image;
            core::VulkanAllocation allocation;
            vk::ImageView view;
            vk::Sampler sampler;
        };

        struct CachedTexture
        {
            std::unique_ptr<core::Texture> texture;
            asset::AssetGUID guid; // core::TextureFileMatch::guidOf its file
        };
        std::unordered_map<core::TextureKey, CachedTexture> textureCache;
        core::RetryTable<core::TextureKey> failedTextures; // also repaired by a reimport

        DefaultTexture defaultTexture{};
        bool defaultTextureCreated = false;
        
        vk::DescriptorSetLayout descriptorSetLayout;
        std::vector<MaterialSetPool> descriptorPools; // empty until initDescriptorResources

        struct MaterialDescriptorSet
        {
            vk::DescriptorSet set;
            size_t pool = 0; // index in descriptorPools
        };
        std::unordered_map<std::string, MaterialDescriptorSet> materialDescriptorSets;

    public:
        explicit MaterialTextureCache(core::Device& device);
        ~MaterialTextureCache();

        // Non-copyable, non-movable (due to unique_ptr with incomplete type in header)
        MaterialTextureCache(const MaterialTextureCache&) = delete;
        MaterialTextureCache& operator=(const MaterialTextureCache&) = delete;
        MaterialTextureCache(MaterialTextureCache&&) = delete;
        MaterialTextureCache& operator=(MaterialTextureCache&&) = delete;

        void init(vk::CommandPool commandPool);
        void initDescriptorResources(vk::DescriptorSetLayout layout);

        void resetDescriptorResources();

        void cleanUp();

        // Drops every texture and material set; the pools and the default texture stay. The caller has waited for the GPU.
        void releaseMaterials();

        // False when it cannot be loaded. The file is not opened again before its retry time, so this may be asked
        // every frame.
        bool loadTexture(const core::TextureKey& key);

        vk::DescriptorSet getOrCreateMaterialDescriptorSet(
            const std::string& materialPath,
            const MaterialTexturePaths& textures);

        void invalidateMaterialDescriptorSet(const std::string& materialPath);
        
        vk::ImageView getDefaultView() const { return defaultTexture.view; }
        vk::Sampler getDefaultSampler() const { return defaultTexture.sampler; }

        bool hasDefaultTexture() const { return defaultTextureCreated; }
        bool hasDescriptorResources() const { return !descriptorPools.empty(); }
        
        void unloadTexture(const core::TextureKey& key);

        // VK-1900: the file behind path was rewritten. reloadTexture replaces every copy of it and frees the
        // material sets, which are written again on their next draw. A path that could not be loaded counts as used:
        // it is forgotten, so whoever draws it loads the new file. The caller has waited for the device.
        bool usesTexture(const std::string& path) const;
        bool reloadTexture(core::TextureReloadSource& source);
        // The loaded keys of the file, in both colour spaces.
        std::vector<core::TextureKey> keysOf(const core::TextureFileMatch& file) const;

        // The default texture when the key is not loaded.
        vk::ImageView getView(const core::TextureKey& key) const;
        vk::Sampler getSampler(const core::TextureKey& key) const;

    private:
        // Albedo and emission are colours (sRGB), all other material slots hold data.
        static bool isColourSlot(int slotIndex) { return slotIndex == 0 || slotIndex == 6; }
        void createDefaultTexture();
        void addDescriptorPool();
        void destroyDescriptorPools();
        MaterialDescriptorSet allocateDescriptorSet();
        // A set holds the views of its textures, so none may outlive a texture it names.
        void freeMaterialDescriptorSets();
        void updateMaterialDescriptorSet(vk::DescriptorSet set, const MaterialTexturePaths& textures);
    };
}
