#pragma once

#include <filesystem>
#include <string>

namespace types
{
    // The fractured version that a mesh import or Import::fractureMesh writes beside <name>.vfMesh.
    inline std::filesystem::path fracturedMeshPathFor(const std::filesystem::path& meshPath)
    {
        return meshPath.parent_path() /
            (meshPath.stem().string() + "_fractured" + meshPath.extension().string());
    }
}
