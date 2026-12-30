#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include <vulkan/vulkan.hpp>

namespace core
{
    struct QueueFamilyIndices
    {
        std::optional<uint32_t> presentFamily;
        std::optional<uint32_t> graphicsAndComputeFamily;
        std::optional<uint32_t> transferFamily;
        std::optional<uint32_t> asyncComputeFamily;

        // When asyncComputeFamily == graphicsAndComputeFamily, we use a second queue from the same family
        bool asyncComputeUsesSecondQueue = false;

        bool isComplete() const
        {
            return presentFamily.has_value() && graphicsAndComputeFamily.has_value();
        }

        // Headless mode: only requires compute, no present queue needed
        bool isCompleteHeadless() const
        {
            return graphicsAndComputeFamily.has_value();
        }

        bool hasTransferQueue() const
        {
            return transferFamily.has_value();
        }

        bool hasDedicatedTransferQueue() const
        {
            return transferFamily.has_value() &&
                   graphicsAndComputeFamily.has_value() &&
                   transferFamily.value() != graphicsAndComputeFamily.value();
        }

        bool hasAsyncComputeQueue() const
        {
            return asyncComputeFamily.has_value();
        }

        bool hasDedicatedComputeFamily() const
        {
            return asyncComputeFamily.has_value() &&
                   graphicsAndComputeFamily.has_value() &&
                   asyncComputeFamily.value() != graphicsAndComputeFamily.value();
        }
    };

    struct QueueFamilyTraits
    {
        vk::QueueFlags flags;
        uint32_t queueCount = 0;
        bool presents = false;
    };

    // VK-1922: every VkQueue has exactly one mutex. Graphics, async compute and present submit under the graphics mutex,
    // transfers under their own, so the transfer queue is never a queue of the others.
    [[nodiscard]] inline QueueFamilyIndices selectQueueFamilies(std::span<const QueueFamilyTraits> families,
                                                                bool forceComputeFamily)
    {
        using enum vk::QueueFlagBits;
        QueueFamilyIndices indices;
        const uint32_t count = static_cast<uint32_t>(families.size());
        const auto has = [&](uint32_t i, vk::QueueFlagBits bit) { return static_cast<bool>(families[i].flags & bit); };

        std::optional<uint32_t> computeOnly;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (has(i, eGraphics) && has(i, eCompute)) indices.graphicsAndComputeFamily = i;
            if (has(i, eTransfer) && !has(i, eGraphics) && !has(i, eCompute) && !indices.transferFamily)
                indices.transferFamily = i;
            if (has(i, eCompute) && !has(i, eGraphics) && !computeOnly) computeOnly = i;
        }

        if (indices.graphicsAndComputeFamily)
        {
            const uint32_t graphics = *indices.graphicsAndComputeFamily;
            // Preferred: inside one family no resource has to be shared and a barrier may name every stage.
            const bool secondQueue = families[graphics].queueCount >= 2;
            if (secondQueue && !(forceComputeFamily && computeOnly))
            {
                indices.asyncComputeFamily = graphics;
                indices.asyncComputeUsesSecondQueue = true;
            }
            else
            {
                indices.asyncComputeFamily = computeOnly;
            }
            if (!indices.transferFamily) indices.transferFamily = graphics;
        }

        // The last family that presents, except one that transfers or async work already use: the first would need two
        // mutexes, the second would make async work wait behind each present.
        for (uint32_t i = 0; i < count; ++i)
        {
            if (!families[i].presents) continue;
            const bool taken = (indices.hasDedicatedTransferQueue() && i == *indices.transferFamily)
                || (indices.hasDedicatedComputeFamily() && i == *indices.asyncComputeFamily);
            if (!taken) indices.presentFamily = i;
        }
        for (uint32_t i = 0; i < count && !indices.presentFamily; ++i)
        {
            if (families[i].presents) indices.presentFamily = i;
        }
        // Only the transfer family presents: transfers go to the graphics queue instead.
        if (indices.hasDedicatedTransferQueue() && indices.presentFamily == indices.transferFamily)
            indices.transferFamily = indices.graphicsAndComputeFamily;
        return indices;
    }

    // The families that use a resource. It is concurrent only when there are two or more.
    struct QueueSharing
    {
        std::array<uint32_t, 3> families{};
        uint32_t count = 0;

        void add(uint32_t family)
        {
            const auto end = families.begin() + count;
            if (std::find(families.begin(), end, family) == end) families[count++] = family;
        }

        // The create info points into this object, so it must outlive the create call.
        template <typename CreateInfo>
        void applyTo(CreateInfo& info) const
        {
            if (count < 2)
            {
                info.sharingMode = vk::SharingMode::eExclusive;
                return;
            }
            info.sharingMode = vk::SharingMode::eConcurrent;
            info.queueFamilyIndexCount = count;
            info.pQueueFamilyIndices = families.data();
        }
    };

    // Any buffer may be filled on the transfer queue and used by graphics or async compute work.
    [[nodiscard]] inline QueueSharing bufferSharing(const QueueFamilyIndices& indices)
    {
        QueueSharing sharing;
        for (const auto& family : {indices.graphicsAndComputeFamily, indices.transferFamily, indices.asyncComputeFamily})
        {
            if (family) sharing.add(*family);
        }
        return sharing;
    }

    // For the images that async compute work reads or writes. The other images stay exclusive, which keeps their
    // compression.
    [[nodiscard]] inline QueueSharing asyncImageSharing(const QueueFamilyIndices& indices)
    {
        QueueSharing sharing;
        for (const auto& family : {indices.graphicsAndComputeFamily, indices.asyncComputeFamily})
        {
            if (family) sharing.add(*family);
        }
        return sharing;
    }

    // The stages of a barrier in work that either queue may record. A compute-only queue rejects graphics stages
    // (VUID-vkCmdPipelineBarrier-dstStageMask-06462), and eAllCommands means "all this queue has" on both. The
    // timeline semaphores between the two queues cover the stages of the other one.
    [[nodiscard]] inline vk::PipelineStageFlags sharedStages(const QueueFamilyIndices& families,
                                                             vk::PipelineStageFlags stages)
    {
        return families.hasDedicatedComputeFamily()
            ? vk::PipelineStageFlags{vk::PipelineStageFlagBits::eAllCommands} : stages;
    }

    [[nodiscard]] inline vk::PipelineStageFlags2 sharedStages(const QueueFamilyIndices& families,
                                                              vk::PipelineStageFlags2 stages)
    {
        return families.hasDedicatedComputeFamily()
            ? vk::PipelineStageFlags2{vk::PipelineStageFlagBits2::eAllCommands} : stages;
    }
}
