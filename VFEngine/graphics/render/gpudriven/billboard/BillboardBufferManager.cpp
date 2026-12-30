#include "BillboardBufferManager.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/BufferUtilities.hpp"
#include "../../common/UniformBufferUpdate.hpp"
#include "print/Log.hpp"
#include <algorithm>

namespace render::gpudriven
{
    void BillboardBufferManager::init(core::Device& device)
    {
        devicePtr = &device;
        createBuffers(MAX_GPU_BILLBOARDS);
        vfLogInfo("BillboardBufferManager: Initialized with capacity {}", capacity);
    }

    void BillboardBufferManager::cleanup()
    {
        destroyBuffers();
        devicePtr = nullptr;
    }

    void BillboardBufferManager::setInstances(const std::vector<BillboardInstanceGPU>& newInstances)
    {
        const size_t count = std::min(newInstances.size(), static_cast<size_t>(capacity));
        instances.assign(newInstances.begin(), newInstances.begin() + count);
        dirty = true;
    }

    void BillboardBufferManager::recordUpload(vk::CommandBuffer cmd)
    {
        if (!dirty || instances.empty()) return;

        constexpr vk::PipelineStageFlags readers =
            vk::PipelineStageFlagBits::eTaskShaderEXT | vk::PipelineStageFlagBits::eMeshShaderEXT;
        const uint32_t count = getInstanceCount();
        common::recordBufferUpdate(cmd, instanceBuffer, instances.data(), count * sizeof(BillboardInstanceGPU),
                                   readers, vk::AccessFlagBits::eShaderRead);
        common::recordBufferUpdate(cmd, countBuffer, &count, sizeof(count), readers, vk::AccessFlagBits::eShaderRead);
        dirty = false;
    }

    void BillboardBufferManager::createBuffers(uint32_t maxInstances)
    {
        if (!devicePtr) return;

        vk::Device vkDevice = devicePtr->getLogicalDevice();
        vk::PhysicalDevice physDevice = devicePtr->getPhysicalDevice();

        capacity = maxInstances;

        // Device-local instance buffer
        {
            vk::DeviceSize size = maxInstances * sizeof(BillboardInstanceGPU);
            core::BufferInfoRequest request(vkDevice, physDevice);
            request.size = size;
            request.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, instanceBuffer, instanceBufferAllocation, devicePtr->getMemoryManager());
        }

        // Device-local count buffer
        {
            core::BufferInfoRequest request(vkDevice, physDevice);
            request.size = sizeof(uint32_t);
            request.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
            request.properties = vk::MemoryPropertyFlagBits::eDeviceLocal;
            core::BufferUtilities::createBuffer(request, countBuffer, countBufferAllocation, devicePtr->getMemoryManager());
        }
    }

    void BillboardBufferManager::destroyBuffers()
    {
        if (!devicePtr) return;

        vk::Device vkDevice = devicePtr->getLogicalDevice();

        core::BufferUtilities::destroyBuffer(vkDevice, instanceBuffer, instanceBufferAllocation, devicePtr->getMemoryManager());
        core::BufferUtilities::destroyBuffer(vkDevice, countBuffer, countBufferAllocation, devicePtr->getMemoryManager());

        capacity = 0;
        instances.clear();
    }
}
