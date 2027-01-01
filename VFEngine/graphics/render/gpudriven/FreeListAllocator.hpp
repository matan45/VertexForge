#pragma once

#include <cstdint>
#include <vector>
#include <algorithm>
#include <iterator>
#include <mutex>

namespace render::gpudriven {

    class FreeListAllocator {
    public:
        static constexpr uint32_t ALLOCATION_FAILED = UINT32_MAX;

        FreeListAllocator() = default;

        void reset(uint32_t maxCapacity) { reset(maxCapacity, maxCapacity); }

        // Starts with less than the maximum: the owner asks capacityFor() after a refusal and calls grow().
        void reset(uint32_t startCapacity, uint32_t maxCapacity) {
            std::lock_guard<std::mutex> lock(mtx);
            capacity = std::min(startCapacity, maxCapacity);
            maximum = maxCapacity;
            usedCount = 0;
            reservedCount = 0;
            freeList.clear();
        }

        uint32_t allocate(uint32_t count) {
            if (count == 0) return 0;
            std::lock_guard<std::mutex> lock(mtx);

            // First try to find a free block that fits
            for (auto it = freeList.begin(); it != freeList.end(); ++it) {
                if (it->size >= count) {
                    uint32_t offset = it->offset;
                    if (it->size == count) {
                        freeList.erase(it);
                    } else {
                        it->offset += count;
                        it->size -= count;
                    }
                    return offset;
                }
            }

            // No free block found, allocate from end if space available
            if (static_cast<uint64_t>(usedCount) + reservedCount + count <= capacity) {
                uint32_t offset = usedCount + reservedCount;
                reservedCount += count;
                return offset;
            }

            return ALLOCATION_FAILED;
        }

        void free(uint32_t offset, uint32_t count) {
            if (count == 0) return;
            std::lock_guard<std::mutex> lock(mtx);

            const auto next = std::lower_bound(freeList.begin(), freeList.end(), offset,
                [](const FreeBlock& block, uint32_t value) { return block.offset < value; });
            const bool touchesNext = next != freeList.end() && offset + count == next->offset;

            if (next != freeList.begin()) {
                FreeBlock& previous = *std::prev(next);
                if (previous.offset + previous.size == offset) {
                    previous.size += count;
                    if (touchesNext) {
                        previous.size += next->size;
                        freeList.erase(next);
                    }
                    return;
                }
            }

            if (touchesNext) {
                next->offset = offset;
                next->size += count;
                return;
            }
            freeList.insert(next, FreeBlock{offset, count});
        }

        void markUsed(uint32_t count) {
            std::lock_guard<std::mutex> lock(mtx);
            if (reservedCount >= count) {
                reservedCount -= count;
                usedCount += count;
            }
        }

        // The capacity to grow to so that `count` more elements fit behind the last one: half as much again as now, or
        // more when that is too little, but never above the maximum. 0 when even the maximum has no room.
        uint32_t capacityFor(uint32_t count) const {
            std::lock_guard<std::mutex> lock(mtx);
            const uint64_t needed = static_cast<uint64_t>(usedCount) + reservedCount + count;
            if (needed > maximum) return 0;
            const uint64_t larger = static_cast<uint64_t>(capacity) + capacity / 2;
            return static_cast<uint32_t>(std::min<uint64_t>(maximum, std::max(needed, larger)));
        }

        void grow(uint32_t newCapacity) {
            std::lock_guard<std::mutex> lock(mtx);
            capacity = std::clamp(newCapacity, capacity, maximum);
        }

        // No element from here on was ever handed out.
        uint32_t getEnd() const { std::lock_guard<std::mutex> lock(mtx); return usedCount + reservedCount; }

        uint32_t getUsedCount() const { std::lock_guard<std::mutex> lock(mtx); return usedCount; }
        uint32_t getReservedCount() const { std::lock_guard<std::mutex> lock(mtx); return reservedCount; }
        uint32_t getCapacity() const { std::lock_guard<std::mutex> lock(mtx); return capacity; }

        uint32_t getFreeBlockCount() const { std::lock_guard<std::mutex> lock(mtx); return static_cast<uint32_t>(freeList.size()); }

    private:
        struct FreeBlock {
            uint32_t offset;
            uint32_t size;
        };

        std::vector<FreeBlock> freeList; // sorted by offset, and no two blocks touch
        mutable std::mutex mtx;
        uint32_t capacity = 0;
        uint32_t maximum = 0;
        uint32_t usedCount = 0;
        uint32_t reservedCount = 0;
    };

}
