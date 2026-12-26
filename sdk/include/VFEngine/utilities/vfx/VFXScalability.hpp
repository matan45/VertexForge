#pragma once

// VK-1453 (VFXSequence Phase 4) — per-effect scalability profile.
//
// An embedded, per-quality-tier scalability block on a .vfVFX asset. A single global
// tier (derived from the renderer's RenderPreset) selects one level at instance
// creation. Neutral defaults leave an effect unchanged, and a disabled profile
// resolves to a neutral level, so behavior is byte-identical when unused. Pure /
// CPU-testable — the renderer applies the resolved level to the base emitter config.

#include <algorithm>
#include <cstdint>

namespace vfx
{
    // Global VFX quality tier. Mapped from types::RenderPreset
    // (Low/Medium/High/Ultra/Custom -> tier) and read once per instance creation.
    enum class VFXQualityTier : uint8_t
    {
        Low = 0,
        Medium = 1,
        High = 2,
        Ultra = 3
    };

    inline constexpr int kVFXQualityTierCount = 4;

    // Per-tier scalability knobs for one effect. Neutral defaults (spawnRateScale=1,
    // no particle/cull override, every-frame update, renderer enabled) leave the
    // effect unchanged.
    struct VFXScalabilityLevel
    {
        float spawnRateScale = 1.0f;   // multiplies the emitter spawn rate
        int   maxParticles = -1;       // <0 => no cap (use asset/emitter default)
        float cullDistance = -1.0f;    // <0 => use the global VFX cull distance
        int   updateInterval = 1;      // >1 => simulate only every Nth frame, over the time of all N
        bool  rendererEnabled = true;  // false => effect is not spawned/drawn at this tier
    };

    // Embedded per-asset scalability profile. Disabled by default so resolve()
    // returns a neutral level and existing assets are unaffected.
    struct VFXScalability
    {
        bool enabled = false;
        VFXScalabilityLevel levels[kVFXQualityTierCount];
    };

    // Select the level for the active tier. A disabled profile yields the neutral
    // default (no behavioral change).
    inline VFXScalabilityLevel resolveScalability(const VFXScalability& profile, VFXQualityTier tier)
    {
        if (!profile.enabled)
            return VFXScalabilityLevel{};
        const int idx = std::clamp(static_cast<int>(tier), 0, kVFXQualityTierCount - 1);
        return profile.levels[idx];
    }

    // The longest time a throttled emitter simulates in one go. The simulation takes it as a single step, and in a
    // longer one particles pass through colliders and overshoot vortices and attractors.
    inline constexpr float kMaxThrottledStep = 0.1f;

    // Whether a throttled emitter simulates in this tick: in every updateInterval-th one, and earlier when one more
    // tick would make the step too long. waitingTime is the time not simulated yet, this tick's included.
    inline bool simulatesOnTick(int updateInterval, uint32_t tick, float waitingTime, float tickLength)
    {
        return updateInterval <= 1 || tick % static_cast<uint32_t>(updateInterval) == 0 ||
               waitingTime + tickLength > kMaxThrottledStep;
    }
}
