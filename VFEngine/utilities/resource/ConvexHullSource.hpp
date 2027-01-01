#pragma once

#include "ConvexDecompositionSidecar.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace resource
{
    class MeshStreamHandle;

    enum class ConvexSidecarState : uint8_t
    {
        None,       // the sidecar has no hulls for the submesh
        Current,    // made from the geometry the mesh has now
        Unverified, // the mesh's LOD0 cannot be read, so there is nothing to compare with: used
        Outdated    // made from other geometry, or for a submesh that is gone: not used
    };

    // VK-1902: where a mesh's convex hulls come from. The .vfCollider sidecar (Mesh Preview) wins over the hulls in the
    // .vfMesh, but only while the LOD0 it was made from is still the mesh's. One object per load.
    class ConvexHullSource
    {
    public:
        ConvexHullSource(MeshStreamHandle& meshStream, std::string path);

        ConvexSidecarState sidecarState(uint32_t submeshIndex);

        // One submesh: usable sidecar hulls, else the ones in the .vfMesh. False when it has neither.
        bool read(uint32_t submeshIndex, ConvexDecompositionData& outData);

        // All submeshes in one list. An outdated submesh without hulls in the .vfMesh gets one hull around its LOD2,
        // or it alone would lose its collision. False when no submesh has hulls.
        bool readAll(ConvexDecompositionData& outData);

        const std::vector<ConvexDecompositionSidecarEntry>& sidecarEntries() const { return entries; }

    private:
        const ConvexDecompositionSidecarEntry* entryFor(uint32_t submeshIndex) const; // valid data only
        ConvexSidecarState compareWithMesh(const ConvexDecompositionSidecarEntry& entry);

        MeshStreamHandle& mesh;
        std::string meshPath;
        std::vector<ConvexDecompositionSidecarEntry> entries;
        std::unordered_map<uint32_t, ConvexSidecarState> states; // LOD0 is decoded and hashed once per submesh
    };

    struct ConvexSidecarSubmesh
    {
        uint32_t submeshIndex = 0;
        uint32_t hullCount = 0;
        ConvexSidecarState state = ConvexSidecarState::None;
    };

    // The sidecar's hulls beside meshPath, each with its state; empty without a sidecar. Logs an outdated one.
    std::vector<ConvexSidecarSubmesh> inspectConvexSidecar(const std::string& meshPath);
}
