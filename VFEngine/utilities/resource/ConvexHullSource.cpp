#include "ConvexHullSource.hpp"

#include "MeshStreamHandle.hpp"
#include "VirtualFileSystem.hpp"
#include "../archive/VFPakFormat.hpp"
#include "../print/Log.hpp"

#include <algorithm>
#include <iterator>
#include <mutex>
#include <utility>

namespace resource
{
    namespace
    {
        // Once per mesh until its sidecar is written again: physics, the collider wireframe and the Mesh Preview all
        // read it, and each may spell the path differently.
        void reportOutdated(const std::string& meshPath, const std::vector<ConvexDecompositionSidecarEntry>& entries)
        {
            std::string key = meshPath;
            std::ranges::replace(key, '\\', '/');

            std::vector<uint64_t> hashes;
            hashes.reserve(entries.size());
            for (const auto& entry : entries)
                hashes.push_back(entry.geometryHash);
            const uint64_t fingerprint = archive::hashBytes(reinterpret_cast<const uint8_t*>(hashes.data()),
                                                            hashes.size() * sizeof(uint64_t));

            static std::mutex mutex;
            static std::unordered_map<std::string, uint64_t> reported;
            {
                std::lock_guard lock(mutex);
                const auto [it, inserted] = reported.try_emplace(key, fingerprint);
                if (!inserted && it->second == fingerprint)
                    return;
                it->second = fingerprint;
            }

            // An error, because Release builds (every installed editor and game) log nothing below that.
            vfLogError("The convex hulls in '{}.vfCollider' were made for older geometry of the mesh and are not used. "
                       "Open the mesh in the Mesh Preview and press 'Regenerate Convex Decomposition'.", key);
        }
    }

    ConvexHullSource::ConvexHullSource(MeshStreamHandle& meshStream, std::string path)
        : mesh(meshStream), meshPath(std::move(path))
    {
        ConvexDecompositionSidecar::load(meshPath, entries);
    }

    const ConvexDecompositionSidecarEntry* ConvexHullSource::entryFor(uint32_t submeshIndex) const
    {
        const auto it = std::ranges::find(entries, submeshIndex, &ConvexDecompositionSidecarEntry::submeshIndex);
        return it != entries.end() && it->data.isValid() ? &*it : nullptr;
    }

    ConvexSidecarState ConvexHullSource::compareWithMesh(const ConvexDecompositionSidecarEntry& entry)
    {
        // Before the hash: a submesh that is gone proves the mesh changed, also for an entry without one.
        if (entry.submeshIndex >= mesh.getHeader().numSubmeshes)
            return ConvexSidecarState::Outdated;
        if (entry.geometryHash == 0)
            return ConvexSidecarState::Unverified;

        std::vector<Vertex> vertices;
        std::vector<uint32_t> indices;
        if (!mesh.readLODLevel(entry.submeshIndex, 0, vertices, indices))
            return ConvexSidecarState::Unverified; // the stream logged it; there is nothing to compare with

        return ConvexDecompositionSidecar::geometryHash(vertices, indices) == entry.geometryHash
            ? ConvexSidecarState::Current
            : ConvexSidecarState::Outdated;
    }

    ConvexSidecarState ConvexHullSource::sidecarState(uint32_t submeshIndex)
    {
        const auto* entry = entryFor(submeshIndex);
        if (!entry)
            return ConvexSidecarState::None;

        if (const auto known = states.find(submeshIndex); known != states.end())
            return known->second;

        const ConvexSidecarState state = compareWithMesh(*entry);
        states.emplace(submeshIndex, state);
        if (state == ConvexSidecarState::Outdated)
            reportOutdated(meshPath, entries);
        return state;
    }

    bool ConvexHullSource::read(uint32_t submeshIndex, ConvexDecompositionData& outData)
    {
        const ConvexSidecarState state = sidecarState(submeshIndex);
        if (state == ConvexSidecarState::Current || state == ConvexSidecarState::Unverified)
        {
            outData = entryFor(submeshIndex)->data;
            return true;
        }

        outData = {};
        return submeshIndex < mesh.getHeader().numSubmeshes
            && mesh.readConvexDecomposition(submeshIndex, outData)
            && outData.isValid();
    }

    bool ConvexHullSource::readAll(ConvexDecompositionData& outData)
    {
        outData = {};

        const uint32_t submeshCount = mesh.getHeader().numSubmeshes;
        for (uint32_t i = 0; i < submeshCount; ++i)
        {
            ConvexDecompositionData data;
            if (!read(i, data))
            {
                if (sidecarState(i) != ConvexSidecarState::Outdated)
                    continue;

                std::vector<Vertex> vertices;
                std::vector<uint32_t> indices;
                if (!mesh.readLODLevel(i, 2, vertices, indices) || vertices.empty())
                    continue;

                ConvexHull hull;
                hull.vertices.reserve(vertices.size());
                for (const Vertex& vertex : vertices)
                    hull.vertices.push_back(vertex.position);

                data = {};
                data.hasDecomposition = true;
                data.params = entryFor(i)->data.params;
                data.hulls.push_back(std::move(hull));
            }

            if (!outData.hasDecomposition)
            {
                outData.hasDecomposition = true;
                outData.params = data.params;
            }
            outData.hulls.insert(outData.hulls.end(),
                                 std::make_move_iterator(data.hulls.begin()),
                                 std::make_move_iterator(data.hulls.end()));
        }

        return outData.isValid();
    }

    std::vector<ConvexSidecarSubmesh> inspectConvexSidecar(const std::string& meshPath)
    {
        std::vector<ConvexSidecarSubmesh> result;

        // Most meshes have none: then the mesh need not be opened.
        const auto sidecarPath = ConvexDecompositionSidecar::sidecarPathForMesh(meshPath);
        if (!VirtualFileSystem::instance().exists(sidecarPath.string()))
            return result;

        const auto stream = MeshStreamResource::openStream(meshPath);
        if (!stream)
            return result;

        ConvexHullSource source(*stream, meshPath);
        for (const auto& entry : source.sidecarEntries())
        {
            const ConvexSidecarState state = source.sidecarState(entry.submeshIndex);
            if (state != ConvexSidecarState::None)
                result.push_back({entry.submeshIndex, static_cast<uint32_t>(entry.data.hulls.size()), state});
        }
        return result;
    }
}
