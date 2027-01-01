#pragma once

#include <vector>
#include <array>
#include <mutex>
#include <filesystem>
#include <memory>

#include "Utilities.hpp"
#include "ValidationMessages.hpp"
#include "stats/FrameDrawStats.hpp"

namespace render::upscaling { class UpscaleManager; }

namespace window
{
    class Window;
}

namespace memory
{
    class FreeListHeapAllocator;
}

namespace core
{
    class VulkanMemoryManager;

    // GPU memory information for resource allocation decisions
    struct DeviceMemoryInfo
    {
        vk::DeviceSize deviceLocalHeapSize = 0; // Total device-local VRAM
        vk::DeviceSize hostVisibleHeapSize = 0; // Host-visible memory
        bool hasUnifiedMemory = false; // APU/integrated GPU
    };

    struct MeshShaderCapabilities
    {
        // Feature support flags
        bool meshShaderSupported = false;
        bool taskShaderSupported = false;
        bool meshShaderQueriesSupported = false;

        uint32_t maxMeshOutputVertices = 0;
        uint32_t maxMeshOutputPrimitives = 0;
        uint32_t maxMeshWorkGroupInvocations = 0;
        std::array<uint32_t, 3> maxMeshWorkGroupSize = {0, 0, 0};
        uint32_t maxMeshOutputMemorySize = 0;
        uint32_t maxMeshPayloadAndOutputMemorySize = 0;

        uint32_t maxTaskWorkGroupInvocations = 0;
        std::array<uint32_t, 3> maxTaskWorkGroupSize = {0, 0, 0};
        uint32_t maxTaskPayloadSize = 0;

        uint32_t maxPreferredMeshWorkGroupInvocations = 0;
        uint32_t maxPreferredTaskWorkGroupInvocations = 0;
    };

    struct RayQueryCapabilities
    {
        bool rayQuerySupported = false;
        bool accelerationStructureSupported = false;
        uint64_t maxGeometryCount = 0;
        uint64_t maxInstanceCount = 0;
        uint64_t maxPrimitiveCount = 0;
    };

    // VK-1819: what the validation layer reported this session.
    struct ValidationReport
    {
        bool compiledIn = false; // VF_ENABLE_VALIDATION: Debug and Development
        bool active = false;     // the debug messenger exists
        validationmessages::Snapshot messages;
    };

    class Device
    {
    private:
        const window::Window* window;

        // The debug callback's user data. Declared before the instance, so it outlives the messenger (VK-1819).
        validationmessages::MessageLog validationMessages;

        vk::UniqueInstance instance{nullptr};
        vk::PhysicalDevice physicalDevice{nullptr};
        vk::UniqueDevice logicalDevice{nullptr};

        vk::DebugUtilsMessengerEXT debugMessenger{nullptr};
        vk::detail::DispatchLoaderDynamic dldi;
        PFN_vkGetInstanceProcAddr vulkanProcAddr = nullptr;

        vk::SurfaceKHR surface{nullptr};
        vk::Queue presentQueue{nullptr};
        vk::Queue graphicsAndComputeQueue{nullptr};
        vk::Queue transferQueue{nullptr};
        vk::Queue asyncComputeQueue{nullptr};

        QueueFamilyIndices queueFamilyIndices{};
        QueueSharing bufferQueueSharing{};
        QueueSharing asyncImageQueueSharing{};

        MeshShaderCapabilities meshShaderCapabilities{};
        RayQueryCapabilities rayQueryCapabilities{};

        // Shared staging command pool for one-time transfer operations
        vk::UniqueCommandPool stagingCommandPool;

        // Pipeline cache for faster pipeline creation on subsequent launches
        vk::UniquePipelineCache pipelineCache;
        std::filesystem::path pipelineCachePath;

        std::unique_ptr<VulkanMemoryManager> memoryManager;
        std::unique_ptr<render::upscaling::UpscaleManager> upscaleManager;

        mutable std::mutex graphicsQueueMutex;
        mutable std::mutex transferQueueMutex;

        const std::array<const char*, 1> validationLayers = {"VK_LAYER_KHRONOS_validation"};
        const std::array<const char*, 7> deviceExtensions = {
            VK_KHR_SWAPCHAIN_EXTENSION_NAME,
            VK_EXT_MESH_SHADER_EXTENSION_NAME,
            VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
            VK_KHR_RAY_QUERY_EXTENSION_NAME,
            VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
            VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
            // Dynamic MSAA sample count: lets one pipeline render into both the MSAA
            // main viewport and single-sample RenderTexture/preview passes.
            VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME
        };

        // Optional (not in the required list above): enabled only when the physical
        // device advertises it. Gates the real-VRAM-budget query.
        bool memoryBudgetSupported = false;

        // VK-1827: true when the validation layer is on and its handle wrapping (unique_handles) could not be
        // turned off. NVIDIA Reflex then must not run: it reaches the driver below the layer and crashes on the
        // wrapped handles.
        bool validationHandleWrapping = false;
        // VK-1940: the validation layer is installed and part of the instance.
        bool validationLayerEnabled = false;

        // Private functions for setup and initialization
        void createInstance();
        std::vector<const char*> getRequiredExtensions() const;
        void createDebugMessenger();
        void pickPhysicalDevice();
        void createLogicalDevice();
        void createStagingCommandPool();
        void createPipelineCache();
        void loadPipelineCacheFromDisk();
        void queryMeshShaderCapabilities();
        void queryRayQueryCapabilities();
        bool checkValidationLayerSupport() const;

        bool isDeviceSuitable(const vk::PhysicalDevice& device) const;
        bool checkDeviceExtensionSupport(const vk::PhysicalDevice& device) const;

    public:
        explicit Device(const window::Window* window);
        ~Device();

        void init(bool enablePipelineCache = false);
        void cleanUp();

        // VK-1827: whether the validation layer still wraps Vulkan handles (UpscaleManager then disables Reflex).
        bool validationWrapsHandles() const { return validationHandleWrapping; }

        // VK-1819. Both are defined in Device.cpp on purpose: Utilities.hpp's `debug` is true only in translation units
        // of the Graphics project, so an inline body would answer "not compiled in" to Core and Tests.
        ValidationReport validationReport() const;
        // Whether the messages the engine drops are logged too. Returns the previous value.
        bool setLogSuppressedValidation(bool enabled);

        const vk::SurfaceKHR& getSurface() const { return surface; }
        const vk::Instance& getInstance() const { return instance.get(); }
        const vk::PhysicalDevice& getPhysicalDevice() const { return physicalDevice; }
        const vk::Device& getLogicalDevice() const { return logicalDevice.get(); }
        const QueueFamilyIndices& getQueueFamilyIndices() const { return queueFamilyIndices; }
        // VK-1922: BufferUtilities applies the first one to every buffer. An image that async compute work reads or
        // writes needs the second one.
        const QueueSharing& getBufferSharing() const { return bufferQueueSharing; }
        const QueueSharing& getAsyncImageSharing() const { return asyncImageQueueSharing; }
        const vk::Queue& getPresentQueue() const { return presentQueue; }
        const vk::Queue& getGraphicsQueue() const { return graphicsAndComputeQueue; }
        const vk::Queue& getTransferQueue() const { return transferQueue; }
        bool hasDedicatedTransferQueue() const { return queueFamilyIndices.hasDedicatedTransferQueue(); }

        const vk::Queue& getAsyncComputeQueue() const { return asyncComputeQueue; }
        bool hasAsyncComputeQueue() const { return queueFamilyIndices.hasAsyncComputeQueue(); }

        // Lock before submitting to the graphics queue from any thread
        std::mutex& getGraphicsQueueMutex() const { return graphicsQueueMutex; }

        // Thread-safe graphics queue submit (locks internally)
        void submitGraphics(const vk::SubmitInfo& submitInfo, vk::Fence fence = nullptr) const
        {
            std::lock_guard lock(graphicsQueueMutex);
            graphicsAndComputeQueue.submit(submitInfo, fence);
        }

        // Several batches in one submit; the fence covers all of them.
        void submitGraphics(vk::ArrayProxy<const vk::SubmitInfo> submits, vk::Fence fence) const
        {
            std::lock_guard lock(graphicsQueueMutex);
            graphicsAndComputeQueue.submit(submits, fence);
        }

        void waitGraphicsIdle() const
        {
            std::lock_guard lock(graphicsQueueMutex);
            graphicsAndComputeQueue.waitIdle();
        }

        // Afterwards no submitted graphics or async compute work is left. Uploads: TransferManager::waitAll().
        void waitRenderQueuesIdle() const
        {
            std::lock_guard lock(graphicsQueueMutex); // async compute submits take it too
            graphicsAndComputeQueue.waitIdle();
            if (hasAsyncComputeQueue()) asyncComputeQueue.waitIdle();
        }

        void submitTransfer(const vk::SubmitInfo& submitInfo, vk::Fence fence = nullptr) const
        {
            auto& mtx = queueFamilyIndices.hasDedicatedTransferQueue() ? transferQueueMutex : graphicsQueueMutex;
            std::lock_guard lock(mtx);
            transferQueue.submit(submitInfo, fence);
        }

        void waitTransferIdle() const
        {
            auto& mtx = queueFamilyIndices.hasDedicatedTransferQueue() ? transferQueueMutex : graphicsQueueMutex;
            std::lock_guard lock(mtx);
            transferQueue.waitIdle();
        }

        const vk::CommandPool& getStagingCommandPool() const { return stagingCommandPool.get(); }

        vk::PipelineCache getPipelineCache() const { return pipelineCache.get(); }
        void savePipelineCacheToDisk() const;

        DeviceMemoryInfo getDeviceMemoryInfo() const;
        VulkanMemoryManager& getMemoryManager() { return *memoryManager; }
        const VulkanMemoryManager& getMemoryManager() const { return *memoryManager; }

        // True when VK_EXT_memory_budget was enabled, so vkGetPhysicalDeviceMemoryProperties2
        // returns a real driver budget/usage. Optional extension — false on hardware
        // that doesn't advertise it.
        bool isMemoryBudgetSupported() const { return memoryBudgetSupported; }

        bool isMeshShaderSupported() const { return meshShaderCapabilities.meshShaderSupported; }
        bool isTaskShaderSupported() const { return meshShaderCapabilities.taskShaderSupported; }
        const MeshShaderCapabilities& getMeshShaderCapabilities() const { return meshShaderCapabilities; }

        bool isRayQuerySupported() const { return rayQueryCapabilities.rayQuerySupported; }
        bool isAccelerationStructureSupported() const { return rayQueryCapabilities.accelerationStructureSupported; }
        const RayQueryCapabilities& getRayQueryCapabilities() const { return rayQueryCapabilities; }

        render::upscaling::UpscaleManager* getUpscaleManager() { return upscaleManager.get(); }
        const render::upscaling::UpscaleManager* getUpscaleManager() const { return upscaleManager.get(); }
    };
}
