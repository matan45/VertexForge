#pragma once

#include <cstdint>

namespace render::raytracing
{
    enum class TlasBuild : std::uint8_t { None, Update, Rebuild };

    // VK-1929: a TLAS must never outlive the instances it names, so losing the last one builds an empty TLAS: every
    // ray misses and the GI probes fade. A first TLAS waits for an instance, and an empty one is not built again.
    [[nodiscard]] constexpr TlasBuild planTlasBuild(bool built, std::uint32_t builtInstances,
                                                    std::uint32_t instances, bool forceRebuild) noexcept
    {
        if (instances == 0) return built && builtInstances > 0 ? TlasBuild::Rebuild : TlasBuild::None;
        // An update may not change the number of instances.
        if (built && builtInstances == instances && !forceRebuild) return TlasBuild::Update;
        return TlasBuild::Rebuild;
    }
}
