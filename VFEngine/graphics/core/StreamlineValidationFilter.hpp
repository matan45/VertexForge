#pragma once

// VK-1843: DLSS Frame Generation's frame pacer presents through Streamline's own command context, which signals ONE
// binary present semaphore for every vkQueuePresentKHR (Streamline v2.14.16 source/platforms/sl.chi/vulkan.cpp,
// m_presentSemaphore), so the validation layer reports that it "may still be in use by" the swapchain
// (VUID-vkQueueSubmit2-semaphore-03868; NVIDIA-RTX/Streamline issue #112). The submission is Streamline's, so the
// engine can only filter the message. Streamline 2.11.1 named that semaphore "SL_present_semaphore", which
// core::Device's message filter matched; since 2.12 every object is named "nv." + plugin + "." + detail
// (SL_COMPOSE_NAME, sl.chi/compute.h), here "nv.sl.dlss_g.cmdCtx.pacer.present-semaphore", and 2.14 submits through
// vkQueueSubmit2. The filter matches the VUID and the SEMAPHORE's name in the callback's pObjects, never the message
// text: the text also names Streamline's queue, so an engine semaphore signaled on that queue must still report (the
// engine names no Vulkan object). Pure and Vulkan-free so Tests includes it; the rule table in ValidationMessages.hpp
// uses it (VK-1819). Remove it once Streamline fixes issue #112.
//
// VK-1940: hasStreamlineObject answers the wider question, whether Streamline created one of the objects at all.

#include <array>
#include <span>
#include <string_view>

namespace core::streamlinevalidation
{
    // The layer's "binary semaphore signaled while it may still be in use" VUIDs for the two paths Streamline submits
    // through: vkQueueSubmit2 (2.14 with synchronization2, which the engine enables) and vkQueueSubmit (its fallback).
    // vkQueueSubmit2KHR reports the core VUID. Streamline never binds sparse memory.
    inline constexpr std::array<std::string_view, 2> kSemaphoreSignalVuids{
        "VUID-vkQueueSubmit2-semaphore-03868", "VUID-vkQueueSubmit-pSignalSemaphores-00067"};

    // The prefix of every object Streamline's DLSS-G plugin ("sl.dlss_g") names.
    inline constexpr std::string_view kDlssGObjectPrefix = "nv.sl.dlss_g.";

    // VK_OBJECT_TYPE_SEMAPHORE as a plain number (Device.cpp static_asserts it): this header needs no Vulkan.
    inline constexpr int kSemaphoreObjectType = 5;

    // One entry of VkDebugUtilsMessengerCallbackDataEXT::pObjects.
    struct ObjectName
    {
        int type = 0;          // VkObjectType
        std::string_view name; // pObjectName; empty when the object has no name
    };

    // The prefix of every object Streamline names itself: its plugins and its compute layer are all called "sl.<name>".
    inline constexpr std::string_view kStreamlineObjectPrefix = "nv.sl.";

    // Whether Streamline created one of the objects. The engine names no Vulkan object, so its own never match. But with
    // Frame Generation on, the swapchain images the engine gets can be DLSS-G's, and then an engine mistake on one of them
    // is dropped too: read the counts of validation_get after a change to the swapchain code.
    inline bool hasStreamlineObject(std::span<const ObjectName> objects)
    {
        for (const ObjectName& object : objects)
        {
            if (object.name.starts_with(kStreamlineObjectPrefix))
            {
                return true;
            }
        }
        return false;
    }

    inline bool isSemaphoreSignalVuid(std::string_view vuid)
    {
        for (const std::string_view known : kSemaphoreSignalVuids)
        {
            if (vuid == known)
            {
                return true;
            }
        }
        return false;
    }

    inline bool isDlssGSemaphore(const ObjectName& object)
    {
        return object.type == kSemaphoreObjectType && object.name.starts_with(kDlssGObjectPrefix);
    }

    // Whether the message is DLSS-G signaling one of its own semaphores again. A DLSS-G name on another object (its
    // queue) does not count.
    inline bool isDlssGSemaphoreSignalError(std::string_view vuid, std::span<const ObjectName> objects)
    {
        if (!isSemaphoreSignalVuid(vuid))
        {
            return false;
        }
        for (const ObjectName& object : objects)
        {
            if (isDlssGSemaphore(object))
            {
                return true;
            }
        }
        return false;
    }
}
