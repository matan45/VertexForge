#pragma once
#include <cstdint>

namespace core
{
    // VK-1905: the resources that the compute queue shares with the graphics queue are exclusive to one queue family,
    // and nothing records an ownership transfer. So only a second queue of the graphics family may run the work.
    constexpr bool asyncComputeAllowed(bool hasQueue, bool dedicatedFamily)
    {
        return hasQueue && !dedicatedFamily;
    }

    // The values one timeline semaphore signals. A wait may only name a value whose signal was submitted, so a value
    // counts once its submit returned.
    class TimelineCounter
    {
    public:
        uint64_t next() const { return submittedValue + 1; }
        uint64_t submitted() const { return submittedValue; }

        void commit(uint64_t value)
        {
            if (value > submittedValue) submittedValue = value;
        }

    private:
        uint64_t submittedValue = 0; // the semaphore's initial value
    };
}
