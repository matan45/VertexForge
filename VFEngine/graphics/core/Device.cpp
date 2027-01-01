#include "Device.hpp"
#include "VulkanMemoryManager.hpp"
#include "ValidationLayerSettings.hpp"
#include "StreamlineValidationFilter.hpp"
#include "ValidationMessages.hpp"
#include "VulkanLoader.hpp"
#include "print/Log.hpp"
#include "../window/Window.hpp"
#include "../render/upscaling/UpscaleManager.hpp"

#include <cassert>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <unordered_set>

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

// Whether a layer offers an instance extension (vkEnumerateInstanceExtensionProperties with that layer's name).
static bool layerOffersInstanceExtension(const char* layerName, const char* extensionName)
{
    uint32_t count = 0;
    if (vk::enumerateInstanceExtensionProperties(layerName, &count, nullptr) != vk::Result::eSuccess)
    {
        return false;
    }
    std::vector<vk::ExtensionProperties> properties(count);
    if (vk::enumerateInstanceExtensionProperties(layerName, &count, properties.data()) != vk::Result::eSuccess)
    {
        return false;
    }
    for (uint32_t i = 0; i < count; ++i)
    {
        if (std::strcmp(properties[i].extensionName.data(), extensionName) == 0)
        {
            return true;
        }
    }
    return false;
}


// VK-1843: the filter header names VkObjectType values as plain numbers (Tests includes it without Vulkan).
static_assert(core::streamlinevalidation::kSemaphoreObjectType == static_cast<int>(VK_OBJECT_TYPE_SEMAPHORE));

static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
    VkDebugUtilsMessageTypeFlagsEXT messageType,
    const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
    void* pUserData)
{
    // Known Streamline artifacts are dropped: it copies resources internally (nv.sl.common.clone.tagVolatile.* since
    // Streamline 2.12) and creates objects of its own. Which ones, and why, is the rule table in ValidationMessages.hpp,
    // which also counts them (VK-1819).
    const auto textOf = [](const char* text)
    { return text != nullptr ? std::string_view(text) : std::string_view{}; };

    std::vector<core::streamlinevalidation::ObjectName> objects;
    if (pCallbackData->pObjects != nullptr)
    {
        objects.reserve(pCallbackData->objectCount);
        for (uint32_t i = 0; i < pCallbackData->objectCount; ++i)
        {
            const VkDebugUtilsObjectNameInfoEXT& object = pCallbackData->pObjects[i];
            objects.push_back({static_cast<int>(object.objectType), textOf(object.pObjectName)});
        }
    }

    using core::validationmessages::Action;
    using core::validationmessages::Severity;

    Severity severity = Severity::Info;
    if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
    {
        severity = Severity::Warning;
    }
    else if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
    {
        severity = Severity::Error;
    }

    const std::string_view message = textOf(pCallbackData->pMessage);
    const Action action = static_cast<core::validationmessages::MessageLog*>(pUserData)
                              ->record(severity, textOf(pCallbackData->pMessageIdName), objects, message);
    if (action == Action::Drop)
    {
        return VK_FALSE;
    }

    const char* note = action == Action::LogSuppressed ? " (normally suppressed)" : "";
    switch (severity)
    {
    case Severity::Warning:
        vfLogWarning("Validation layer warning{}: {}", note, message);
        break;
    case Severity::Error:
        vfLogError("Validation layer error{}: {}", note, message);
        break;
    case Severity::Info:
        vfLogInfo("Validation layer message{}: {}", note, message);
        break;
    }
    return VK_FALSE;
}


namespace core
{
    Device::Device(const window::Window* window) : window{window}
    {
    }

    Device::~Device() = default;

    void Device::init(bool enablePipelineCache)
    {
        // Initialize Streamline SDK BEFORE Vulkan calls so it can intercept
        // vkCreateInstance/vkCreateDevice for DLSS/Reflex setup.
        render::upscaling::UpscaleManager::initStreamline();

        createInstance();
        createDebugMessenger();
        pickPhysicalDevice();
        createLogicalDevice();
        queryMeshShaderCapabilities();
        queryRayQueryCapabilities();
        createStagingCommandPool();
        if (enablePipelineCache)
        {
            createPipelineCache();
        }

        memoryManager = std::make_unique<VulkanMemoryManager>(*this);

        // Provide Vulkan device info to Streamline after device is fully created
        if (render::upscaling::UpscaleManager::isStreamlineAvailable())
        {
            upscaleManager = std::make_unique<render::upscaling::UpscaleManager>();
            upscaleManager->setVulkanDevice(*this);
        }
    }

    void Device::cleanUp()
    {
        savePipelineCacheToDisk();
        pipelineCache.reset();

        // Reset staging command pool before device
        stagingCommandPool.reset();

        // Wait for GPU to finish all work before Streamline cleanup
        if (logicalDevice)
            logicalDevice.get().waitIdle();

        // Shut down Streamline before destroying memory manager and device
        if (upscaleManager)
        {
            upscaleManager->shutdown();
            upscaleManager.reset();
        }

        // Destroy memory manager after all subsystems have cleaned up their buffers,
        // but before the logical device is destroyed
        memoryManager.reset();

        if (surface)
        {
            instance->destroySurfaceKHR(surface);
        }

        logicalDevice.reset();

        if (debug && debugMessenger)
        {
            instance->destroyDebugUtilsMessengerEXT(debugMessenger, nullptr, dldi);
        }
    }

    void Device::createInstance()
    {
        // VK-1832: every Vulkan call goes through Streamline's interposer (VulkanLoader.hpp), so that Streamline sees
        // every Vulkan object DLSS, DLSS-G and Reflex touch.
        vulkanProcAddr = core::vulkanInstanceProcAddr();
        VULKAN_HPP_DEFAULT_DISPATCHER.init(vulkanProcAddr);

        // The executables no longer import the Vulkan loader DLL at load time; the interposer loads it on demand. A
        // machine without a Vulkan runtime therefore fails here, with a message, instead of at process start: the
        // interposer then has no vkCreateInstance to hand out.
        if (!VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateInstance)
        {
            vfLogError("Vulkan: no Vulkan runtime found (vkCreateInstance is unavailable); install or update the GPU "
                       "driver");
            throw std::runtime_error("no Vulkan runtime: vkCreateInstance is unavailable");
        }

        vk::ApplicationInfo appInfo{
            "Vulkan App",
            VK_MAKE_VERSION(1, 0, 0),
            "Engine",
            VK_MAKE_VERSION(1, 0, 0),
            VK_API_VERSION_1_3
        };

        std::vector<const char*> extensions = getRequiredExtensions();

        vk::InstanceCreateInfo createInfo{};
        createInfo.pApplicationInfo = &appInfo;

        // VK-1827: the validation layer wraps every handle (its unique_handles setting). Streamline 2.11's Reflex
        // reached the driver below the layer (NvLowLatencyVk -> NVAPI), so the driver received the layer's wrapped
        // low-latency semaphore and dereferenced it: the first Reflex sleep crashed every validated build (Frame
        // Generation forces Reflex on). Streamline 2.14 tries VK_NV_low_latency2 first, which goes through the
        // dispatch chain, but keeps NvLowLatencyVk as its fallback (VK-1831), so this stays. Turn the wrapping off;
        // when the layer offers no way to, record it so UpscaleManager reports Reflex as unsupported instead. The
        // setting storage lives until createInstanceUnique.
        //
        // Only the settings structure is chained: VK_EXT_layer_settings / VK_EXT_validation_features are NOT added to
        // ppEnabledExtensionNames. Streamline's vkCreateInstance proxy (sl.interposer) checks every requested
        // extension against the global vkEnumerateInstanceExtensionProperties(NULL) list and returns
        // VK_ERROR_EXTENSION_NOT_PRESENT for one only a layer provides, so enabling them failed instance creation.
        // The proxy forwards pNext unchanged, and the layer's settings library finds VkLayerSettingsCreateInfoEXT in
        // the chain whether or not the extension is enabled. Asking the layer whether it offers the extension only
        // tells us that it is new enough to understand the structure.
        const vk::Bool32 uniqueHandlesValue = VK_FALSE;
        const vk::LayerSettingEXT uniqueHandlesSetting{
            validationLayers[0], "unique_handles", vk::LayerSettingTypeEXT::eBool32, 1, &uniqueHandlesValue};
        const vk::LayerSettingsCreateInfoEXT layerSettings{1, &uniqueHandlesSetting};
        const vk::ValidationFeatureDisableEXT uniqueHandlesFeature = vk::ValidationFeatureDisableEXT::eUniqueHandles;
        vk::ValidationFeaturesEXT validationFeatures{};
        validationFeatures.disabledValidationFeatureCount = 1;
        validationFeatures.pDisabledValidationFeatures = &uniqueHandlesFeature;

        validationHandleWrapping = false;
        // VK-1940: checked first, because vkCreateInstance fails when it is asked for a layer that is not installed.
        validationLayerEnabled = debug && checkValidationLayerSupport();
        if (validationLayerEnabled)
        {
            createInfo.enabledLayerCount = static_cast<uint32_t>(validationLayers.size());
            createInfo.ppEnabledLayerNames = validationLayers.data();

            if (layerOffersInstanceExtension(validationLayers[0], VK_EXT_LAYER_SETTINGS_EXTENSION_NAME))
            {
                createInfo.pNext = &layerSettings;
                vfLogInfo("Validation layer: handle wrapping (unique_handles) disabled through {} (VK-1827: NVIDIA "
                          "Reflex reaches the driver below the layer). A vkconfig, vk_layer_settings.txt or "
                          "environment setting that could turn it back on is checked next (VK-1830).",
                          VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
            }
            else if (layerOffersInstanceExtension(validationLayers[0], VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME))
            {
                createInfo.pNext = &validationFeatures;
                vfLogInfo("Validation layer: handle wrapping (unique_handles) disabled through {} (VK-1827: NVIDIA "
                          "Reflex reaches the driver below the layer). A vkconfig, vk_layer_settings.txt or "
                          "environment setting that could turn it back on is checked next (VK-1830).",
                          VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
            }
            else
            {
                validationHandleWrapping = true;
                vfLogWarning("Validation layer: it offers neither {} nor {}, so its handle wrapping stays on; NVIDIA "
                             "Reflex (and DLSS Frame Generation, which needs it) will be reported unsupported (VK-1827)",
                             VK_EXT_LAYER_SETTINGS_EXTENSION_NAME, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
            }

            // VK-1830: the layer reads unique_handles from the environment, then from vk_layer_settings.txt, and only
            // then from the structure chained above, and vkconfig's "Handle Wrapping" defaults to true. When one of
            // them may turn the wrapping back on, count it as on, so UpscaleManager keeps Reflex, its latency markers
            // and DLSS Frame Generation off instead of letting the driver crash on a wrapped handle.
            if (!validationHandleWrapping)
            {
                if (const std::optional<std::string> turnedOnBy =
                        validationsettings::uniqueHandlesTurnedOnBy(validationsettings::readUniqueHandlesSettings()))
                {
                    validationHandleWrapping = true;
                    vfLogWarning("Validation layer: {} may turn handle wrapping (unique_handles) back on, so NVIDIA "
                                 "Reflex, its latency markers and DLSS Frame Generation will be reported unsupported "
                                 "(VK-1830). To keep them, set it to false or remove it (vkconfig: untick Handle "
                                 "Wrapping).", *turnedOnBy);
                }
            }
        }

        createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
        createInfo.ppEnabledExtensionNames = extensions.data();

        try
        {
            instance = vk::createInstanceUnique(createInfo);
            // Initialize dispatcher with instance for instance-level functions
            VULKAN_HPP_DEFAULT_DISPATCHER.init(*instance);
        }
        catch (const vk::SystemError& err)
        {
            vfLogError("Failed to create Vulkan instance: {}", err.what());
            throw;
        }


        uint32_t version{0};
        if (vk::Result result = vk::enumerateInstanceVersion(&version); result == vk::Result::eSuccess)
        {
            vfLogInfo("Vulkan API version: {}.{}.{}",
                      VK_API_VERSION_MAJOR(version),
                      VK_API_VERSION_MINOR(version),
                      VK_API_VERSION_PATCH(version));
        }
        else
        {
            vfLogError("Failed to enumerate Vulkan instance version. Error code: {}", vk::to_string(result));
        }

        if (window)
        {
            surface = window->createWindowSurface(instance);
        }
    }

    std::vector<const char*> Device::getRequiredExtensions() const
    {
        std::vector<const char*> extensions;

        if (window)
        {
            uint32_t glfwExtensionCount = 0;
            const char** glfwExtensions = glfwGetRequiredInstanceExtensions(&glfwExtensionCount);
            extensions.assign(glfwExtensions, glfwExtensions + glfwExtensionCount);
        }

        if (debug)
        {
            extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }

        // Add Streamline SDK required instance extensions (for DLSS)
        auto slExtensions = render::upscaling::UpscaleManager::getRequiredInstanceExtensions();
        extensions.insert(extensions.end(), slExtensions.begin(), slExtensions.end());

        return extensions;
    }

    void Device::createDebugMessenger()
    {
        using enum vk::DebugUtilsMessageTypeFlagBitsEXT;
        if (!debug) return;

        dldi = vk::detail::DispatchLoaderDynamic(*instance, vulkanProcAddr);

        vk::DebugUtilsMessengerCreateInfoEXT createInfo{};
        createInfo.messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
            vk::DebugUtilsMessageSeverityFlagBitsEXT::eError;
        createInfo.messageType = eGeneral | eValidation | ePerformance;
        createInfo.pfnUserCallback = reinterpret_cast<vk::PFN_DebugUtilsMessengerCallbackEXT>(debugCallback);
        createInfo.pUserData = &validationMessages;

        try
        {
            debugMessenger = instance->createDebugUtilsMessengerEXT(createInfo, nullptr, dldi);
        }
        catch (const vk::SystemError& err)
        {
            vfLogError("Failed to set up debug messenger: {}", err.what());
            throw;
        }
    }

    ValidationReport Device::validationReport() const
    {
        ValidationReport report;
        report.compiledIn = debug;
        report.active = validationLayerEnabled && static_cast<bool>(debugMessenger);
        report.messages = validationMessages.snapshot();
        return report;
    }

    bool Device::setLogSuppressedValidation(bool enabled)
    {
        return validationMessages.setLogSuppressed(enabled);
    }

    void Device::pickPhysicalDevice()
    {
        const std::vector<vk::PhysicalDevice> devices = instance->enumeratePhysicalDevices();

        if (debug)
        {
            vfLogDebug("Found {} devices with Vulkan support.", devices.size());
        }

        for (const vk::PhysicalDevice& device : devices)
        {
            if (isDeviceSuitable(device))
            {
                physicalDevice = device;
                if (debug)
                {
                    vfLogInfo("Selected physical device: {}",
                              static_cast<const char*>(physicalDevice.getProperties().deviceName));

                    auto extensions = physicalDevice.enumerateDeviceExtensionProperties();
                    for (const auto* req : deviceExtensions)
                    {
                        bool found = false;
                        for (const auto& ext : extensions)
                        {
                            if (strcmp(ext.extensionName.data(), req) == 0) { found = true; break; }
                        }
                        vfLogInfo("  Extension {}: {}", req, found ? "supported" : "NOT supported");
                    }
                }
                break;
            }
        }

        if (!physicalDevice)
        {
            vfLogError("Failed to find a suitable GPU!");
        }
    }

    void Device::createLogicalDevice()
    {
        queueFamilyIndices = Utilities::findQueueFamiliesFromDevice(physicalDevice, surface);
        bufferQueueSharing = bufferSharing(queueFamilyIndices);
        asyncImageQueueSharing = asyncImageSharing(queueFamilyIndices);

        // Precondition: pickPhysicalDevice() ensures queue families are available
        assert((window ? queueFamilyIndices.isComplete() : queueFamilyIndices.isCompleteHeadless()) &&
            "Queue families must be complete - was pickPhysicalDevice() called first?");

        // Queue priorities: graphics=1.0, async compute=0.5
        const std::array<float, 2> queuePriorities = {1.0f, 0.5f};

        std::unordered_set<uint32_t> uniqueQueueFamilies;
        uniqueQueueFamilies.insert(queueFamilyIndices.graphicsAndComputeFamily.value());
        if (queueFamilyIndices.presentFamily.has_value())
        {
            uniqueQueueFamilies.insert(queueFamilyIndices.presentFamily.value());
        }

        // Add dedicated transfer queue if available and different
        if (queueFamilyIndices.hasDedicatedTransferQueue())
        {
            uniqueQueueFamilies.insert(queueFamilyIndices.transferFamily.value());
        }

        // Add dedicated async compute family if it's a different family
        if (queueFamilyIndices.hasDedicatedComputeFamily())
        {
            uniqueQueueFamilies.insert(queueFamilyIndices.asyncComputeFamily.value());
        }

        std::vector<vk::DeviceQueueCreateInfo> queueCreateInfos;
        for (uint32_t queueFamily : uniqueQueueFamilies)
        {
            vk::DeviceQueueCreateInfo queueCreateInfo{};
            queueCreateInfo.queueFamilyIndex = queueFamily;

            // Request 2 queues from graphics+compute family when using second queue for async compute
            if (queueFamily == queueFamilyIndices.graphicsAndComputeFamily.value() &&
                queueFamilyIndices.asyncComputeUsesSecondQueue)
            {
                queueCreateInfo.queueCount = 2;
                queueCreateInfo.pQueuePriorities = queuePriorities.data();
            }
            else
            {
                queueCreateInfo.queueCount = 1;
                queueCreateInfo.pQueuePriorities = queuePriorities.data(); // Uses first element (1.0f)
            }
            queueCreateInfos.push_back(queueCreateInfo);
        }

        vk::PhysicalDeviceFeatures deviceFeatures{};
        deviceFeatures.samplerAnisotropy = VK_TRUE;
        deviceFeatures.independentBlend = VK_TRUE;
        deviceFeatures.textureCompressionBC = VK_TRUE;

        vk::PhysicalDeviceFeatures supportedFeatures = physicalDevice.getFeatures();
        if (supportedFeatures.fillModeNonSolid)
        {
            deviceFeatures.fillModeNonSolid = VK_TRUE;
        }
        // VK-1209: virtual texturing writes page-request feedback (atomicOr) from the fragment stage.
        if (supportedFeatures.fragmentStoresAndAtomics)
        {
            deviceFeatures.fragmentStoresAndAtomics = VK_TRUE;
        }
        // VK-1481 Phase 2: multi-draw indirect for the merged VFX pass (drawCount > 1), and
        // firstInstance in indirect draws (the VFX compute writes a non-zero firstInstance =
        // particleOffset per emitter — this makes that spec-valid and enables the merge).
        // These are hard REQUIREMENTS of the merged VFX draw path (it emits drawCount = runLen > 1 with a
        // non-zero firstInstance) — there is no fallback. A device lacking them would render VFX
        // incorrectly, so surface it loudly (near-universal on desktop GPUs).
        if (supportedFeatures.multiDrawIndirect)
        {
            deviceFeatures.multiDrawIndirect = VK_TRUE;
        }
        else
        {
            vfLogError("Device lacks multiDrawIndirect — the merged VFX draw path (VK-1481 Phase 2) "
                       "requires it; particle VFX will render incorrectly on this GPU.");
        }
        if (supportedFeatures.drawIndirectFirstInstance)
        {
            deviceFeatures.drawIndirectFirstInstance = VK_TRUE;
        }
        else
        {
            vfLogError("Device lacks drawIndirectFirstInstance — the VFX indirect draws use a non-zero "
                       "firstInstance (per-emitter particleOffset); VFX will render incorrectly on this GPU.");
        }

        // required for gl_BaseInstance in shaders
        vk::PhysicalDeviceVulkan11Features vulkan11Features{};
        vulkan11Features.shaderDrawParameters = VK_TRUE;

        // Vulkan 1.2 features (required for drawIndirectCount, descriptor indexing, buffer device address)
        vk::PhysicalDeviceVulkan12Features vulkan12Features{};
        vulkan12Features.drawIndirectCount = VK_TRUE;
        vulkan12Features.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
        vulkan12Features.runtimeDescriptorArray = VK_TRUE;
        vulkan12Features.descriptorBindingPartiallyBound = VK_TRUE;
        // Mandatory with descriptorIndexing. A new bindless slot is written while submitted frames use the others.
        vulkan12Features.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
        vulkan12Features.descriptorBindingVariableDescriptorCount = VK_TRUE;
        vulkan12Features.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
        vulkan12Features.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
        vulkan12Features.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
        vulkan12Features.descriptorBindingUniformBufferUpdateAfterBind = VK_TRUE;
        // Required for acceleration structures.
        // Note: Streamline injects VK_EXT_buffer_device_address which technically conflicts
        // with the Vulkan 1.2 core feature. The validation warning is suppressed in debugCallback
        // (VUID-VkDeviceCreateInfo-pNext-04748) — both paths enable the same functionality.
        vulkan12Features.bufferDeviceAddress = VK_TRUE;
        vulkan12Features.timelineSemaphore = VK_TRUE; // Required for async compute synchronization
        vulkan12Features.pNext = &vulkan11Features;

        vk::PhysicalDeviceVulkan13Features vulkan13Features{};
        vulkan13Features.synchronization2 = VK_TRUE; // Required for pipelineBarrier2KHR (render graph + depth copy)
        vulkan13Features.dynamicRendering = VK_TRUE; // Required for vkCmdBeginRendering (render graph migration)
        vulkan13Features.shaderDemoteToHelperInvocation = VK_TRUE;
        vulkan13Features.maintenance4 = VK_TRUE; // Required for mesh shader LocalSizeId
        // Streamline keeps its swapchain data in a private data slot and does not ask for the feature itself (VK-1990).
        // Every Vulkan 1.3 device has it.
        vulkan13Features.privateData = VK_TRUE;
        vulkan13Features.pNext = &vulkan12Features;

        // Ray query features (VK_KHR_ray_query)
        vk::PhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{};
        rayQueryFeatures.rayQuery = VK_TRUE;
        rayQueryFeatures.pNext = &vulkan13Features;

        // Acceleration structure features (VK_KHR_acceleration_structure)
        vk::PhysicalDeviceAccelerationStructureFeaturesKHR accelStructFeatures{};
        accelStructFeatures.accelerationStructure = VK_TRUE;
        accelStructFeatures.descriptorBindingAccelerationStructureUpdateAfterBind = VK_TRUE;
        accelStructFeatures.pNext = &rayQueryFeatures;

        // Extended dynamic state 3: dynamic rasterization samples (VK_EXT_extended_dynamic_state3)
        // so a single pipeline can render at MSAA Nx (main viewport) and 1x (RenderTexture/preview).
        vk::PhysicalDeviceExtendedDynamicState3FeaturesEXT extDynState3Features{};
        extDynState3Features.extendedDynamicState3RasterizationSamples = VK_TRUE;
        extDynState3Features.pNext = &accelStructFeatures;

        // Mesh shader features (VK_EXT_mesh_shader)
        vk::PhysicalDeviceMeshShaderFeaturesEXT meshShaderFeatures{};
        meshShaderFeatures.taskShader = VK_TRUE;
        meshShaderFeatures.meshShader = VK_TRUE;
        meshShaderFeatures.pNext = &extDynState3Features;

        // Build active extension list — skip swapchain in headless mode
        std::vector<const char*> activeDeviceExtensions;
        for (const auto* ext : deviceExtensions)
        {
            if (!window && strcmp(ext, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
                continue;
            activeDeviceExtensions.push_back(ext);
        }

        // Add Streamline SDK required device extensions (for DLSS)
        auto slDeviceExtensions = render::upscaling::UpscaleManager::getRequiredDeviceExtensions();
        activeDeviceExtensions.insert(activeDeviceExtensions.end(),
                                      slDeviceExtensions.begin(), slDeviceExtensions.end());

        // The extensions this device offers, read once for the optional extensions below.
        const auto offered = physicalDevice.enumerateDeviceExtensionProperties();
        const auto deviceOffers = [&offered](const char* name)
        {
            for (const auto& ext : offered)
            {
                if (strcmp(ext.extensionName.data(), name) == 0)
                    return true;
            }
            return false;
        };
        const auto enableOnce = [&activeDeviceExtensions](const char* name)
        {
            for (const char* active : activeDeviceExtensions)
            {
                if (strcmp(active, name) == 0)
                    return;
            }
            activeDeviceExtensions.push_back(name);
        };

        // Optionally enable VK_EXT_memory_budget for the real-VRAM-budget readout in
        // the memory diagnostics window. Not required — skip silently if unsupported.
        if (deviceOffers(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME))
        {
            enableOnce(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
            memoryBudgetSupported = true;
        }

        // VK-1831: Streamline 2.14 enables VK_NV_low_latency2 (required on NVIDIA Turing+, optional elsewhere when
        // offered) inside its vkCreateDevice proxy; that extension depends on VK_KHR_present_id or VK_KHR_present_id2
        // (vk.xml), which neither Streamline nor the engine enabled -> VUID-vkCreateDevice-ppEnabledExtensionNames-01387.
        // present_id needs VK_KHR_swapchain (windowed only); present_id2 would need VK_KHR_get_surface_capabilities2.
        // The extension alone satisfies the dependency (LL2 has no features, and nothing chains VkPresentIdKHR).
        if (window && render::upscaling::UpscaleManager::isStreamlineAvailable() &&
            deviceOffers(VK_NV_LOW_LATENCY_2_EXTENSION_NAME))
        {
            if (deviceOffers(VK_KHR_PRESENT_ID_EXTENSION_NAME))
            {
                enableOnce(VK_KHR_PRESENT_ID_EXTENSION_NAME);
            }
            else
            {
                vfLogWarning("Device offers VK_NV_low_latency2 but not VK_KHR_present_id, which it depends on; "
                             "Streamline may enable the former without it (VK-1831)");
            }
        }

        vk::DeviceCreateInfo createInfo{};
        createInfo.pNext = &meshShaderFeatures;
        createInfo.queueCreateInfoCount = static_cast<uint32_t>(queueCreateInfos.size());
        createInfo.pQueueCreateInfos = queueCreateInfos.data();
        createInfo.pEnabledFeatures = &deviceFeatures;
        createInfo.enabledExtensionCount = static_cast<uint32_t>(activeDeviceExtensions.size());
        createInfo.ppEnabledExtensionNames = activeDeviceExtensions.data();

        try
        {
            logicalDevice = physicalDevice.createDeviceUnique(createInfo);
            // Initialize dispatcher with device for device-level functions
            VULKAN_HPP_DEFAULT_DISPATCHER.init(*logicalDevice);
            graphicsAndComputeQueue = logicalDevice.get().getQueue(queueFamilyIndices.graphicsAndComputeFamily.value(),
                                                                   0);
            if (queueFamilyIndices.presentFamily.has_value())
            {
                presentQueue = logicalDevice.get().getQueue(queueFamilyIndices.presentFamily.value(), 0);
            }

            // Get transfer queue (dedicated if available, otherwise use graphics queue)
            if (queueFamilyIndices.hasDedicatedTransferQueue())
            {
                transferQueue = logicalDevice.get().getQueue(queueFamilyIndices.transferFamily.value(), 0);
            }
            else
            {
                transferQueue = graphicsAndComputeQueue;
            }

            // Get async compute queue
            if (queueFamilyIndices.hasAsyncComputeQueue())
            {
                if (queueFamilyIndices.asyncComputeUsesSecondQueue)
                {
                    // Second queue from the same graphics+compute family
                    asyncComputeQueue = logicalDevice.get().getQueue(
                        queueFamilyIndices.graphicsAndComputeFamily.value(), 1);
                }
                else
                {
                    // Dedicated compute-only family
                    asyncComputeQueue = logicalDevice.get().getQueue(
                        queueFamilyIndices.asyncComputeFamily.value(), 0);
                }
            }

            const auto familyName = [](const std::optional<uint32_t>& family)
            {
                return family ? std::to_string(*family) : std::string("none");
            };
            vfLogInfo("Queue families: graphics {}, transfer {}, async compute {}{}, present {}",
                      familyName(queueFamilyIndices.graphicsAndComputeFamily),
                      familyName(queueFamilyIndices.transferFamily),
                      familyName(queueFamilyIndices.asyncComputeFamily),
                      queueFamilyIndices.asyncComputeUsesSecondQueue ? " (second queue)" : "",
                      familyName(queueFamilyIndices.presentFamily));
        }
        catch (const vk::SystemError& err)
        {
            vfLogError("Failed to create logical device: {}", err.what());
            throw;
        }
    }

    void Device::createStagingCommandPool()
    {
        vk::CommandPoolCreateInfo poolInfo{};
        poolInfo.flags = vk::CommandPoolCreateFlagBits::eTransient;
        poolInfo.queueFamilyIndex = queueFamilyIndices.graphicsAndComputeFamily.value();

        try
        {
            stagingCommandPool = logicalDevice->createCommandPoolUnique(poolInfo);
        }
        catch (const vk::SystemError& err)
        {
            vfLogError("Failed to create staging command pool: {}", err.what());
            throw;
        }
    }

    void Device::createPipelineCache()
    {
        namespace fs = std::filesystem;

        fs::path cacheDir = fs::current_path() / "cache";
        std::error_code ec;
        fs::create_directories(cacheDir, ec);
        if (ec)
        {
            vfLogWarning("Failed to create pipeline cache directory '{}': {}", cacheDir.string(), ec.message());
        }
        pipelineCachePath = cacheDir / "pipeline_cache.bin";

        loadPipelineCacheFromDisk();

        if (!pipelineCache)
        {
            vk::PipelineCacheCreateInfo cacheInfo{};
            try
            {
                pipelineCache = logicalDevice->createPipelineCacheUnique(cacheInfo);
                vfLogDebug("Pipeline cache created (empty)");
            }
            catch (const vk::SystemError& err)
            {
                vfLogWarning("Failed to create pipeline cache: {}", err.what());
            }
        }
    }

    void Device::loadPipelineCacheFromDisk()
    {
        if (!std::filesystem::exists(pipelineCachePath))
        {
            return;
        }

        std::ifstream file(pipelineCachePath, std::ios::binary | std::ios::ate);
        if (!file.is_open())
        {
            return;
        }

        auto fileSize = file.tellg();
        if (fileSize <= 0)
        {
            return;
        }

        std::vector<uint8_t> cacheData(static_cast<size_t>(fileSize));
        file.seekg(0);
        file.read(reinterpret_cast<char*>(cacheData.data()), fileSize);
        file.close();

        // Validate pipeline cache header before passing to driver.
        // Stale caches (wrong driver version, Debug/Release mismatch) can crash
        // instead of being gracefully rejected on some drivers.
        constexpr size_t kHeaderSize = 32; // VkPipelineCacheHeaderVersionOne
        if (cacheData.size() < kHeaderSize)
        {
            vfLogWarning("Pipeline cache file too small ({} bytes), deleting", cacheData.size());
            std::filesystem::remove(pipelineCachePath);
            return;
        }

        uint32_t headerVendorID = 0;
        uint32_t headerDeviceID = 0;
        std::memcpy(&headerVendorID, cacheData.data() + 8, sizeof(uint32_t));
        std::memcpy(&headerDeviceID, cacheData.data() + 12, sizeof(uint32_t));

        auto props = physicalDevice.getProperties();
        if (headerVendorID != props.vendorID || headerDeviceID != props.deviceID ||
            std::memcmp(cacheData.data() + 16, props.pipelineCacheUUID.data(), VK_UUID_SIZE) != 0)
        {
            vfLogWarning("Pipeline cache is stale (vendor/device/UUID mismatch), deleting");
            std::filesystem::remove(pipelineCachePath);
            return;
        }

        vk::PipelineCacheCreateInfo cacheInfo{};
        cacheInfo.initialDataSize = cacheData.size();
        cacheInfo.pInitialData = cacheData.data();

        try
        {
            pipelineCache = logicalDevice->createPipelineCacheUnique(cacheInfo);
            vfLogDebug("Pipeline cache loaded from disk ({} bytes)", cacheData.size());
        }
        catch (const vk::SystemError& err)
        {
            vfLogWarning("Failed to load pipeline cache from disk: {}", err.what());
        }
    }

    void Device::savePipelineCacheToDisk() const
    {
        if (!pipelineCache || pipelineCachePath.empty())
        {
            return;
        }

        try
        {
            auto cacheData = logicalDevice->getPipelineCacheData(pipelineCache.get());

            std::ofstream file(pipelineCachePath, std::ios::binary);
            if (file.is_open())
            {
                file.write(reinterpret_cast<const char*>(cacheData.data()),
                           static_cast<std::streamsize>(cacheData.size()));
                vfLogDebug("Pipeline cache saved to disk ({} bytes)", cacheData.size());
            }
        }
        catch (const vk::SystemError& err)
        {
            vfLogWarning("Failed to save pipeline cache: {}", err.what());
        }
    }

    bool Device::checkValidationLayerSupport() const
    {
        std::vector<std::string> available;
        if (uint32_t layerCount = 0; vk::enumerateInstanceLayerProperties(&layerCount, nullptr) == vk::Result::eSuccess)
        {
            std::vector<vk::LayerProperties> availableLayers(layerCount);
            if (vk::enumerateInstanceLayerProperties(&layerCount, availableLayers.data()) != vk::Result::eSuccess)
            {
                vfLogError("Failed to retrieve Vulkan instance layers.");
                return false;
            }
            for (const vk::LayerProperties& layer : availableLayers)
            {
                available.emplace_back(layer.layerName.data());
            }
        }
        else
        {
            vfLogError("Failed to count Vulkan instance layers.");
            return false;
        }

        if (const std::optional<std::string_view> missing =
                validationsettings::firstMissingLayer(validationLayers, available))
        {
            vfLogError("Validation layer {} is not installed, so Vulkan validation is off. It comes with the Vulkan SDK.",
                       *missing);
            return false;
        }
        return true;
    }

    bool Device::isDeviceSuitable(const vk::PhysicalDevice& device) const
    {
        const QueueFamilyIndices indices = Utilities::findQueueFamiliesFromDevice(device, surface);
        const bool extensionsSupported = checkDeviceExtensionSupport(device);
        const vk::PhysicalDeviceFeatures supportedFeatures = device.getFeatures();
        const vk::PhysicalDeviceProperties deviceProperties = device.getProperties();

        if (!supportedFeatures.textureCompressionBC)
        {
            vfLogWarning("Device {} does not support BC texture compression",
                         static_cast<const char*>(deviceProperties.deviceName));
        }

        bool queueComplete = window ? indices.isComplete() : indices.isCompleteHeadless();

        // In headless mode, accept any GPU type (integrated, software) for CI/VM compatibility
        bool gpuTypeOk = window
            ? deviceProperties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu
            : (deviceProperties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu ||
               deviceProperties.deviceType == vk::PhysicalDeviceType::eIntegratedGpu ||
               deviceProperties.deviceType == vk::PhysicalDeviceType::eVirtualGpu ||
               deviceProperties.deviceType == vk::PhysicalDeviceType::eCpu);

        return queueComplete &&
            extensionsSupported &&
            supportedFeatures.samplerAnisotropy &&
            gpuTypeOk;
    }

    bool Device::checkDeviceExtensionSupport(const vk::PhysicalDevice& device) const
    {
        std::unordered_set<std::string> requiredExtensions(deviceExtensions.begin(), deviceExtensions.end());

        // Skip swapchain requirement in headless mode
        if (!window)
        {
            requiredExtensions.erase(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        }

        std::vector<vk::ExtensionProperties> availableExtensions = device.enumerateDeviceExtensionProperties();

        for (const vk::ExtensionProperties& extension : availableExtensions)
        {
            requiredExtensions.erase(extension.extensionName);

            if (requiredExtensions.empty())
            {
                return true;
            }
        }

        if (!requiredExtensions.empty())
        {
            if (debug)
            {
                std::string deviceName = static_cast<const char*>(device.getProperties().deviceName);
                for (const auto& ext : requiredExtensions)
                {
                    vfLogDebug("Skipping device '{}': missing extension {}", deviceName, ext);
                }
            }
            return false;
        }

        return true;
    }

    void Device::queryMeshShaderCapabilities()
    {
        bool meshShaderExtensionFound = false;
        for (const auto& ext : physicalDevice.enumerateDeviceExtensionProperties())
        {
            if (strcmp(ext.extensionName.data(), VK_EXT_MESH_SHADER_EXTENSION_NAME) == 0)
            {
                meshShaderExtensionFound = true;
                break;
            }
        }

        if (!meshShaderExtensionFound)
        {
            vfLogWarning("VK_EXT_mesh_shader not available - mesh shader capabilities will be zero");
            return;
        }

        vk::PhysicalDeviceMeshShaderPropertiesEXT meshProps{};
        vk::PhysicalDeviceProperties2 props2{};
        props2.pNext = &meshProps;
        physicalDevice.getProperties2(&props2);

        vk::PhysicalDeviceMeshShaderFeaturesEXT meshFeatures{};
        vk::PhysicalDeviceFeatures2 features2{};
        features2.pNext = &meshFeatures;
        physicalDevice.getFeatures2(&features2);

        meshShaderCapabilities.meshShaderSupported = meshFeatures.meshShader;
        meshShaderCapabilities.taskShaderSupported = meshFeatures.taskShader;
        meshShaderCapabilities.meshShaderQueriesSupported = meshFeatures.meshShaderQueries;

        meshShaderCapabilities.maxMeshOutputVertices = meshProps.maxMeshOutputVertices;
        meshShaderCapabilities.maxMeshOutputPrimitives = meshProps.maxMeshOutputPrimitives;
        meshShaderCapabilities.maxMeshWorkGroupInvocations = meshProps.maxMeshWorkGroupInvocations;
        meshShaderCapabilities.maxMeshWorkGroupSize = {
            meshProps.maxMeshWorkGroupSize[0],
            meshProps.maxMeshWorkGroupSize[1],
            meshProps.maxMeshWorkGroupSize[2]
        };
        meshShaderCapabilities.maxMeshOutputMemorySize = meshProps.maxMeshOutputMemorySize;
        meshShaderCapabilities.maxMeshPayloadAndOutputMemorySize = meshProps.maxMeshPayloadAndOutputMemorySize;

        meshShaderCapabilities.maxTaskWorkGroupInvocations = meshProps.maxTaskWorkGroupInvocations;
        meshShaderCapabilities.maxTaskWorkGroupSize = {
            meshProps.maxTaskWorkGroupSize[0],
            meshProps.maxTaskWorkGroupSize[1],
            meshProps.maxTaskWorkGroupSize[2]
        };
        meshShaderCapabilities.maxTaskPayloadSize = meshProps.maxTaskPayloadSize;

        meshShaderCapabilities.maxPreferredMeshWorkGroupInvocations = meshProps.maxPreferredMeshWorkGroupInvocations;
        meshShaderCapabilities.maxPreferredTaskWorkGroupInvocations = meshProps.maxPreferredTaskWorkGroupInvocations;
    }

    void Device::queryRayQueryCapabilities()
    {
        // Check ray query extension
        bool rayQueryFound = false;
        bool accelStructFound = false;
        for (const auto& ext : physicalDevice.enumerateDeviceExtensionProperties())
        {
            if (strcmp(ext.extensionName.data(), VK_KHR_RAY_QUERY_EXTENSION_NAME) == 0)
                rayQueryFound = true;
            if (strcmp(ext.extensionName.data(), VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) == 0)
                accelStructFound = true;
        }

        if (!rayQueryFound || !accelStructFound)
        {
            vfLogWarning("VK_KHR_ray_query or VK_KHR_acceleration_structure not available");
            return;
        }

        // Query features
        vk::PhysicalDeviceRayQueryFeaturesKHR rqFeatures{};
        vk::PhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{};
        asFeatures.pNext = &rqFeatures;
        vk::PhysicalDeviceFeatures2 features2{};
        features2.pNext = &asFeatures;
        physicalDevice.getFeatures2(&features2);

        rayQueryCapabilities.rayQuerySupported = rqFeatures.rayQuery;
        rayQueryCapabilities.accelerationStructureSupported = asFeatures.accelerationStructure;

        // Query properties
        vk::PhysicalDeviceAccelerationStructurePropertiesKHR asProps{};
        vk::PhysicalDeviceProperties2 props2{};
        props2.pNext = &asProps;
        physicalDevice.getProperties2(&props2);

        rayQueryCapabilities.maxGeometryCount = asProps.maxGeometryCount;
        rayQueryCapabilities.maxInstanceCount = asProps.maxInstanceCount;
        rayQueryCapabilities.maxPrimitiveCount = asProps.maxPrimitiveCount;

        if (debug)
        {
            vfLogDebug("Ray Query supported: {}, Acceleration Structure supported: {}",
                      rayQueryCapabilities.rayQuerySupported,
                      rayQueryCapabilities.accelerationStructureSupported);
            vfLogDebug("AS limits: maxGeometry={}, maxInstance={}, maxPrimitive={}",
                      rayQueryCapabilities.maxGeometryCount,
                      rayQueryCapabilities.maxInstanceCount,
                      rayQueryCapabilities.maxPrimitiveCount);
        }
    }

    DeviceMemoryInfo Device::getDeviceMemoryInfo() const
    {
        DeviceMemoryInfo info{};

        vk::PhysicalDeviceMemoryProperties memProps = physicalDevice.getMemoryProperties();

        // Find the largest device-local and host-visible heaps
        for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i)
        {
            const auto& heap = memProps.memoryHeaps[i];

            if (heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal)
            {
                if (heap.size > info.deviceLocalHeapSize)
                {
                    info.deviceLocalHeapSize = heap.size;
                }
            }
        }

        // Check memory types to find host-visible memory and detect unified memory
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
        {
            const auto& memType = memProps.memoryTypes[i];
            const auto& heap = memProps.memoryHeaps[memType.heapIndex];

            // Host-visible memory
            if (memType.propertyFlags & vk::MemoryPropertyFlagBits::eHostVisible)
            {
                if (heap.size > info.hostVisibleHeapSize)
                {
                    info.hostVisibleHeapSize = heap.size;
                }

                // Unified memory: device-local AND host-visible in same type
                if (memType.propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)
                {
                    info.hasUnifiedMemory = true;
                }
            }
        }

        return info;
    }
}
