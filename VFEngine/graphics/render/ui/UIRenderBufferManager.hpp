#pragma once

#include "UIRenderTypes.hpp"
#include "../common/PerImageInstanceBuffers.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <vector>

namespace core
{
    class Device;
    class DeferredDeletionQueue;
}

namespace render::ui
{
    class UIRenderBufferManager
    {
    private:
        core::Device& device;
        core::DeferredDeletionQueue* deletionQueue = nullptr;

        vk::Buffer quadVertexBuffer;
        core::VulkanAllocation quadVertexBufferAllocation;
        vk::Buffer quadIndexBuffer;
        core::VulkanAllocation quadIndexBufferAllocation;

        common::PerImageInstanceBuffers<UIImageInstance> instanceBuffers;

    public:
        explicit UIRenderBufferManager(core::Device& device);
        ~UIRenderBufferManager() = default;

        void init();
        void cleanUp();
        void setDeletionQueue(core::DeferredDeletionQueue* queue) { deletionQueue = queue; }

        // Only for the image being rendered, after the wait for its previous frame.
        void updateInstanceBuffer(uint32_t imageIndex, const std::vector<UIImageInstance>& instances);

        vk::Buffer getQuadVertexBuffer() const { return quadVertexBuffer; }
        vk::Buffer getQuadIndexBuffer() const { return quadIndexBuffer; }
        // Null until updateInstanceBuffer ran for this image.
        vk::Buffer getInstanceBuffer(uint32_t imageIndex) const { return instanceBuffers.get(imageIndex); }

    private:
        void createQuadBuffers();
    };
}
