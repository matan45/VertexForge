#include "FracturedMeshWriter.hpp"

#include "ImportFileScope.hpp"
#include "MeshAuthoredData.hpp"
#include "MeshFileLayout.hpp"
#include "MeshLODGenerator.hpp"
#include "MeshSerializer.hpp"
#include "asset/AssetDatabase.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include "destruction/VoronoiFracture.hpp"
#include "print/Log.hpp"
#include "resource/EndianUtils.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace types
{
    void writeFracturedMesh(const std::filesystem::path& target, FractureProcessor::Result fracture,
                            const MeshProgressCallback& progressCallback)
    {
        // VK-1868: the header, the convex hulls and the .vfmeta all count these fragments, so none may be
        // skipped below.
        if (!std::ranges::all_of(fracture.fragmentMeshes.meshes, destruction::VoronoiFracture::hasUsableGeometry))
            throw std::runtime_error("a fragment has no geometry");

        ExtractedSkeleton noBones;
        keepAuthoredData(target, noBones);
        resource::AtomicFileWriter writer = openOutput(target);
        std::ofstream& outFile = writer.stream();

        MeshSerializer serializer;
        MeshLODGenerator lodGen;
        const uint32_t numFragments = static_cast<uint32_t>(fracture.fragmentMeshes.meshes.size());
        meshlayout::writeFileHeader(outFile, numFragments);

        for (uint32_t i = 0; i < numFragments; ++i)
        {
            throwIfImportCancelled();
            const auto& fragMesh = fracture.fragmentMeshes.meshes[i];
            std::string fragName = fragMesh.name.empty() ? "fragment_" + std::to_string(i) : fragMesh.name;
            uint32_t nameLen = static_cast<uint32_t>(fragName.size());
            resource::endian::writeLE<uint32_t>(outFile, nameLen);
            if (nameLen > 0) outFile.write(fragName.data(), nameLen);
            resource::endian::writeLE<uint32_t>(outFile, resource::LOD_LEVEL_COUNT);

            LODMeshData fragLod0;
            fragLod0.vertices = fragMesh.lodLevels[0].vertices;
            fragLod0.indices = fragMesh.lodLevels[0].indices;
            auto lodLevels = lodGen.generateLODLevels(fragLod0);

            for (uint32_t lod = 0; lod < resource::LOD_LEVEL_COUNT; ++lod)
                serializer.writeLODLevelCompressed(outFile, lodLevels[lod]);

            std::array<MeshletBuildResult, resource::LOD_LEVEL_COUNT> meshletResults;
            for (uint32_t lod = 0; lod < resource::LOD_LEVEL_COUNT; ++lod)
                meshletResults[lod] = lodGen.buildMeshletsForLOD(lodLevels[lod]);
            serializer.writeMeshletData(outFile, meshletResults);

            const auto& convexData = (i < fracture.fragmentConvexHulls.size())
                ? fracture.fragmentConvexHulls[i]
                : resource::ConvexDecompositionData{};
            serializer.writeConvexDecompositionData(outFile, convexData);

            if (progressCallback)
                progressCallback(static_cast<float>(i + 1) / static_cast<float>(numFragments));
        }

        serializer.writeSkeletonData(outFile, noBones);
        finishOutput(std::move(writer));

        // The fragments the sidecar describes must be the ones in the file, so it waits for the new mesh.
        //
        // VK-1847: keep the GUID on a reimport, or every reference to this asset breaks. A sidecar
        // without a valid GUID (all of them, before VK-1847) does not load, and the next AssetRef to
        // the file replaced it with a fresh one that had lost fractureData.
        afterOutputCommitted(target, [target, fractureData = std::move(fracture.metadata)]
        {
            const auto metaPath = asset::AssetMetadataSerializer::getMetaPath(target);
            asset::AssetMetadata meta;
            if (auto existing = asset::AssetMetadataSerializer::load(metaPath))
                meta = std::move(*existing);
            else if (asset::AssetMetadataSerializer::mayCreate(metaPath))
                meta.guid = asset::AssetDatabase::instance().guidForNewMeta(target.string());
            else
                throw std::runtime_error("cannot read '" + metaPath.string() + "'");
            meta.type = resource::AssetType::Mesh;
            meta.formatVersion = asset::AssetMetadata::kCurrentFormatVersion;
            meta.fractureData = fractureData;
            if (!asset::AssetMetadataSerializer::save(meta, metaPath))
                throw std::runtime_error("cannot write '" + metaPath.string() + "'");
        });

        vfLogInfo("Fractured mesh saved: {} ({} fragments)", target.string(), numFragments);
    }
}
