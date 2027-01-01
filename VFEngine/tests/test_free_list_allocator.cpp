#include <doctest.h>

#include <render/gpudriven/FreeListAllocator.hpp>

#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

// free() puts a range into its place in the sorted list and joins it with the neighbours it touches. It sorted the list and
// built it anew on every call before, which took 24 ms when 4096 bone ranges came back in one update.

namespace
{
    using render::gpudriven::FreeListAllocator;

    constexpr uint32_t failed = FreeListAllocator::ALLOCATION_FAILED;

    // Five ranges of 20 that fill the pool: 0, 20, 40, 60, 80.
    struct FullPool
    {
        FreeListAllocator pool;

        FullPool()
        {
            pool.reset(100);
            for (uint32_t offset = 0; offset < 100; offset += 20)
            {
                REQUIRE(pool.allocate(20) == offset);
                pool.markUsed(20);
            }
            REQUIRE(pool.allocate(1) == failed);
        }
    };

    // The simplest allocator with the same rules: one flag per element. The lowest free run that is long enough is taken
    // from its start, else the space behind the last element that was ever handed out.
    struct Model
    {
        std::vector<bool> taken; // up to the end that was handed out
        size_t capacity = 0;

        struct Run
        {
            size_t offset;
            size_t size;
        };

        std::vector<Run> freeRuns() const
        {
            std::vector<Run> runs;
            for (size_t i = 0; i < taken.size(); ++i)
            {
                if (taken[i]) continue;
                if (i > 0 && !taken[i - 1]) ++runs.back().size;
                else runs.push_back({i, 1});
            }
            return runs;
        }

        uint32_t allocate(uint32_t count)
        {
            for (const Run& run : freeRuns())
            {
                if (run.size < count) continue;
                mark(run.offset, count, true);
                return static_cast<uint32_t>(run.offset);
            }
            if (taken.size() + count > capacity) return failed;
            const size_t offset = taken.size();
            taken.resize(offset + count, true);
            return static_cast<uint32_t>(offset);
        }

        void mark(size_t offset, uint32_t count, bool value)
        {
            for (size_t i = offset; i < offset + count; ++i) taken[i] = value;
        }
    };
}

TEST_SUITE("FreeListAllocator")
{
    TEST_CASE("ranges that do not touch stay apart, and the lowest one is used first")
    {
        FullPool full;
        full.pool.free(80, 20);
        full.pool.free(0, 20);
        full.pool.free(40, 20);
        CHECK(full.pool.getFreeBlockCount() == 3);
        CHECK(full.pool.allocate(21) == failed);

        CHECK(full.pool.allocate(20) == 0);
        CHECK(full.pool.allocate(20) == 40);
        CHECK(full.pool.allocate(20) == 80);
        CHECK(full.pool.allocate(1) == failed);
    }

    TEST_CASE("a range joins the free block before it")
    {
        FullPool full;
        full.pool.free(20, 20);
        full.pool.free(40, 20);
        CHECK(full.pool.getFreeBlockCount() == 1);
        CHECK(full.pool.allocate(40) == 20);
        CHECK(full.pool.allocate(1) == failed);
    }

    TEST_CASE("a range joins the free block after it")
    {
        FullPool full;
        full.pool.free(40, 20);
        full.pool.free(20, 20);
        CHECK(full.pool.getFreeBlockCount() == 1);
        CHECK(full.pool.allocate(40) == 20);
        CHECK(full.pool.allocate(1) == failed);
    }

    TEST_CASE("a range closes the gap between two free blocks")
    {
        FullPool full;
        full.pool.free(20, 20);
        full.pool.free(60, 20);
        CHECK(full.pool.getFreeBlockCount() == 2);
        full.pool.free(40, 20);
        CHECK(full.pool.getFreeBlockCount() == 1);
        CHECK(full.pool.allocate(60) == 20);
        CHECK(full.pool.allocate(1) == failed);
    }

    TEST_CASE("the start of a partly used block comes back")
    {
        FullPool full;
        full.pool.free(20, 20);
        REQUIRE(full.pool.allocate(5) == 20); // the block starts at 25 now
        full.pool.free(20, 5);
        CHECK(full.pool.getFreeBlockCount() == 1);
        CHECK(full.pool.allocate(20) == 20);
    }

    TEST_CASE("the whole pool comes back, in any order")
    {
        FreeListAllocator pool;
        pool.reset(100);
        REQUIRE(pool.allocate(100) == 0);
        pool.markUsed(100);
        pool.free(0, 100);
        CHECK(pool.getFreeBlockCount() == 1);
        CHECK(pool.allocate(100) == 0);
        CHECK(pool.getFreeBlockCount() == 0);

        FullPool full;
        for (const uint32_t offset : {60u, 0u, 80u, 40u, 20u}) full.pool.free(offset, 20);
        CHECK(full.pool.getFreeBlockCount() == 1);
        CHECK(full.pool.allocate(100) == 0);
    }

    TEST_CASE("an empty range changes nothing")
    {
        FullPool full;
        full.pool.free(40, 0);
        CHECK(full.pool.getFreeBlockCount() == 0);
        CHECK(full.pool.allocate(1) == failed);
    }

    TEST_CASE("VK-1985: a pool grows by half, by what is needed, and never above its maximum")
    {
        FreeListAllocator pool;
        pool.reset(100, 1000);
        CHECK(pool.getCapacity() == 100);
        CHECK(pool.capacityFor(1) == 150);
        CHECK(pool.capacityFor(150) == 150);
        CHECK(pool.capacityFor(400) == 400);
        CHECK(pool.capacityFor(1000) == 1000);
        CHECK(pool.capacityFor(1001) == 0);

        REQUIRE(pool.allocate(80) == 0);
        CHECK(pool.capacityFor(100) == 180); // reserved elements count too
        pool.markUsed(80);
        CHECK(pool.capacityFor(100) == 180);
        CHECK(pool.capacityFor(920) == 1000);
        CHECK(pool.capacityFor(921) == 0);

        pool.grow(900);
        CHECK(pool.getCapacity() == 900);
        CHECK(pool.capacityFor(1) == 1000); // half more would be 1350
        pool.grow(500);
        CHECK(pool.getCapacity() == 900);
        pool.grow(5000);
        CHECK(pool.getCapacity() == 1000);
    }

    TEST_CASE("VK-1985: what a full pool refused fits after it grew, and the earlier ranges stay")
    {
        FreeListAllocator pool;
        pool.reset(100, 1000);
        REQUIRE(pool.allocate(90) == 0);
        pool.markUsed(90);
        CHECK(pool.allocate(20) == failed);
        CHECK(pool.getEnd() == 90); // a refusal takes nothing

        pool.grow(pool.capacityFor(20));
        CHECK(pool.getCapacity() == 150);
        CHECK(pool.allocate(20) == 90);
        CHECK(pool.getEnd() == 110); // reserved, not yet used
        pool.markUsed(20);
        CHECK(pool.getEnd() == 110);

        // A range that came back is used before the pool has to grow again.
        pool.free(0, 90);
        CHECK(pool.allocate(60) == 0);
        CHECK(pool.getEnd() == 110);
    }

    TEST_CASE("VK-1985: a pool of a fixed size does not grow")
    {
        FullPool full;
        CHECK(full.pool.capacityFor(1) == 0);
        full.pool.grow(200);
        CHECK(full.pool.getCapacity() == 100);

        FreeListAllocator empty;
        CHECK(empty.capacityFor(1) == 0);
        CHECK(empty.allocate(1) == failed);
    }

    TEST_CASE("VK-1985: counts near the end of 32 bits do not wrap around")
    {
        FreeListAllocator pool;
        pool.reset(100, 0xFFFFFFFEu);
        REQUIRE(pool.allocate(50) == 0);
        pool.markUsed(50);
        CHECK(pool.allocate(0xFFFFFFF0u) == failed); // 50 more than that is 34 in 32 bits
        CHECK(pool.capacityFor(0xFFFFFFF0u) == 0);

        pool.grow(0xF0000000u);
        CHECK(pool.capacityFor(1) == 0xFFFFFFFEu);
    }

    TEST_CASE("a long random run gives the same offsets as a simple model")
    {
        struct Range
        {
            uint32_t offset;
            uint32_t count;
        };

        for (uint32_t seed = 1; seed <= 10; ++seed)
        {
            CAPTURE(seed);
            std::mt19937 random(seed);
            FreeListAllocator pool;
            pool.reset(400);
            Model model;
            model.capacity = 400;
            std::vector<Range> alive;
            uint32_t refused = 0;

            for (int step = 0; step < 3000; ++step)
            {
                CAPTURE(step);
                if (alive.empty() || random() % 2 == 0)
                {
                    const uint32_t count = 1 + random() % 40;
                    const uint32_t offset = pool.allocate(count);
                    REQUIRE(offset == model.allocate(count));
                    if (offset == failed)
                    {
                        ++refused;
                        continue;
                    }
                    pool.markUsed(count);
                    alive.push_back({offset, count});
                }
                else
                {
                    const size_t chosen = random() % alive.size();
                    const Range range = alive[chosen];
                    alive[chosen] = alive.back();
                    alive.pop_back();
                    pool.free(range.offset, range.count);
                    model.mark(range.offset, range.count, false);
                }
                REQUIRE(pool.getFreeBlockCount() == model.freeRuns().size());
            }
            CHECK(refused > 0); // the run reached a full pool

            for (const Range& range : alive) pool.free(range.offset, range.count);
            CHECK(pool.getFreeBlockCount() == 1);
            CHECK(pool.allocate(static_cast<uint32_t>(model.taken.size())) == 0);
        }
    }
}
