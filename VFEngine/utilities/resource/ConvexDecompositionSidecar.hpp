#pragma once

#include "ConvexHullTypes.hpp"

#include <cstdint>
#include <filesystem>
#include <limits>
#include <string_view>
#include <vector>

namespace resource
{
    struct Vertex;

    struct ConvexDecompositionSidecarEntry
    {
        uint32_t submeshIndex = 0;
        ConvexDecompositionData data;
        // VK-1902: geometryHash() of the LOD0 the hulls were made from. 0 = saved before VK-1902.
        uint64_t geometryHash = 0;
    };

    class ConvexDecompositionSidecar
    {
    public:
        static std::filesystem::path sidecarPathForMesh(std::string_view meshPath);

        // Identifies the geometry hulls are made from: positions and indices only. Never 0.
        // Hash what MeshStreamHandle::readLODLevel returned, never data that was not written yet: the file stores
        // quantised positions, and its index codec may rotate a triangle.
        static uint64_t geometryHash(const std::vector<Vertex>& vertices, const std::vector<uint32_t>& indices);

        // The entries as stored. Which hulls a mesh really uses is ConvexHullSource's decision.
        static bool load(std::string_view meshPath,
                         std::vector<ConvexDecompositionSidecarEntry>& outEntries);

        static bool save(std::string_view meshPath,
                         const std::vector<ConvexDecompositionSidecarEntry>& entries);

        // Entries from submeshCount on are dropped: the mesh has no such submesh any more.
        static bool upsert(std::string_view meshPath,
                           const std::vector<ConvexDecompositionSidecarEntry>& entries,
                           uint32_t submeshCount = std::numeric_limits<uint32_t>::max());
    };
}
