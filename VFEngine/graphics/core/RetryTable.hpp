#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace core
{
    // Things that could not be loaded, and when to try them again: 1 s after the first failure, then 2, 4 ... up to
    // 30 s (VK-1927). Whoever needs one may ask every frame. The caller passes the time in, so a test needs no clock.
    template <typename Key>
    class RetryTable
    {
    public:
        using TimePoint = std::chrono::steady_clock::time_point;

    private:
        struct Entry
        {
            uint32_t failures = 0;
            TimePoint retryAt{};
        };

        std::unordered_map<Key, Entry> entries;

        static std::chrono::seconds delayAfter(uint32_t failures)
        {
            return std::chrono::seconds(std::min(30u, 1u << std::min(failures - 1u, 5u)));
        }

    public:
        void failed(const Key& key, TimePoint now)
        {
            Entry& entry = entries[key];
            ++entry.failures;
            entry.retryAt = now + delayAfter(entry.failures);
        }

        // It failed, and its next try is not due yet.
        bool blocked(const Key& key, TimePoint now) const
        {
            const auto it = entries.find(key);
            return it != entries.end() && now < it->second.retryAt;
        }

        void forget(const Key& key) { entries.erase(key); }

        // match(key). Returns how many were forgotten.
        template <typename Match>
        size_t forgetIf(const Match& match)
        {
            return std::erase_if(entries, [&match](const auto& entry) { return match(entry.first); });
        }

        template <typename Match>
        bool any(const Match& match) const
        {
            return std::any_of(entries.begin(), entries.end(),
                               [&match](const auto& entry) { return match(entry.first); });
        }

        void clear() { entries.clear(); }
    };
}
