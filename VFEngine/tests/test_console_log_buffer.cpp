#include <doctest.h>
#include <print/Log.hpp>

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>

// VK-1722: the in-memory log that the editor Console shows and MCP logs_read serves. Only its cap
// removes entries (the Console's Clear no longer erases it), and what it keeps stays sorted by sequence
// number with the newest entries present.

TEST_SUITE("ConsoleLogBuffer")
{
    TEST_CASE("past the cap the oldest entries go, the newest stay, the order holds")
    {
        uint64_t firstOwnSeq = 0;
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            firstOwnSeq = util::logSequenceCounter.load();
        }

        const std::size_t total = util::kConsoleBufferMaxEntries + 10;
        for (std::size_t i = 0; i < total; ++i)
            util::appendToConsoleBuffer("vk1722 entry " + std::to_string(i), util::LogLevel::Info);

        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        const auto& buffer = util::imguiConsoleBuffer;

        CHECK(buffer.size() <= util::kConsoleBufferMaxEntries);
        CHECK(buffer.size() > util::kConsoleBufferMaxEntries - util::kConsoleBufferTrim);
        CHECK(std::is_sorted(buffer.begin(), buffer.end(),
                             [](const util::LogEntry& a, const util::LogEntry& b)
                             { return a.sequenceNumber < b.sequenceNumber; }));

        // The newest line this test logged is kept (another thread may have logged after it), and the
        // counter never went back.
        const std::string newest = "vk1722 entry " + std::to_string(total - 1);
        const auto it = std::find_if(buffer.begin(), buffer.end(),
                                     [&newest](const util::LogEntry& e) { return e.message == newest; });
        REQUIRE(it != buffer.end());
        CHECK(it->sequenceNumber >= firstOwnSeq + total - 1);
        CHECK(util::logSequenceCounter.load() >= firstOwnSeq + total);
    }
}
