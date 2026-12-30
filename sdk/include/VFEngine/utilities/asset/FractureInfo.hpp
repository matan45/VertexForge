#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace asset
{
    // How many pieces the .vfmeta beside a fractured .vfMesh describes. nullopt: the mesh has no fracture data.
    std::optional<uint32_t> fracturePieceCount(const std::string& meshPath);
}
