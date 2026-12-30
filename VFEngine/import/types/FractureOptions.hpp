#pragma once

#include "ImportOptionValues.hpp"

#include <cstdint>

namespace types
{
    namespace fracturerange
    {
        constexpr Range<uint32_t> fragmentCount{2, 100};
        constexpr Range<float> innerUVScale{0.1f, 10.0f};
        constexpr Range<uint32_t> clusterCount{1, 20};
        constexpr Range<float> clusterRadius{0.01f, 1.0f};
    }

    // The eight fracture options of a mesh import, also used by Import::fractureMesh (VK-1844): one key list, one
    // clamp. The keys are stored in .vfmeta files: never rename one.
    void resolveFractureOptions(OptionValues& options, importConfig::FractureImportConfig& config);
}
