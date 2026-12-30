#include "MeshFracturer.hpp"

#include "FractureOptions.hpp"
#include "FractureProcessor.hpp"
#include "FracturedMeshPath.hpp"
#include "FracturedMeshWriter.hpp"
#include "ImportFileScope.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include "resource/MeshStreamHandle.hpp"
#include "string/StringUtil.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace types
{
    namespace
    {
        namespace fs = std::filesystem;

        constexpr float readShare = 0.05f;
        constexpr float fractureShare = 0.65f; // the rest is writing the pieces

        // Whether the asset was imported from a source file of its own name: what a Reimport needs.
        bool hasOwnSource(const asset::AssetMetadata& metadata, const fs::path& assetPath)
        {
            return !metadata.importSourcePath.empty() &&
                StringUtil::toLower(fs::path(metadata.importSourcePath).stem().string()) ==
                    StringUtil::toLower(assetPath.stem().string());
        }

        // The file is closed again before the fracture, which can take a minute: an open mesh blocks a reimport.
        resource::MeshData readFractureInput(const fs::path& meshPath)
        {
            const auto stream = resource::MeshStreamResource::openStream(meshPath.string());
            if (!stream)
                throw std::runtime_error("cannot read '" + meshPath.string() + "'");

            resource::LODLevel merged;
            const uint32_t submeshCount = stream->getHeader().numSubmeshes;
            for (uint32_t i = 0; i < submeshCount; ++i)
            {
                throwIfImportCancelled();
                std::vector<resource::Vertex> vertices;
                std::vector<uint32_t> indices;
                if (!stream->readLODLevel(i, 0, vertices, indices))
                {
                    throw std::runtime_error("cannot read the geometry of submesh " + std::to_string(i) + " of '" +
                                             meshPath.string() + "'");
                }
                if (merged.vertices.size() + vertices.size() > (std::numeric_limits<uint32_t>::max)())
                    throw std::runtime_error("'" + meshPath.string() + "' has too many vertices to fracture");

                const uint32_t baseVertex = static_cast<uint32_t>(merged.vertices.size());
                merged.vertices.insert(merged.vertices.end(), vertices.begin(), vertices.end());
                merged.indices.reserve(merged.indices.size() + indices.size());
                for (const uint32_t index : indices)
                    merged.indices.push_back(baseVertex + index);
            }

            if (merged.vertices.size() < 4 || merged.indices.size() < 12)
                throw std::runtime_error("the mesh has fewer than 4 triangles");

            resource::MeshData input;
            input.name = meshPath.stem().string();
            input.lodLevels.push_back(std::move(merged));
            return input;
        }

        // <mesh>_fractured.vfMesh may be replaced only when it is a fractured version of this mesh.
        void requireReplaceable(const fs::path& target)
        {
            std::error_code ec;
            if (!fs::exists(target, ec))
                return;

            const fs::path metaPath = asset::AssetMetadataSerializer::getMetaPath(target);
            if (const auto existing = asset::AssetMetadataSerializer::load(metaPath))
            {
                if (hasOwnSource(*existing, target) ||
                    (!existing->importSourcePath.empty() && !existing->fractureData))
                {
                    throw std::runtime_error("'" + target.string() + "' is an asset of its own, imported from '" +
                                             existing->importSourcePath + "'; rename the mesh first");
                }
            }
            else if (!asset::AssetMetadataSerializer::mayCreate(metaPath))
            {
                throw std::runtime_error("'" + metaPath.string() + "' cannot be read, and with a new one every "
                                         "reference to '" + target.filename().string() + "' would break");
            }
        }

        void recordOptions(const fs::path& meshPath, const OptionValues& options)
        {
            const fs::path metaPath = asset::AssetMetadataSerializer::getMetaPath(meshPath);
            auto metadata = asset::AssetMetadataSerializer::load(metaPath);
            if (!metadata || !hasOwnSource(*metadata, meshPath))
                return;

            // formatVersion stays: an older one tells the content browser that the other options are unknown.
            for (const auto& [key, value] : options)
                metadata->importOptions[key] = value;
            if (!asset::AssetMetadataSerializer::save(*metadata, metaPath))
                throw std::runtime_error("cannot write '" + metaPath.string() + "'");
        }
    }

    fs::path fractureMeshFile(const fs::path& meshPath, OptionValues options,
                              const MeshProgressCallback& progressCallback)
    {
        throwIfImportCancelled();

        const auto metadata =
            asset::AssetMetadataSerializer::load(asset::AssetMetadataSerializer::getMetaPath(meshPath));
        if (metadata && metadata->fractureData && !hasOwnSource(*metadata, meshPath))
            throw std::runtime_error("'" + meshPath.filename().string() + "' is a fractured mesh itself");

        const fs::path target = fracturedMeshPathFor(meshPath);
        requireReplaceable(target);

        std::erase_if(options, [](const auto& option) { return !option.first.starts_with("fracture"); });
        options["generateFractureData"] = true;
        importConfig::FractureImportConfig config;
        resolveFractureOptions(options, config);

        const resource::MeshData input = readFractureInput(meshPath);
        if (progressCallback) progressCallback(readShare);

        FractureProcessor::Result fracture = FractureProcessor::process(
            input, config,
            [&progressCallback](float progress, std::string_view)
            {
                if (progressCallback) progressCallback(readShare + progress * fractureShare);
            },
            importCancelFlag());
        throwIfImportCancelled();
        if (!fracture.success)
            throw std::runtime_error("the fracture failed (" + fracture.errorMessage + ")");

        writeFracturedMesh(target, std::move(fracture),
                           [&progressCallback](float progress)
                           {
                               constexpr float written = readShare + fractureShare;
                               if (progressCallback) progressCallback(written + progress * (1.0f - written));
                           });

        // Waits for the new pieces like their own .vfmeta: a run that fails changes neither file.
        afterOutputCommitted(target, [meshPath, options = std::move(options)] { recordOptions(meshPath, options); });
        return target;
    }
}
