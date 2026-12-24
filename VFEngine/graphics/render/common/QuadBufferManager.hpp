#pragma once

#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/DeferredDeletionQueue.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include "PerImageInstanceBuffers.hpp"
#include <array>
#include <vector>

namespace render::common
{
    template<typename VertexT, typename InstanceT>
    class QuadBufferManager
    {
    protected:
        core::Device& device;
        core::DeferredDeletionQueue* deletionQueue = nullptr;

        vk::Buffer quadVertexBuffer;
        core::VulkanAllocation quadVertexBufferAllocation;
        vk::Buffer quadIndexBuffer;
        core::VulkanAllocation quadIndexBufferAllocation;

        PerImageInstanceBuffers<InstanceT> instanceBuffers;

    public:
        explicit QuadBufferManager(core::Device& device, uint32_t initialMaxInstances = 4096)
            : device{device}, instanceBuffers{initialMaxInstances}
        {
        }

        void setDeletionQueue(core::DeferredDeletionQueue* queue) { deletionQueue = queue; }

        vk::Buffer getQuadVertexBuffer() const { return quadVertexBuffer; }
        vk::Buffer getQuadIndexBuffer() const { return quadIndexBuffer; }
        // Null until updateInstanceBuffer ran for this image.
        vk::Buffer getInstanceBuffer(uint32_t imageIndex) const { return instanceBuffers.get(imageIndex); }

        // VK-1895: only for the image being rendered, after the wait for its previous frame.
        void updateInstanceBuffer(uint32_t imageIndex, const std::vector<InstanceT>& instances)
        {
            instanceBuffers.upload(device, deletionQueue, imageIndex, instances);
        }

    protected:
        template<size_t VertCount, size_t IdxCount>
        void createQuadBuffers(const std::array<VertexT, VertCount>& vertices,
                               const std::array<uint16_t, IdxCount>& indices)
        {
            constexpr vk::DeviceSize vertexBufferSize = sizeof(VertexT) * VertCount;
            core::BufferInfoRequest vertexRequest(device.getLogicalDevice(), device.getPhysicalDevice());
            vertexRequest.size = vertexBufferSize;
            vertexRequest.usage = vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eTransferDst;
            vertexRequest.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(vertexRequest, quadVertexBuffer, quadVertexBufferAllocation, device.getMemoryManager());

            constexpr vk::DeviceSize indexBufferSize = sizeof(uint16_t) * IdxCount;
            core::BufferInfoRequest indexRequest(device.getLogicalDevice(), device.getPhysicalDevice());
            indexRequest.size = indexBufferSize;
            indexRequest.usage = vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eTransferDst;
            indexRequest.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(indexRequest, quadIndexBuffer, quadIndexBufferAllocation, device.getMemoryManager());

            core::BufferUtilities::copyToBuffer(
                device.getLogicalDevice(), device.getPhysicalDevice(),
                device.getGraphicsQueue(), device.getStagingCommandPool(),
                quadVertexBuffer, vertices.data(), vertexBufferSize);

            core::BufferUtilities::copyToBuffer(
                device.getLogicalDevice(), device.getPhysicalDevice(),
                device.getGraphicsQueue(), device.getStagingCommandPool(),
                quadIndexBuffer, indices.data(), indexBufferSize);
        }

        void cleanUpQuadAndInstanceBuffers()
        {
            auto& dev = device.getLogicalDevice();

            if (quadVertexBuffer)
            {
                dev.destroyBuffer(quadVertexBuffer);
                device.getMemoryManager().free(quadVertexBufferAllocation);
                quadVertexBufferAllocation = {};
                quadVertexBuffer = nullptr;
            }
            if (quadIndexBuffer)
            {
                dev.destroyBuffer(quadIndexBuffer);
                device.getMemoryManager().free(quadIndexBufferAllocation);
                quadIndexBufferAllocation = {};
                quadIndexBuffer = nullptr;
            }
            instanceBuffers.cleanUp(device);
        }
    };
}
