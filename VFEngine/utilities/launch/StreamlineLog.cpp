#include "StreamlineLog.hpp"

#include <atomic>

namespace launch
{
    namespace
    {
        std::atomic<StreamlineLogLevel> requestedLevel{StreamlineLogLevel::Off};
        std::atomic<uint64_t> messageCount{0};
    }

    std::optional<StreamlineLogLevel> parseStreamlineLogLevel(std::string_view text) noexcept
    {
        if (text == "off") return StreamlineLogLevel::Off;
        if (text == "default") return StreamlineLogLevel::Default;
        if (text == "verbose") return StreamlineLogLevel::Verbose;
        return std::nullopt;
    }

    std::string_view streamlineLogLevelName(StreamlineLogLevel level) noexcept
    {
        switch (level)
        {
        case StreamlineLogLevel::Default: return "default";
        case StreamlineLogLevel::Verbose: return "verbose";
        case StreamlineLogLevel::Off:
        default:                          return "off";
        }
    }

    void setStreamlineLogLevel(StreamlineLogLevel level) noexcept
    {
        requestedLevel.store(level, std::memory_order_relaxed);
    }

    StreamlineLogLevel streamlineLogLevel() noexcept
    {
        return requestedLevel.load(std::memory_order_relaxed);
    }

    void countStreamlineLogMessage() noexcept
    {
        messageCount.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t streamlineLogMessageCount() noexcept
    {
        return messageCount.load(std::memory_order_relaxed);
    }
}
