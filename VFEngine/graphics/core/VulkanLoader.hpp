#pragma once

// VK-1832: the one place every Vulkan entry point of the engine starts from. Streamline's ProgrammingGuide (section
// 2.1) asks an application to take vkGetInstanceProcAddr from sl.interposer.dll instead of the Vulkan loader, so that
// every Vulkan call passes through the interposer, which hooks the instance, device, surface and swapchain calls DLSS,
// DLSS-G and Reflex depend on. Editor.exe and Runtime.exe therefore import nothing from the Vulkan loader DLL (the
// interposer loads it itself), and three users start here:
//   - core::Device::createInstance initialises vulkan-hpp's default dispatcher with it;
//   - window::Window::initWindow hands it to GLFW (glfwInitVulkanLoader) before glfwInit, so GLFW creates the window
//     surface through the interposer that later destroys it;
//   - imguiPass::ImguiRender::init loads Dear ImGui's Vulkan backend functions (ImGui_ImplVulkan_LoadFunctions,
//     IMGUI_IMPL_VULKAN_NO_PROTOTYPES on the imgui project) through that dispatcher.
// test_vulkan_imports checks the built executables' imports and pins these call sites.

#include <vulkan/vulkan_core.h>

namespace core
{
    // sl.interposer.dll's vkGetInstanceProcAddr. Graphics always builds with VF_STREAMLINE_ENABLED; the #else branch in
    // VulkanLoader.cpp would need the Vulkan loader library linked again, which nothing does since VK-1832, so a build
    // without Streamline would first have to add it back. Resolved and logged once, on the first call (MainLoop's, for
    // GLFW); every later call (Device::createInstance) returns the same pointer. Throws std::runtime_error, after
    // logging an error, when the interposer is not loaded or does not export the function. Neither happens in a
    // started process: an executable that creates a core::Device imports sl.interposer.dll at load time
    // (UpscaleManager's Streamline calls, sl.interposer.lib), so the process would not have started without it.
    [[nodiscard]] PFN_vkGetInstanceProcAddr vulkanInstanceProcAddr();
}
