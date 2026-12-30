#pragma once

#include "BoneRangeTable.hpp"
#include "../../../core/RenderManager.hpp"
#include "../../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <entt/entt.hpp>
#include <array>
#include <unordered_set>
#include <vector>

namespace core {
    class Device;
}

namespace render::gpudriven {

    class BoneMatrixManager {
    private:
        core::Device& device;

        vk::Buffer boneBuffer;
        core::VulkanAllocation boneBufferAllocation;

        struct StagingFrame
        {
            vk::Buffer buffer;
            core::VulkanAllocation allocation;
            void* mapped = nullptr;
        };

        std::array<StagingFrame, core::MAX_FRAMES_IN_FLIGHT> stagingFrames{};
        uint32_t currentStagingFrame = 0;

        vk::DescriptorSetLayout descriptorSetLayout;
        vk::DescriptorPool descriptorPool;
        vk::DescriptorSet descriptorSet;

        BoneRangeTable ranges;
        std::vector<glm::mat4> cpuBoneMatrices;
        std::vector<entt::entity> dirtyEntities;
        std::unordered_set<entt::entity> reportedEntities; // allocate failed for them, which is logged once

        uint32_t maxBoneMatrices = 0;
        bool initialized = false;

    public:
        explicit BoneMatrixManager(core::Device& device);
        ~BoneMatrixManager();

        BoneMatrixManager(const BoneMatrixManager&) = delete;
        BoneMatrixManager& operator=(const BoneMatrixManager&) = delete;

        void init();
        void cleanup();

        // Once per scene update, after its offsets were read. An entity for which keep(entity) is false gives its bones
        // back.
        template <typename Keep>
        void onSceneUpdate(const Keep& keep)
        {
            currentStagingFrame = (currentStagingFrame + 1) % core::MAX_FRAMES_IN_FLIGHT;
            ranges.onSceneUpdate(keep);
            std::erase_if(dirtyEntities, [this](entt::entity entity) { return !ranges.find(entity); });
            std::erase_if(reportedEntities, [&keep](entt::entity entity) { return !keep(entity); });
        }

        // INVALID_BONE_OFFSET when the entity cannot have that many bones; it is then drawn in its bind pose.
        uint32_t allocate(entt::entity entity, uint32_t boneCount);
        uint32_t getBoneOffset(entt::entity entity) const;
        void updateBoneMatrices(entt::entity entity, const std::vector<glm::mat4>& matrices);
        // Writes identity matrices over the entity's allocation once (identity skinning ==
        // bind pose), for a mesh that keeps its allocation but no longer produces a pose.
        // No-op without an allocation.
        void resetToBindPose(entt::entity entity);
        void uploadToGPU(vk::CommandBuffer cmd);

        vk::DescriptorSetLayout getDescriptorSetLayout() const { return descriptorSetLayout; }
        vk::DescriptorSet getDescriptorSet() const { return descriptorSet; }

    private:
        void markDirty(entt::entity entity, AnimatedObjectBoneData& data);
        void createBuffers();
        void destroyBuffers();
        void initializeGPUBuffer();
        void createDescriptorSetLayout();
        void createDescriptorPool();
        void allocateDescriptorSet();
        void updateDescriptor();
    };

}
