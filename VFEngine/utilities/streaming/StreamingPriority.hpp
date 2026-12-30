#pragma once

namespace streaming
{
    // Radius-pair hysteresis (SectorStreamer / TerrainWorldStreamer shape):
    // activate when the value drops to enterThreshold, deactivate only once it
    // exceeds the larger exitThreshold — the band between them prevents thrash.
    struct HysteresisBand
    {
        float enterThreshold = 0.0f;
        float exitThreshold = 0.0f;

        HysteresisBand() = default;
        HysteresisBand(float enter, float exit)
            : enterThreshold(enter), exitThreshold(exit < enter ? enter : exit) {}

        [[nodiscard]] bool shouldActivate(float value) const
        {
            return value <= enterThreshold;
        }

        [[nodiscard]] bool shouldDeactivate(float value) const
        {
            return value > exitThreshold;
        }

        // True while the value sits between the thresholds: keep current state
        [[nodiscard]] bool inBand(float value) const
        {
            return value > enterThreshold && value <= exitThreshold;
        }
    };

    // Margin-based priority hysteresis (BudgetedEvictionPool shape): an active
    // entry whose priority is within `margin` of the activation cutoff keeps its
    // slot, so entries hovering at the cutoff don't pop in and out per frame.
    struct PriorityHysteresis
    {
        float margin = 0.0f;

        [[nodiscard]] bool shouldKeepActive(float priority, float cutoffPriority) const
        {
            return priority >= cutoffPriority - margin;
        }
    };

} // namespace streaming
