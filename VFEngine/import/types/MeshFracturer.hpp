#pragma once

#include "ImportOptionValues.hpp"
#include "Mesh.hpp"

#include <filesystem>

namespace types
{
    // VK-1844: breaks the LOD0 geometry of an existing .vfMesh, all submeshes together, into <mesh>_fractured.vfMesh
    // beside it, as an import with "Generate Fracture Data" does from the source file. The mesh itself is only read;
    // when a Reimport of it is possible, its .vfmeta records the settings, so that the Reimport rebuilds the pieces.
    // Only the importer's fracture options count, others are ignored. Returns the path of the fractured mesh. Call it
    // inside an ImportFileScope; throws when it cannot.
    std::filesystem::path fractureMeshFile(const std::filesystem::path& meshPath, OptionValues options,
                                           const MeshProgressCallback& progressCallback = nullptr);
}
