#pragma once

#include <glm/glm.hpp>
#include <string>
#include <cstdint>
#include <optional>

namespace services
{
    using VFXInstanceId = uint32_t;

    // A lightweight world-space request submitted to a persistent GPU VFX channel.
    // packedTint stores RGBA8 as R | (G << 8) | (B << 16) | (A << 24).
    // hasTint distinguishes an omitted tint from valid transparent black.
    struct VFXChannelEmitParams
    {
        glm::vec3 position{0.0f};
        float scale = 1.0f;
        glm::vec3 direction{0.0f};
        uint32_t packedTint = 0xFFFFFFFFu;
        bool hasTint = false;
    };

    enum class VFXEmitterPriority : uint8_t
    {
        Critical = 0,
        High = 1,
        Normal = 2,
        Low = 3
    };

    // VK-1818: one live effect instance, for tools and debug views.
    struct VFXInstanceRow
    {
        VFXInstanceId id = 0;
        std::string assetPath;       // the .vfVFX as the spawn resolved it
        uint32_t entityId = 0;       // 0 = no component: a script, combo, plugin or parent effect spawned it
        glm::vec3 worldPosition{0.0f};
        uint32_t particleCount = 0;  // reserved GPU particles; 0 for a CPU-simulated instance
        uint8_t lod = 0;
        VFXEmitterPriority priority = VFXEmitterPriority::Normal;
        bool active = false;
        bool loop = false;
        bool persistent = false;
        bool significanceEvicted = false;
        bool inFrustum = true;
    };

    struct VFXRuntimeParams
    {
        std::string vfxAssetPath;
        glm::mat4 worldTransform{1.0f};
        bool loop = true;
        uint32_t entityId = 0;
        VFXEmitterPriority priority = VFXEmitterPriority::Normal;
        bool cameraRelative = false;
        // Destroy the instance automatically once a non-looping effect has
        // finished emitting and its last particles have expired (fire-and-forget)
        bool autoDestroy = false;
        // VK-1451 — deterministic seed for the emitter RNG. 0 => the renderer picks a
        // random seed once at creation (legacy behavior). A non-zero value makes the
        // instance's emission schedule reproducible across runs.
        uint32_t seed = 0;
        // VK-1453 (Phase 4) — opt into instance pooling. Only honored for
        // fire-and-forget instances (autoDestroy && !loop && !cameraRelative && no
        // socket); the renderer keeps the finished slot dormant for reuse by a later
        // spawn of the same asset path. Default false => byte-identical.
        bool poolable = false;
        // VK-1657 — the creator manages this instance's lifetime across editor mode changes, so
        // the Play->Edit purge of everything else spawned during Play (scripts, plugins, combos)
        // leaves it alone. Set by the weather precipitation and the edit-mode preview.
        bool persistent = false;
    };

    struct VFXEmitterOverrides
    {
        std::optional<float> spawnRate;
        std::optional<float> lifetime;
        std::optional<float> startSize;
        std::optional<float> startSpeed;
        std::optional<float> stretchMultiplier;
        std::optional<glm::vec3> emitDirection;
        std::optional<glm::vec4> startColor;
        std::optional<glm::vec3> windDirection;
        std::optional<float> windStrength;
        std::optional<float> gravityStrength;
        std::optional<glm::vec3> gravityDirection;
        std::optional<int> renderMode;          // maps to VFXRenderMode
        std::optional<float> softParticleDistance;
        std::optional<float> lightingInfluence;
        std::optional<bool> collisionEnabled;
        std::optional<float> collisionLifetimeLoss;
        std::optional<glm::vec3> shapeDimensions; // box half-extents
        std::optional<float> coneSpread;          // emit direction cone angle in radians
        // VK-1657
        std::optional<int> blendMode;             // vfx::VFXBlendMode value (0..3)
        std::optional<int> sortOrder;             // draw-order key, [-256, 256]
        std::optional<glm::vec4> colorTint;       // multiplies start colour + colour-over-lifetime
    };

    struct VFXCameraParams
    {
        glm::mat4 view{1.0f};
        glm::mat4 projection{1.0f};
        glm::vec3 cameraPos{0.0f};
        float time = 0.0f;
        float nearPlane = 0.1f;
        float farPlane = 1000.0f;
    };
}
