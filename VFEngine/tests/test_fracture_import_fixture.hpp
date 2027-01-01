#pragma once

// Shared by test_mesh_fracture_reimport (VK-1847) and test_mesh_fracturer (VK-1844): a project folder with one source
// model, its .vfMesh and its fractured version.

#include "test_import_fixture.hpp"

#include <asset/AssetMetadataSerializer.hpp>
#include <resource/MeshStreamHandle.hpp>
#include <resource/Types.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fracture_fixture
{
    namespace fs = std::filesystem;
    using Options = import_fixture::Options;

    // The source is called cube, whatever it holds: cube.obj by default.
    struct CubeProject : import_fixture::ImportFolder
    {
        fs::path source;

        explicit CubeProject(const char* name, std::string_view model = import_fixture::cubeObj,
                             const char* fileName = "cube.obj")
            : ImportFolder(name), source(dir / fileName)
        {
            put(fileName, model);
        }

        controllers::ImportResult import(const importConfig::ImportConfig& config) const
        {
            controllers::Import::setLocation(dir.string());
            return controllers::Import::importFiles({importConfig::ImportFiles(source.string(), config)});
        }

        controllers::ImportResult import(const Options& options) const
        {
            importConfig::ImportConfig config;
            config.customOptions = options;
            return import(config);
        }

        fs::path mesh() const { return dir / "cube.vfMesh"; }
        fs::path fractured() const { return dir / "cube_fractured.vfMesh"; }

        std::optional<asset::AssetMetadata> meta(const char* asset) const
        {
            return asset::AssetMetadataSerializer::load(asset::AssetMetadataSerializer::getMetaPath(dir / asset));
        }

        // What a plain Reimport replays.
        Options recorded() const
        {
            const auto metadata = meta("cube.vfMesh");
            REQUIRE(metadata.has_value());
            return metadata->importOptions;
        }
    };

    // The uint32 numMeshes field of the .vfMesh header (offset 13, see MeshFileLayout.hpp).
    inline uint32_t meshCount(const fs::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        REQUIRE(in.good());
        in.seekg(13, std::ios::beg);
        unsigned char b[4] = {};
        in.read(reinterpret_cast<char*>(b), 4);
        REQUIRE(in.gcount() == 4);
        return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
               (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
    }

    inline int32_t intOf(const Options& options, const char* key) { return std::get<int32_t>(options.at(key)); }

    struct Bounds
    {
        glm::vec3 min{(std::numeric_limits<float>::max)()};
        glm::vec3 max{std::numeric_limits<float>::lowest()};
    };

    // Of the drawn LOD0 geometry, every submesh moved by its offset (none: where the file has it).
    inline Bounds boundsOf(const fs::path& path, const std::vector<glm::vec3>& offsets = {})
    {
        const auto stream = resource::MeshStreamResource::openStream(path.string());
        REQUIRE(stream != nullptr);
        const uint32_t submeshes = stream->getHeader().numSubmeshes;
        REQUIRE((offsets.empty() || offsets.size() == submeshes));

        Bounds bounds;
        for (uint32_t i = 0; i < submeshes; ++i)
        {
            std::vector<resource::Vertex> vertices;
            std::vector<uint32_t> indices;
            REQUIRE(stream->readLODLevel(i, 0, vertices, indices));
            for (const uint32_t index : indices)
            {
                const glm::vec3 position = vertices.at(index).position + (offsets.empty() ? glm::vec3(0.0f) : offsets[i]);
                bounds.min = glm::min(bounds.min, position);
                bounds.max = glm::max(bounds.max, position);
            }
        }
        return bounds;
    }

    // The pieces where the unbroken mesh has them: each lies around its own centre, which the .vfmeta holds.
    inline Bounds boundsOfPieces(const CubeProject& project, const char* asset = "cube_fractured.vfMesh")
    {
        const auto metadata = project.meta(asset);
        REQUIRE(metadata.has_value());
        REQUIRE(metadata->fractureData.has_value());
        std::vector<glm::vec3> centres;
        for (const auto& fragment : metadata->fractureData->fragments)
            centres.push_back(fragment.centerOfMass);
        return boundsOf(project.dir / asset, centres);
    }

    inline void checkBounds(const Bounds& bounds, const glm::vec3& min, const glm::vec3& max)
    {
        for (int axis = 0; axis < 3; ++axis)
        {
            CAPTURE(axis);
            CHECK(bounds.min[axis] == doctest::Approx(min[axis]).epsilon(0.001));
            CHECK(bounds.max[axis] == doctest::Approx(max[axis]).epsilon(0.001));
        }
    }
}
