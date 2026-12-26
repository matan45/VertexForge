#pragma once

#include <cstdint>

namespace render::gpudriven
{
    // VK-1807: notices a terrain draw that is recorded every frame but whose task stage does nothing.
    //
    // That failure is invisible from the CPU: every check before `drawMeshTasksEXT` passes, the draw is in
    // the command buffer, validation is silent, and the only symptom is missing terrain. The task shader
    // bumps a heartbeat word (TerrainStatsBuffer.mainViewHeartbeat, never reset) as its very first statement
    // for the main view, before any culling. So "the main view keeps dispatching and the heartbeat does not
    // move" means the task stage's write never landed: the stage did not run, or it could not reach the
    // stats buffer. VK-1807 was the second: with the terrain-data set at set 11 the task stage read nothing
    // from it (driver 621.24), while the mesh and fragment stages could; it now sits at set 1.
    //
    // Only the main view feeds the canary: render-texture views draw terrain through the same pipeline and
    // would otherwise keep a shared counter moving while the main view is dead.
    class TerrainDrawCanary
    {
    public:
        // Main-view dispatches with an unchanged heartbeat before the alarm is raised. Far above the frames
        // in flight, so a draw that is still queued or a few dropped frames never trip it (10 s at 60 fps).
        static constexpr std::uint32_t kSilentDispatchLimit = 600;

    private:
        std::uint32_t lastHeartbeat = 0;
        std::uint32_t silentDispatches = 0;
        bool alarmRaised = false;

    public:
        // Call once per recorded main-view terrain draw with the heartbeat value read from the stats buffer
        // (a plain read of the mapped word: it only has to move eventually, not be frame exact).
        // Returns true exactly once per silent episode, when the limit is reached. A heartbeat that moves
        // again (or a rebuilt, zeroed stats buffer) ends the episode and re-arms the canary.
        [[nodiscard]] bool onMainViewDispatch(std::uint32_t heartbeat) noexcept
        {
            if (heartbeat != lastHeartbeat)
            {
                lastHeartbeat = heartbeat;
                silentDispatches = 0;
                alarmRaised = false;
                return false;
            }
            if (alarmRaised)
                return false;
            if (++silentDispatches < kSilentDispatchLimit)
                return false;
            alarmRaised = true;
            return true;
        }

        // VK-1816: read-only state for the stats tools.
        [[nodiscard]] std::uint32_t getLastHeartbeat() const noexcept { return lastHeartbeat; }
        [[nodiscard]] std::uint32_t getSilentDispatches() const noexcept { return silentDispatches; }
        [[nodiscard]] bool isAlarmRaised() const noexcept { return alarmRaised; }
    };
}
