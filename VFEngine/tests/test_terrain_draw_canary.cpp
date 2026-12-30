// VK-1807: terrain was not drawn although every CPU-side check passed and the draw was recorded each
// frame; its task stage could not read the terrain-data set at set 11, so it emitted nothing and its
// stats writes were lost. TerrainDrawCanary turns that silent state into one error: the task shader bumps
// a never-reset heartbeat for the main view, and the pipeline feeds the canary the value it reads back
// with every main-view dispatch.
#include "doctest.h"

#include <render/gpudriven/GPUDrivenTypes.hpp>
#include <render/gpudriven/terrain/TerrainDrawCanary.hpp>

#include <cstddef>
#include <cstdint>

using render::gpudriven::TerrainCullingStats;
using render::gpudriven::TerrainDrawCanary;

namespace
{
    // Feeds `count` dispatches with the same heartbeat and returns how many of them raised the alarm.
    std::uint32_t feed(TerrainDrawCanary& canary, std::uint32_t heartbeat, std::uint32_t count)
    {
        std::uint32_t alarms = 0;
        for (std::uint32_t i = 0; i < count; ++i)
        {
            if (canary.onMainViewDispatch(heartbeat))
                ++alarms;
        }
        return alarms;
    }
}

TEST_CASE("terrain draw canary: a task shader that never runs raises the alarm exactly once")
{
    TerrainDrawCanary canary;

    // One dispatch short of the limit stays quiet.
    CHECK(feed(canary, 0, TerrainDrawCanary::kSilentDispatchLimit - 1) == 0);
    // The limit raises it ...
    CHECK(canary.onMainViewDispatch(0));
    // ... and it is not repeated while nothing changes.
    CHECK(feed(canary, 0, TerrainDrawCanary::kSilentDispatchLimit * 3) == 0);
}

TEST_CASE("terrain draw canary: a heartbeat that keeps moving never raises the alarm")
{
    TerrainDrawCanary canary;

    std::uint32_t alarms = 0;
    for (std::uint32_t frame = 1; frame <= TerrainDrawCanary::kSilentDispatchLimit * 4; ++frame)
    {
        // Ten tiles per frame, as the task shader would count them.
        if (canary.onMainViewDispatch(frame * 10u))
            ++alarms;
    }
    CHECK(alarms == 0);
}

TEST_CASE("terrain draw canary: a heartbeat that lags a few frames behind the dispatches is not an alarm")
{
    TerrainDrawCanary canary;

    // The GPU runs behind the recording thread, so the first reads still see 0.
    CHECK(feed(canary, 0, 8) == 0);
    CHECK(feed(canary, 10, 1) == 0);
    // The same value read a few times in a row (frames in flight, a short stall) is fine as well.
    CHECK(feed(canary, 10, TerrainDrawCanary::kSilentDispatchLimit - 1) == 0);
    CHECK(feed(canary, 20, 1) == 0);
}

TEST_CASE("terrain draw canary: a task shader that stops running later is reported too")
{
    TerrainDrawCanary canary;

    CHECK(feed(canary, 40, 1) == 0);
    // The heartbeat froze, for example after a pipeline rebuild.
    CHECK(feed(canary, 40, TerrainDrawCanary::kSilentDispatchLimit - 1) == 0);
    CHECK(canary.onMainViewDispatch(40));
    CHECK(feed(canary, 40, 50) == 0);
}

TEST_CASE("terrain draw canary: recovery re-arms it for the next silent episode")
{
    TerrainDrawCanary canary;

    CHECK(feed(canary, 0, TerrainDrawCanary::kSilentDispatchLimit) == 1);

    // The heartbeat moves again: the episode is over.
    CHECK(feed(canary, 7, 1) == 0);

    // A second silent episode is reported once more.
    CHECK(feed(canary, 7, TerrainDrawCanary::kSilentDispatchLimit - 1) == 0);
    CHECK(canary.onMainViewDispatch(7));
}

TEST_CASE("terrain draw canary: a rebuilt, zeroed stats buffer restarts the count")
{
    TerrainDrawCanary canary;

    CHECK(feed(canary, 500, 1) == 0);
    // The pipeline was rebuilt: the new stats buffer starts at 0 again. That read counts as a change ...
    CHECK(feed(canary, 0, 1) == 0);
    // ... and the full limit applies from there.
    CHECK(feed(canary, 0, TerrainDrawCanary::kSilentDispatchLimit - 1) == 0);
    CHECK(canary.onMainViewDispatch(0));
}

TEST_CASE("terrain draw canary: the stats tools read its state")
{
    TerrainDrawCanary canary;
    CHECK(canary.getSilentDispatches() == 0);
    CHECK_FALSE(canary.isAlarmRaised());

    CHECK(feed(canary, 0, 3) == 0);
    CHECK(canary.getSilentDispatches() == 3);
    CHECK_FALSE(canary.isAlarmRaised());

    CHECK(feed(canary, 0, TerrainDrawCanary::kSilentDispatchLimit - 3) == 1);
    CHECK(canary.getSilentDispatches() == TerrainDrawCanary::kSilentDispatchLimit);
    CHECK(canary.isAlarmRaised());
    // The count stops at the limit.
    CHECK(feed(canary, 0, 5) == 0);
    CHECK(canary.getSilentDispatches() == TerrainDrawCanary::kSilentDispatchLimit);

    CHECK(feed(canary, 9, 1) == 0);
    CHECK(canary.getLastHeartbeat() == 9);
    CHECK(canary.getSilentDispatches() == 0);
    CHECK_FALSE(canary.isAlarmRaised());
}

TEST_CASE("terrain stats: the heartbeat takes the first former padding word, the layout is unchanged")
{
    // task_terrain.glsl declares twelve uints, mainViewHeartbeat, then padding[2] in a std430 block.
    CHECK(sizeof(TerrainCullingStats) == 64);
    CHECK(offsetof(TerrainCullingStats, culledByOcclusion) == 44);
    CHECK(offsetof(TerrainCullingStats, mainViewHeartbeat) == 48);
    CHECK(offsetof(TerrainCullingStats, padding) == 52);
}
