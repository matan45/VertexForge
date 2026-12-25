#pragma once

#include "../billboard/VFXBillboardTypes.hpp"
#include "VFXMeshMaterialResolver.hpp"
#include "vfx/VFXBlendMode.hpp"
#include "../../common/PerImageBuffer.hpp"
#include "../../common/PerImageInstanceBuffers.hpp"
#include "../../../core/VulkanMemoryManager.hpp"
#include <array>
#include <memory>
#include <vector>
#include <string>

namespace core
{
    class Device;
    class SwapChain;
    class Shader;
    class Texture;
    class TextureReloadSource;
    struct OffscreenResources;
}

namespace render::mesh
{
    class MeshGPUCache;
}

namespace render::vfx
{
    struct VFXMeshPreviewPushConstants
    {
        float alphaClipThreshold = 0.1f;
        uint32_t blendMode = 0;
        float glowColorR = 1.0f;
        float glowColorG = 1.0f;
        float glowColorB = 1.0f;
        float emissiveIntensity = 1.0f;
        float uvScrollSpeedU = 0.0f;
        float uvScrollSpeedV = 0.0f;
        // VK-1476: mesh orientation. 4-byte scalars only (no vec3) to keep the
        // push-constant layout std430-simple and identical across vertex+fragment.
        uint32_t meshOrientationMode = 0; // vfx::VFXOrientationMode (0 = VelocityForward)
        float orientAxisX = 0.0f;
        float orientAxisY = 1.0f;
        float orientAxisZ = 0.0f;
        float meshOrientationSpinRate = 1.0f;
        // VK-1526: PBR material params (materialFlags == 0 => legacy single-.vfImage path).
        uint32_t materialFlags = 0;
        float metallic = 0.0f;
        float roughness = 0.5f;
        float ao = 1.0f;
        float emissionStrength = 0.0f;
        float albedoTintR = 1.0f;
        float albedoTintG = 1.0f;
        float albedoTintB = 1.0f;
        float albedoTintA = 1.0f;
    };

    class VFXMeshPreviewPipeline
    {
    private:
        core::Device& device;
        core::SwapChain& swapChain;
        core::OffscreenResources& offscreenResources;
        render::mesh::MeshGPUCache& meshCache;

        bool initialized = false;

        std::shared_ptr<core::Shader> meshShader;

        vk::Pipeline graphicsPipeline;
        vk::Pipeline multiplyPipeline; // VK-1472: Multiply blend variant (shares pipelineLayout)
        vk::PipelineLayout pipelineLayout;
        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;

        // VK-1906: one set, camera buffer and instance buffer per swapchain image. updateCameraUBO only remembers the
        // camera; recording an image copies it, because the frame of another image may still be running on the GPU.
        std::vector<vk::DescriptorSet> descriptorSets;
        common::PerImageBuffer cameraBuffers;
        common::PerImageInstanceBuffers<VFXInstanceData> instanceBuffers{1024};
        VFXCameraUBO camera{};
        uint32_t currentInstanceCount = 0;

        std::string currentMeshPath;
        std::string currentMeshId;
        vk::Buffer meshVertexBuffer;
        vk::Buffer meshIndexBuffer;
        uint32_t meshIndexCount = 0;

        vk::Image defaultTextureImage;
        core::VulkanAllocation defaultTextureAllocation;
        vk::ImageView defaultTextureImageView;
        vk::Sampler textureSampler;

        std::unique_ptr<core::Texture> customTexture;
        std::string currentTexturePath;

        // VK-1526: material PBR maps (bound at set 0 bindings 2-5; sampled only on the HAS_MATERIAL branch).
        std::unique_ptr<core::Texture> matAlbedoTexture;
        std::unique_ptr<core::Texture> matNormalTexture;
        std::unique_ptr<core::Texture> matOrmTexture;
        std::unique_ptr<core::Texture> matEmissiveTexture;
        // Albedo, normal, ORM, emissive: skip reloads when unchanged. A map that could not be loaded keeps its path.
        std::array<std::string, 4> materialMapPaths;

        VFXMeshPreviewPushConstants pushConstants;

    public:
        explicit VFXMeshPreviewPipeline(core::Device& device, core::SwapChain& swapChain,
                                         core::OffscreenResources& offscreenResources,
                                         render::mesh::MeshGPUCache& meshCache);
        ~VFXMeshPreviewPipeline();

        void init();
        void recreate();
        void cleanUp();

        void updateCameraUBO(const glm::mat4& view, const glm::mat4& projection,
                             const glm::vec3& cameraPos, float time);

        // For the image that is recorded next, after the wait for its previous frame.
        void setParticleInstances(uint32_t imageIndex, const std::vector<VFXInstanceData>& instances);

        void setTexture(const std::string& texturePath);
        // VK-1900: the file was rewritten in place. The caller has waited for the device.
        bool usesTexture(const std::string& path) const;
        bool reloadTexture(core::TextureReloadSource& source);
        // VK-1526: assign (or clear) a PBR material for the preview. `resolved.hasMaterial == false` clears it,
        // restoring the single-.vfImage path. Loads the material's maps into the set-0 material samplers.
        void setMaterial(const ResolvedVFXMeshMaterial& resolved);
        void setMesh(const std::string& meshPath);
        const std::string& getMeshPath() const { return currentMeshPath; }
        void setRenderingConfig(float alphaClipThreshold, ::vfx::VFXBlendMode blendMode,
                                const glm::vec3& glowColor = glm::vec3(1.0f),
                                float emissiveIntensity = 1.0f,
                                float uvScrollSpeedU = 0.0f, float uvScrollSpeedV = 0.0f);

        // VK-1476: mesh orientation mode + params (kept separate from setRenderingConfig
        // so ribbon/billboard callers are untouched). `mode` = vfx::VFXOrientationMode.
        void setOrientationConfig(uint32_t mode, const glm::vec3& axis, float spinRate);

        void recordCommandBuffer(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;

        // Bind+draw only (no render-pass begin/end) for VK-1451 composited preview.
        void recordDraws(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const;

        bool isInitialized() const { return initialized; }
        bool hasMesh() const { return meshIndexCount > 0; }

    private:
        void loadShader();
        void createDescriptorSetLayout();
        void createDescriptorPool();
        void createDescriptorSets();
        void createPipeline();
        void createBuffers();
        void createDefaultTexture();
        void createSampler();

        // Rewrites the set of every image: only while the GPU is idle.
        void updateDescriptorSets();
        // The flags of a material with the maps that are loaded.
        uint32_t loadedMaterialFlags() const;
    };
}
