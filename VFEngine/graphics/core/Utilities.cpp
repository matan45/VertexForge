#include "Utilities.hpp"
#include "Device.hpp"
#include "VulkanContext.hpp"
#include "print/Log.hpp"
#include <cstdlib>
#include <mutex>
#include <string_view>

namespace core {

	namespace
	{
		// Developer switch: NVIDIA has a second graphics queue, so the compute-only family would never be used there.
		bool forcesComputeFamily()
		{
			if (!debug) return false; // Debug and Development only
			const char* value = std::getenv("VF_ASYNC_COMPUTE_FAMILY");
			return value != nullptr && std::string_view(value) == "dedicated";
		}
	}

	QueueFamilyIndices Utilities::findQueueFamiliesFromDevice(const vk::PhysicalDevice& device, const vk::SurfaceKHR& surface)
	{
		const std::vector<vk::QueueFamilyProperties> properties = device.getQueueFamilyProperties();

		std::vector<QueueFamilyTraits> families;
		families.reserve(properties.size());
		for (uint32_t i = 0; i < static_cast<uint32_t>(properties.size()); ++i)
		{
			const bool presents = surface && device.getSurfaceSupportKHR(i, surface);
			families.push_back({properties[i].queueFlags, properties[i].queueCount, presents});
		}
		return selectQueueFamilies(families, forcesComputeFamily());
	}

	core::SwapchainSupportDetails Utilities::querySwapchainSupport(const vk::PhysicalDevice& device, const vk::SurfaceKHR& surface)
	{
		SwapchainSupportDetails details;
		details.capabilities = device.getSurfaceCapabilitiesKHR(surface);
		details.formats = device.getSurfaceFormatsKHR(surface);
		details.presentModes = device.getSurfacePresentModesKHR(surface);
		return details;
	}

	vk::UniqueCommandBuffer Utilities::beginSingleTimeCommands(const vk::Device& device, const vk::CommandPool& commandPool) {
		vk::CommandBufferAllocateInfo allocInfo{};
		allocInfo.commandPool = commandPool;
		allocInfo.level = vk::CommandBufferLevel::ePrimary;
		allocInfo.commandBufferCount = 1;

		vk::UniqueCommandBuffer commandBuffer;
		try {
			commandBuffer = std::move(device.allocateCommandBuffersUnique(allocInfo).front());
		}
		catch (const vk::SystemError& err) {
			vfLogError("Failed to allocate command buffer: {}", err.what());
			throw;
		}

		vk::CommandBufferBeginInfo beginInfo{};
		beginInfo.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;

		commandBuffer->begin(beginInfo);

		return commandBuffer;
	}

	void Utilities::endSingleTimeCommands(const vk::Queue& queue, const vk::UniqueCommandBuffer& commandBuffer, const vk::Fence& renderFence)
	{
		commandBuffer->end();

		vk::SubmitInfo submitInfo{};
		submitInfo.commandBufferCount = 1;
		submitInfo.pCommandBuffers = &(*commandBuffer);

		// This overload used to submit without holding Device::graphicsQueueMutex. When called
		// from a job-system worker (e.g. BufferUtilities::copyToBuffer uploading the navmesh
		// debug overlay) concurrently with the render thread's frame submit, the same VkQueue was
		// used from two threads -> validation THREADING ERROR -> DEVICE_LOST. Serialize via the
		// same graphics-queue mutex the render/present paths use. All production callers pass the
		// graphics queue; a null global device (e.g. CPU tests) falls back to an unlocked submit.
		Device* dev = VulkanContext::getDeviceRaw();

		auto doSubmit = [&]() {
			try {
				queue.submit(submitInfo, renderFence);
				queue.waitIdle();
			}
			catch (const vk::SystemError& err) {
				vfLogError("Failed to submit command buffer: {}", err.what());
			}
		};

		if (dev) {
			std::lock_guard<std::mutex> lock(dev->getGraphicsQueueMutex());
			doSubmit();
		} else {
			doSubmit();
		}
	}

	void Utilities::endSingleTimeCommands(const Device& device, const vk::UniqueCommandBuffer& commandBuffer, const vk::Fence& renderFence)
	{
		commandBuffer->end();

		vk::SubmitInfo submitInfo{};
		submitInfo.commandBufferCount = 1;
		submitInfo.pCommandBuffers = &(*commandBuffer);

		try {
			device.submitGraphics(submitInfo, renderFence);
			device.waitGraphicsIdle();
		}
		catch (const vk::SystemError& err) {
			vfLogError("Failed to submit command buffer: {}", err.what());
		}
	}

}
