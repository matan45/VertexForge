#include "ImguiRender.hpp"
#include <imgui_impl_vulkan.h>
#include <imgui_impl_glfw.h>
#include <IconsFontAwesome6.h>

#include "../core/Device.hpp"
#include "../core/SwapChain.hpp"
#include "../core/CommandPool.hpp"
#include "../core/DynamicRenderingHelpers.hpp"
#include "../window/Window.hpp"
#include "../core/Utilities.hpp"
#include "launch/UserStateLocation.hpp"
#include "launch/Utf8Path.hpp"
#include "print/Log.hpp"

#include <filesystem>
#include <stdexcept>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {
	// The Vulkan API version Dear ImGui's backend is told about: Device::createInstance's VkApplicationInfo::apiVersion.
	constexpr uint32_t kImguiVulkanApiVersion = VK_API_VERSION_1_3;

	struct ImguiVulkanLoader
	{
		VkInstance instance;
		VkDevice device;
		const char* firstMissing = nullptr;
	};

	// VK-1832: the imgui project is built with IMGUI_IMPL_VULKAN_NO_PROTOTYPES (premake5.lua), so Dear ImGui's Vulkan
	// backend links no Vulkan function and asks for each one by name, here, through the engine's dispatcher, which
	// starts from Streamline's interposer (VulkanLoader.hpp). The device is asked first: its vkGetDeviceProcAddr hands
	// out the same device-level entry points the engine's own vulkan-hpp calls use (VULKAN_HPP_DEFAULT_DISPATCHER.init
	// with the device loaded them that way). It returns null for an instance-level name (vkGetPhysicalDeviceProperties,
	// the surface queries, vkDestroySurfaceKHR), which the instance then resolves.
	PFN_vkVoidFunction loadImguiVulkanFunction(const char* name, void* userData)
	{
		auto& loader = *static_cast<ImguiVulkanLoader*>(userData);
		const auto& dispatcher = VULKAN_HPP_DEFAULT_DISPATCHER;
		PFN_vkVoidFunction function = dispatcher.vkGetDeviceProcAddr(loader.device, name);
		if (!function)
			function = dispatcher.vkGetInstanceProcAddr(loader.instance, name);
		if (!function && !loader.firstMissing)
			loader.firstMissing = name;
		return function;
	}
}

namespace imguiPass {

	ImguiRender::ImguiRender(core::Device& device, core::SwapChain& swapChain, core::CommandPool& commandPool,const window::Window* window) :
		device{ device }, swapChain{ swapChain }, commandPool{ commandPool }, window{ window }
	{

	}

	void ImguiRender::init()
	{
		// VK-1832: Dear ImGui's Vulkan functions are loaded before anything else. ImGui_ImplVulkan_Init only asserts that
		// they were (compiled out under NDEBUG), and LoadFunctions returns false at the first function it cannot get.
		// It needs no ImGui context: it fills the backend's global function table, which ImGui_ImplVulkan_Init copies.
		ImguiVulkanLoader loader{ static_cast<VkInstance>(device.getInstance()),
			static_cast<VkDevice>(device.getLogicalDevice()) };
		if (!ImGui_ImplVulkan_LoadFunctions(kImguiVulkanApiVersion, &loadImguiVulkanFunction, &loader))
		{
			vfLogError("ImGui: Vulkan function {} is unavailable through the Streamline interposer (VK-1832)",
				loader.firstMissing ? loader.firstMissing : "(unknown)");
			throw std::runtime_error("Dear ImGui's Vulkan backend could not load its Vulkan functions");
		}

		IMGUI_CHECKVERSION();
		ImGui::CreateContext();
		ImGui::StyleColorsDark();

		createDescriptorPool();

		// Setup Platform/Renderer back ends with dynamic rendering
		ImGui_ImplGlfw_InitForVulkan(window->getWindowPtr(), true);
		ImGui_ImplVulkan_InitInfo initInfo{};
		initInfo.ApiVersion = kImguiVulkanApiVersion;
		initInfo.Instance = device.getInstance();
		initInfo.PhysicalDevice = device.getPhysicalDevice();
		initInfo.Device = device.getLogicalDevice();
		initInfo.QueueFamily = device.getQueueFamilyIndices().graphicsAndComputeFamily.value();
		initInfo.Queue = device.getGraphicsQueue();
		initInfo.PipelineCache = device.getPipelineCache();
		initInfo.DescriptorPool = imGuiDescriptorPool;
		initInfo.MinImageCount = swapChain.getImageCount();
		initInfo.ImageCount = swapChain.getImageCount();
		initInfo.Allocator = VK_NULL_HANDLE;
		initInfo.UseDynamicRendering = true;

		VkFormat swapFormat = static_cast<VkFormat>(swapChain.getSwapchainImageFormat());
		VkPipelineRenderingCreateInfoKHR pipelineRendering{};
		pipelineRendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
		pipelineRendering.colorAttachmentCount = 1;
		pipelineRendering.pColorAttachmentFormats = &swapFormat;
		initInfo.PipelineInfoMain.PipelineRenderingCreateInfo = pipelineRendering;
		initInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;

		if (!ImGui_ImplVulkan_Init(&initInfo))
		{
			vfLogError("ImGui: the Vulkan backend failed to initialize");
			throw std::runtime_error("Dear ImGui's Vulkan backend failed to initialize");
		}

		// Multi-viewports (ImGuiConfigFlags_ViewportsEnable) must stay off (VK-1832): Dear ImGui would then create one
		// extra swapchain per platform window through the interposer. DLSS-G attaches to every swapchain created through
		// it and supports only one, and Streamline 2.14's Reflex tracks only the last-created swapchain.
		ImGuiIO& io = ImGui::GetIO();
		io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;       // Enable Keyboard Controls
		io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;           // Enable Docking

		// Lock the settings file to an absolute path. ImGui's default "imgui.ini" is
		// relative to the current working dir, which IDE launchers (Rider/VS) set to
		// the project folder — so the window layout silently saved somewhere else and
		// appeared not to persist. VK-1732: launch::processUserState() decides where:
		// next to the executable in the dev tree, ~/.vertexforge/editor/imgui.ini in an
		// installed engine (the MSI deletes the install folder on every upgrade; Main
		// created the folder). UTF-8: ImGui's ImFileOpen converts the name from UTF-8.
		// The string must outlive the context: ImGui keeps the pointer, not a copy.
		static std::string imguiIniPath;
		imguiIniPath = launch::pathToUtf8(launch::processUserState().imguiIniFile);
		io.IniFilename = imguiIniPath.c_str();

		// Load a custom font
		io.Fonts->AddFontFromFileTTF("../../resources/editor/Roboto-Regular.ttf", 18.0f);

		// Font Awesome icon font configuration
		const ImWchar icons_ranges[] = { ICON_MIN_FA, ICON_MAX_FA, 0 }; // Icon range

		ImFontConfig config;
		config.MergeMode = true; // Merge icon font with the default one
		config.PixelSnapH = true;

		// Load Font Awesome font (ensure the path points to the Font Awesome .ttf file)
		io.Fonts->AddFontFromFileTTF("../../resources/editor/fa-solid-900.ttf", 16.0f, &config, icons_ranges);

		ImGui::StyleColorsDark();
	}

	void ImguiRender::cleanUp() const
	{
		ImGui_ImplVulkan_Shutdown();
		ImGui_ImplGlfw_Shutdown();
		ImGui::DestroyContext();

		device.getLogicalDevice().destroyDescriptorPool(imGuiDescriptorPool);
	}

	void ImguiRender::recreate()
	{
		// Nothing to recreate - dynamic rendering uses swapchain image views directly
	}

	void ImguiRender::render(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const
	{
		ImGui::Render();
		ImDrawData* drawData = ImGui::GetDrawData();

		renderFromSnapshot(commandBuffer, imageIndex, drawData);

		drawData->Clear();
	}

	void ImguiRender::generateAndSnapshotDrawData()
	{
		ImGui::Render();
		ImDrawData* drawData = ImGui::GetDrawData();

		// Write to the current write slot (render thread reads from the other slot)
		uint32_t wi = writeIndex.load(std::memory_order_relaxed);
		snapshots[wi].snapshot(drawData);

		// Publish: make the write slot the new read slot
		readIndex.store(wi, std::memory_order_release);

		// Flip write slot for next frame
		writeIndex.store(1 - wi, std::memory_order_relaxed);

		drawData->Clear();
	}

	void ImguiRender::renderSnapshotted(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex)
	{
		uint32_t ri = readIndex.load(std::memory_order_acquire);
		ImDrawData* snapshotData = snapshots[ri].getDrawData();

		if (snapshotData)
		{
			renderFromSnapshot(commandBuffer, imageIndex, snapshotData);
		}
		else
		{
			renderEmpty(commandBuffer, imageIndex);
		}
	}

	void ImguiRender::renderEmpty(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex) const
	{
		vk::Image swapchainImage = swapChain.getSwapchainImage(imageIndex);

		core::transitionSwapchainForRendering(commandBuffer, swapchainImage);

		auto colorAttach = core::colorClear(swapChain.getSwapchainImageView(imageIndex),
			vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}});

		core::DynamicRenderingInfo dynInfo{};
		dynInfo.extent = swapChain.getDisplayExtent();
		dynInfo.colorAttachments = {colorAttach};

		core::beginDynamicRendering(commandBuffer, dynInfo);
		core::endDynamicRendering(commandBuffer);

		core::transitionSwapchainForPresent(commandBuffer, swapchainImage);
	}

	void ImguiRender::renderFromSnapshot(const vk::CommandBuffer& commandBuffer, uint32_t imageIndex,
	                                      ImDrawData* snapshotDrawData) const
	{
		if (!snapshotDrawData)
			return;

		vk::Image swapchainImage = swapChain.getSwapchainImage(imageIndex);

		core::transitionSwapchainForRendering(commandBuffer, swapchainImage);

		auto colorAttach = core::colorClear(swapChain.getSwapchainImageView(imageIndex),
			vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}});

		core::DynamicRenderingInfo dynInfo{};
		dynInfo.extent = swapChain.getDisplayExtent();
		dynInfo.colorAttachments = {colorAttach};

		core::beginDynamicRendering(commandBuffer, dynInfo);

		ImGui_ImplVulkan_RenderDrawData(snapshotDrawData, commandBuffer);

		core::endDynamicRendering(commandBuffer);

		core::transitionSwapchainForPresent(commandBuffer, swapchainImage);
	}


	void ImguiRender::createDescriptorPool()
	{
		std::vector<vk::DescriptorPoolSize> poolSizes =
		{
			{ vk::DescriptorType::eSampler, 1000 },
			{ vk::DescriptorType::eCombinedImageSampler, 1000 },
			{ vk::DescriptorType::eSampledImage, 1000 },
			{ vk::DescriptorType::eStorageImage, 1000 },
			{ vk::DescriptorType::eUniformTexelBuffer , 1000 },
			{ vk::DescriptorType::eStorageTexelBuffer, 1000 },
			{ vk::DescriptorType::eUniformBuffer, 1000 },
			{ vk::DescriptorType::eStorageBuffer, 1000 },
			{ vk::DescriptorType::eUniformBufferDynamic, 1000 },
			{ vk::DescriptorType::eStorageBufferDynamic, 1000 },
			{ vk::DescriptorType::eInputAttachment , 1000 }
		};

		vk::DescriptorPoolCreateInfo poolInfo = {};
		poolInfo.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
		poolInfo.maxSets = static_cast <uint32_t>(1000 * poolSizes.size());
		poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
		poolInfo.pPoolSizes = poolSizes.data();

		try
		{
			imGuiDescriptorPool = device.getLogicalDevice().createDescriptorPool(poolInfo);
		}
		catch (vk::SystemError& err)
		{
			vfLogError("failed to create DescriptorPool {}", err.what());
		}
	}

}
