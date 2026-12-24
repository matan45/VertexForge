#include "UIRenderBufferManager.hpp"
#include "../../core/Device.hpp"
#include "../../core/BufferUtilities.hpp"
#include "../../core/DeferredDeletionQueue.hpp"

namespace render::ui
{
    UIRenderBufferManager::UIRenderBufferManager(core::Device& device)
        : device{device}
    {
    }

    void UIRenderBufferManager::init()
    {
        createQuadBuffers();
    }

    void UIRenderBufferManager::cleanUp()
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

    void UIRenderBufferManager::createQuadBuffers()
    {
        constexpr vk::DeviceSize vertexBufferSize = sizeof(UIVertex) * QUAD_VERTICES.size();
        core::BufferInfoRequest vertexRequest(device.getLogicalDevice(), device.getPhysicalDevice());
        vertexRequest.size = vertexBufferSize;
        vertexRequest.usage = vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eTransferDst;
        vertexRequest.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
        core::BufferUtilities::createBuffer(vertexRequest, quadVertexBuffer, quadVertexBufferAllocation, device.getMemoryManager());

        constexpr vk::DeviceSize indexBufferSize = sizeof(uint16_t) * QUAD_INDICES.size();
        core::BufferInfoRequest indexRequest(device.getLogicalDevice(), device.getPhysicalDevice());
        indexRequest.size = indexBufferSize;
        indexRequest.usage = vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eTransferDst;
        indexRequest.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
        core::BufferUtilities::createBuffer(indexRequest, quadIndexBuffer, quadIndexBufferAllocation, device.getMemoryManager());

        core::BufferUtilities::copyToBuffer(
            device.getLogicalDevice(),
            device.getPhysicalDevice(),
            device.getGraphicsQueue(),
            device.getStagingCommandPool(),
            quadVertexBuffer,
            QUAD_VERTICES.data(),
            vertexBufferSize
        );

        core::BufferUtilities::copyToBuffer(
            device.getLogicalDevice(),
            device.getPhysicalDevice(),
            device.getGraphicsQueue(),
            device.getStagingCommandPool(),
            quadIndexBuffer,
            QUAD_INDICES.data(),
            indexBufferSize
        );
    }

    void UIRenderBufferManager::updateInstanceBuffer(uint32_t imageIndex, const std::vector<UIImageInstance>& instances)
    {
        instanceBuffers.upload(device, deletionQueue, imageIndex, instances);
    }
}
