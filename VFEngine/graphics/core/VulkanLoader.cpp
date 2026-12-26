#include "VulkanLoader.hpp"
#include "print/Log.hpp"

#include <stdexcept>

#ifdef VF_STREAMLINE_ENABLED
// Streamline is Windows-only. Included last: nothing after it may see windows.h's macros.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace core
{
    namespace
    {
        PFN_vkGetInstanceProcAddr resolveInstanceProcAddr()
        {
#ifdef VF_STREAMLINE_ENABLED
            // GetModuleHandleW, never LoadLibraryW: the executable imports sl.interposer.dll, so the module that slInit
            // (UpscaleManager::initStreamline) initialises is loaded under this name before main runs.
            const HMODULE interposer = GetModuleHandleW(L"sl.interposer.dll");
            if (!interposer)
            {
                vfLogError("Vulkan: sl.interposer.dll is not loaded, and every Vulkan call must go through Streamline's "
                           "interposer (VK-1832)");
                throw std::runtime_error("sl.interposer.dll is not loaded");
            }

            const auto proc =
                reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(interposer, "vkGetInstanceProcAddr"));
            if (!proc)
            {
                vfLogError("Vulkan: sl.interposer.dll does not export vkGetInstanceProcAddr (VK-1832)");
                throw std::runtime_error("sl.interposer.dll does not export vkGetInstanceProcAddr");
            }

            vfLogInfo("Using Streamline interposer vkGetInstanceProcAddr for Vulkan dispatch");
            return proc;
#else
            return vkGetInstanceProcAddr;
#endif
        }
    }

    PFN_vkGetInstanceProcAddr vulkanInstanceProcAddr()
    {
        // A function-local static: MainLoop asks first (for GLFW), Device::createInstance next, and the interposer is
        // looked up and logged once. A throw leaves it uninitialised, so a later call looks it up (and reports) again.
        static const PFN_vkGetInstanceProcAddr instanceProcAddr = resolveInstanceProcAddr();
        return instanceProcAddr;
    }
}
