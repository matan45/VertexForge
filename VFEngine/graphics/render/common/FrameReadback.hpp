#pragma once

#include "ReadbackSlots.hpp"
#include "../../core/VulkanMemoryManager.hpp"

#include <vulkan/vulkan.hpp>

#include <array>
#include <cstdint>
#include <optional>

namespace core
{
    class Device;
}

namespace render::common
{
    // VK-1928: copies of a GPU buffer that the CPU reads without a wait, one per frame in flight. For the order of the
    // calls in a frame see ReadbackSlots.
    class FrameReadback
    {
    public:
        explicit FrameReadback(core::Device& device);
        ~FrameReadback();

        FrameReadback(const FrameReadback&) = delete;
        FrameReadback& operator=(const FrameReadback&) = delete;

        // properties must be host visible and host coherent. Drops the copies made before.
        void create(vk::DeviceSize size, vk::MemoryPropertyFlags properties);
        // The device must be idle.
        void destroy();

        // Records the copy of the first bytes of source, outside a render pass. The caller has made the writes to source
        // visible to the transfer. Later transfers wait for the copy. Returns the slot that takes the copy.
        uint32_t recordCopy(vk::CommandBuffer cmd, vk::Buffer source, vk::DeviceSize bytes);

        // The slot with a finished copy that was not taken yet. Its data stays valid until the next recordCopy().
        std::optional<uint32_t> takeFinished() { return slots.takeFinished(); }
        [[nodiscard]] const void* data(uint32_t slot) const { return copies[slot].allocation.mappedPtr; }
        // For results that no longer count, although their copies may still run.
        void dropCopies() { slots.dropRecorded(); }

    private:
        struct Copy
        {
            vk::Buffer buffer;
            core::VulkanAllocation allocation;
        };

        core::Device& device;
        std::array<Copy, core::MAX_FRAMES_IN_FLIGHT> copies{};
        ReadbackSlots slots;
    };
}
