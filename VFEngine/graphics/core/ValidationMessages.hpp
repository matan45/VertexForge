#pragma once

// VK-1819: the validation messages the engine drops, and how many of each. Device.cpp's debugCallback asks
// MessageLog::record about every message, and record() counts with the index of the rule that matched, so a message
// cannot be dropped without being counted. The rules hide known Streamline artifacts, but several of these VUIDs can
// also come from an engine mistake: MCP validation_get shows the counts and the first text of each. Pure and
// Vulkan-free so Tests includes it.

#include "StreamlineValidationFilter.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace core::validationmessages
{
    enum class RuleKind : uint8_t
    {
        Vuid,           // the message id equals the pattern
        DlssGSemaphore, // the message id equals the pattern and a DLSS-G semaphore is among the objects (VK-1843)
        MessageText     // the text contains the pattern
    };

    constexpr std::string_view ruleKindName(RuleKind kind)
    {
        switch (kind)
        {
        case RuleKind::Vuid:           return "vuid";
        case RuleKind::DlssGSemaphore: return "dlssGSemaphore";
        case RuleKind::MessageText:    return "messageText";
        }
        return "";
    }

    struct Rule
    {
        RuleKind kind;
        std::string_view pattern;
        std::string_view reason;
    };

    // In match order; the first match counts.
    inline constexpr auto rules = std::to_array<Rule>({
        // DLSS-G's nv.sl.dlss_g.tex2d.fake-swapchain-buffer images.
        {RuleKind::Vuid, "VUID-VkImageViewCreateInfo-usage-02275",
         "DLSS-G's fake swapchain buffer: an SRGB view with storage usage"},
        {RuleKind::Vuid, "VUID-VkImageViewCreateInfo-image-01762",
         "DLSS-G's fake swapchain buffer: a UNORM image with an SRGB view"},
        {RuleKind::Vuid, "VUID-VkDeviceCreateInfo-pNext-04748",
         "Streamline adds VK_EXT_buffer_device_address, which conflicts with Vulkan 1.2 core"},
        {RuleKind::Vuid, "VUID-vkCmdBindDescriptorSets-pDescriptorSets-parameter",
         "Streamline's proxy handles for descriptor sets"},
        {RuleKind::Vuid, "VUID-vkCmdBindDescriptorSets-pDescriptorSets-06563",
         "Streamline's proxy handles for descriptor sets"},
        {RuleKind::Vuid, "VUID-vkCmdDrawIndexed-None-08600",
         "Streamline's proxy handles for descriptor sets; a descriptor set the engine forgot to bind reports the same"},
        {RuleKind::Vuid, "VUID-vkCmdDraw-None-09600",
         "Streamline's internal resource copies; a wrong image layout in the engine reports the same"},
        {RuleKind::Vuid, "VUID-VkImageMemoryBarrier-oldLayout-01197",
         "Streamline's internal resource copies; a wrong image layout in the engine reports the same"},
        {RuleKind::Vuid, "VUID-VkImageMemoryBarrier-image-03320",
         "Streamline's internal resource copies; a wrong barrier in the engine reports the same"},
        {RuleKind::Vuid, "VUID-vkDestroyDevice-device-05137",
         "objects Streamline still owns at shutdown; an object the engine leaked reports the same"},
        // VK-1843: decided by the semaphore's name, never by the text, so an engine semaphore still reports.
        {RuleKind::DlssGSemaphore, streamlinevalidation::kSemaphoreSignalVuids[0],
         "DLSS-G's frame pacer signals one present semaphore for every present (NVIDIA-RTX/Streamline issue 112)"},
        {RuleKind::DlssGSemaphore, streamlinevalidation::kSemaphoreSignalVuids[1],
         "DLSS-G's frame pacer signals one present semaphore for every present (NVIDIA-RTX/Streamline issue 112)"},
        {RuleKind::MessageText, "Couldn't find VkDescriptorSet Object",
         "the layer does not know Streamline's proxy handles"},
        {RuleKind::MessageText, "Object Tracking",
         "the layer does not know Streamline's proxy handles"},
    });

    // The index of the first rule that matches, or nullopt. An empty id, object list or text matches nothing.
    inline std::optional<std::size_t> matchRule(std::string_view vuid,
                                                std::span<const streamlinevalidation::ObjectName> objects,
                                                std::string_view message)
    {
        for (std::size_t i = 0; i < rules.size(); ++i)
        {
            const Rule& rule = rules[i];
            bool matches = false;
            switch (rule.kind)
            {
            case RuleKind::Vuid:
                matches = vuid == rule.pattern;
                break;
            case RuleKind::DlssGSemaphore:
                matches = vuid == rule.pattern && streamlinevalidation::isDlssGSemaphoreSignalError(vuid, objects);
                break;
            case RuleKind::MessageText:
                matches = message.find(rule.pattern) != std::string_view::npos;
                break;
            }
            if (matches)
            {
                return i;
            }
        }
        return std::nullopt;
    }

    enum class Severity : uint8_t
    {
        Info,
        Warning,
        Error
    };

    enum class Action : uint8_t
    {
        Drop,
        Log,
        LogSuppressed // a rule matched, but dropped messages are being logged too
    };

    struct RuleCount
    {
        uint64_t count = 0;
        std::string sample;        // the first message
        bool limitReached = false; // the layer said it stops reporting this one, so count is a minimum
    };

    struct Snapshot
    {
        std::array<RuleCount, rules.size()> suppressed; // same index as `rules`
        uint64_t loggedErrors = 0;
        uint64_t loggedWarnings = 0;
        bool logSuppressed = false;
    };

    // The layer calls back on whichever thread made the Vulkan call, so everything is behind one mutex. It is a leaf:
    // nothing is logged and no Vulkan call is made while it is held.
    class MessageLog
    {
    public:
        Action record(Severity severity, std::string_view vuid,
                      std::span<const streamlinevalidation::ObjectName> objects, std::string_view message)
        {
            const std::optional<std::size_t> rule = matchRule(vuid, objects, message);

            std::lock_guard lock(mutex);
            if (!rule.has_value())
            {
                if (severity == Severity::Error)
                {
                    ++state.loggedErrors;
                }
                else if (severity == Severity::Warning)
                {
                    ++state.loggedWarnings;
                }
                return Action::Log;
            }

            RuleCount& entry = state.suppressed[*rule];
            if (entry.count == 0)
            {
                entry.sample = message;
            }
            ++entry.count;
            if (message.find(limitText) != std::string_view::npos)
            {
                entry.limitReached = true;
            }
            return state.logSuppressed ? Action::LogSuppressed : Action::Drop;
        }

        // Returns the previous value.
        bool setLogSuppressed(bool enabled)
        {
            std::lock_guard lock(mutex);
            return std::exchange(state.logSuppressed, enabled);
        }

        Snapshot snapshot() const
        {
            std::lock_guard lock(mutex);
            return state;
        }

    private:
        // What the layer adds to the last message it sends for a VUID (its duplicate_message_limit, 10 by default).
        static constexpr std::string_view limitText = "this will be the last time reporting it";

        mutable std::mutex mutex;
        Snapshot state;
    };
}
