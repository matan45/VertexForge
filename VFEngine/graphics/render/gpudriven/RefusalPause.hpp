#pragma once

#include <chrono>
#include <cstdint>

namespace render::gpudriven
{
    // The GPU had no room for something: asking again in every frame costs a failing driver call and error lines each
    // time. For a moment nothing of that size or larger is tried, while something smaller still may fit.
    class RefusalPause
    {
    public:
        using Clock = std::chrono::steady_clock;
        static constexpr std::chrono::seconds length{2};

        [[nodiscard]] bool mayTry(uint64_t size, Clock::time_point now) const
        {
            return size < refusedSize || now >= retryAt;
        }

        void refused(uint64_t size, Clock::time_point now)
        {
            refusedSize = size;
            retryAt = now + length;
        }

    private:
        uint64_t refusedSize = 0;
        Clock::time_point retryAt = Clock::time_point::min();
    };
}
