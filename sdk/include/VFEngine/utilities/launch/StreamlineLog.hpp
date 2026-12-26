#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

// VK-1819: Streamline's log for this run. Streamline takes its log level only in slInit, which the EditorHandler
// constructor reaches, so Main.cpp stores the --streamline-log value here before that and UpscaleManager reads it.
// Every line Streamline logs then goes to the engine log and is counted here.
namespace launch
{
    enum class StreamlineLogLevel : uint8_t
    {
        Off,
        Default, // info, warnings and errors
        Verbose
    };

    // "off", "default" or "verbose", exactly.
    std::optional<StreamlineLogLevel> parseStreamlineLogLevel(std::string_view text) noexcept;
    std::string_view streamlineLogLevelName(StreamlineLogLevel level) noexcept;

    // What this process asked Streamline for. Off until set; setting it after slInit changes nothing.
    void setStreamlineLogLevel(StreamlineLogLevel level) noexcept;
    StreamlineLogLevel streamlineLogLevel() noexcept;

    // Any thread: Streamline calls back on its own log thread.
    void countStreamlineLogMessage() noexcept;
    uint64_t streamlineLogMessageCount() noexcept;
}
