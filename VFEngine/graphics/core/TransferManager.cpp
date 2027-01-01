#include "TransferManager.hpp"
#include "Device.hpp"
#include "BufferUtilities.hpp"
#include "memory/GpuAllocationStats.hpp"
#include <cstring>

namespace core {

	TransferManager::TransferManager(Device& ownerDevice, uint32_t transferQueueFamily)
		: ownerDevice(ownerDevice),
		  device(ownerDevice.getLogicalDevice()),
		  physicalDevice(ownerDevice.getPhysicalDevice()),
		  transferQueueFamily(transferQueueFamily)
	{
		vk::CommandPoolCreateInfo poolInfo{};
		poolInfo.queueFamilyIndex = transferQueueFamily;
		poolInfo.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer |
		                 vk::CommandPoolCreateFlagBits::eTransient;
		commandPool = device.createCommandPool(poolInfo);

		ringBuffer = std::make_unique<StagingRingBuffer>(ownerDevice);
	}

	TransferManager::~TransferManager()
	{
		waitAll();
		ringBuffer.reset();
		if (commandPool) {
			device.destroyCommandPool(commandPool);
		}
	}

	void TransferManager::copyToBufferAsync(vk::Buffer dstBuffer, const void* srcData,
	                                        vk::DeviceSize size, vk::DeviceSize offset)
	{
		if (size == 0 || srcData == nullptr) {
			return;
		}

		pollTransfers();

		std::lock_guard lock(transferMutex);

		TransferOperation op{};

		vk::FenceCreateInfo fenceInfo{};
		op.fence = device.createFence(fenceInfo);

		// Use ring buffer for staging instead of per-transfer allocation
		auto staging = ringBuffer->allocate(size);

		// An overflow region carries CPU-memory accounting that is only released by
		// cleanupOverflow. Guard the local region so the bytes can't leak if anything
		// below throws or early-returns before ownership is handed to a pendingTransfer.
		// Dismissed once the operation is queued (cleanupTransfer then owns the cleanup).
		struct OverflowGuard {
			StagingRingBuffer* ring;
			StagingRegion* region;
			~OverflowGuard() { if (ring && region) ring->cleanupOverflow(*region); }
			void dismiss() { ring = nullptr; }
		} overflowGuard{staging.isOverflow ? ringBuffer.get() : nullptr, &staging};

		std::memcpy(staging.mappedPtr, srcData, static_cast<size_t>(size));

		vk::CommandBufferAllocateInfo allocInfo{};
		allocInfo.commandPool = commandPool;
		allocInfo.level = vk::CommandBufferLevel::ePrimary;
		allocInfo.commandBufferCount = 1;
		auto cmdBuffers = device.allocateCommandBuffers(allocInfo);
		op.commandBuffer = cmdBuffers[0];

		vk::CommandBufferBeginInfo beginInfo{};
		beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
		op.commandBuffer.begin(beginInfo);

		// Use either ring buffer or overflow buffer as source
		vk::Buffer srcBuffer = staging.isOverflow ? staging.overflowBuffer : ringBuffer->getBuffer();
		vk::BufferCopy copyRegion{staging.offset, offset, size};
		op.commandBuffer.copyBuffer(srcBuffer, dstBuffer, copyRegion);
		op.commandBuffer.end();

		vk::SubmitInfo submitInfo{};
		submitInfo.commandBufferCount = 1;
		submitInfo.pCommandBuffers = &op.commandBuffer;
		ownerDevice.submitTransfer(submitInfo, op.fence);

		if (staging.isOverflow) {
			op.overflowRegion = staging;
		} else {
			op.ringEndOffset = staging.offset + size;
		}

		pendingTransfers.push_back(op);
		// Ownership of the overflow region (and its accounting) now lives in the queued
		// op; cleanupTransfer will release it. Dismiss so the guard doesn't double-free.
		overflowGuard.dismiss();
		memory::GpuAllocationStats::stagingPendingTransfers.store(
			static_cast<uint32_t>(pendingTransfers.size()), std::memory_order_relaxed);
	}

	void TransferManager::pollTransfers()
	{
		std::lock_guard lock(transferMutex);

		ringBuffer->updateGlobalStats();

		auto it = pendingTransfers.begin();
		while (it != pendingTransfers.end()) {
			vk::Result result = device.getFenceStatus(it->fence);
			if (result == vk::Result::eSuccess) {
				cleanupTransfer(*it);
				it = pendingTransfers.erase(it);
			} else {
				++it;
			}
		}

		memory::GpuAllocationStats::stagingPendingTransfers.store(
			static_cast<uint32_t>(pendingTransfers.size()), std::memory_order_relaxed);
	}

	void TransferManager::waitAll()
	{
		std::vector<TransferOperation> localPending;
		{
			std::lock_guard lock(transferMutex);
			localPending = std::move(pendingTransfers);
			pendingTransfers.clear();
			memory::GpuAllocationStats::stagingPendingTransfers.store(0, std::memory_order_relaxed);
		}

		if (localPending.empty()) return;

		std::vector<vk::Fence> fences;
		fences.reserve(localPending.size());
		for (const auto& op : localPending)
			fences.push_back(op.fence);

		try {
			(void)device.waitForFences(fences, VK_TRUE, UINT64_MAX);
		}
		catch (...) {
			// They may still run: the next wait has to cover them.
			std::lock_guard lock(transferMutex);
			pendingTransfers.insert(pendingTransfers.begin(), localPending.begin(), localPending.end());
			throw;
		}

		for (auto& op : localPending)
			cleanupTransfer(op);
	}

	void TransferManager::cleanupTransfer(TransferOperation& op)
	{
		// Advance ring buffer read offset for non-overflow transfers
		if (!op.overflowRegion.isOverflow && op.ringEndOffset > 0) {
			ringBuffer->advanceReadOffset(op.ringEndOffset);
		}
		if (op.fence) {
			device.destroyFence(op.fence);
		}
		if (op.commandBuffer) {
			device.freeCommandBuffers(commandPool, op.commandBuffer);
		}
		// Clean up overflow staging if used
		if (op.overflowRegion.isOverflow) {
			ringBuffer->cleanupOverflow(op.overflowRegion);
		}
	}

}
