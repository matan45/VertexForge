#pragma once

#include "FractureProcessor.hpp"
#include "Mesh.hpp"

#include <filesystem>

namespace types
{
    // Writes the fragments of a successful fracture to `target`, one submesh each, and, once that file is in place,
    // its .vfmeta with the fragment data; an existing .vfmeta keeps its GUID. Throws, and leaves an earlier file
    // alone, when a fragment has no geometry.
    void writeFracturedMesh(const std::filesystem::path& target, FractureProcessor::Result fracture,
                            const MeshProgressCallback& progressCallback = nullptr);
}
