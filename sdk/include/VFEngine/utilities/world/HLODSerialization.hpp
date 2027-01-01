#pragma once

// Compiled by the Serialization DLL (not the World DLL) — see premake5.lua removefiles in World project
#include "../serialization/SerializationExport.hpp"
#include "HLODTypes.hpp"
#include "../resource/MeshletTypes.hpp"
#include "../resource/Types.hpp"
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace world
{
    static constexpr std::array<char, 4> HLOD_MAGIC = {'V', 'F', 'H', 'L'};
    static constexpr uint32_t HLOD_FORMAT_VERSION = 2; // 2: the meshlets as a .vfMesh has them, with bounds (VK-1955)
    static constexpr size_t HLOD_HEADER_SIZE = 64;
    static constexpr uint32_t HLOD_LOD_LEVELS = resource::LOD_LEVEL_COUNT;

    struct HLODFileHeader
    {
        std::array<char, 4> magic = {'V', 'F', 'H', 'L'};
        uint32_t version = HLOD_FORMAT_VERSION;
        uint8_t tier = 0;
        uint8_t cellSize = 1;
        uint16_t reserved0 = 0;
        int32_t cellX = 0;
        int32_t cellZ = 0;
        float aabbMinX = 0.0f, aabbMinY = 0.0f, aabbMinZ = 0.0f;
        float aabbMaxX = 0.0f, aabbMaxY = 0.0f, aabbMaxZ = 0.0f;
        uint32_t submeshCount = 0;
        uint32_t totalVertexCount = 0;
        uint32_t totalIndexCount = 0;
        uint32_t lodLevelCount = HLOD_LOD_LEVELS;
        uint32_t reserved1 = 0;
    };

    struct HLODSubmeshLOD
    {
        uint32_t vertexOffset = 0;
        uint32_t vertexCount = 0;
        uint32_t indexOffset = 0;
        uint32_t indexCount = 0;
    };

    struct HLODSubmeshInfo
    {
        std::string materialPath;
        std::array<HLODSubmeshLOD, HLOD_LOD_LEVELS> lods;
        resource::SubmeshMeshletData meshlets; // of all LODs; the GPU-driven renderer draws nothing without them
    };

    struct HLODFileData
    {
        HLODFileHeader header;
        std::vector<HLODSubmeshInfo> submeshes;
        std::vector<resource::Vertex> vertices;
        std::vector<uint32_t> indices;

        // What a proxy of this bake takes in the renderer's geometry buffers.
        [[nodiscard]] uint64_t geometryBytes() const
        {
            uint64_t bytes = vertices.size() * sizeof(resource::Vertex) + indices.size() * sizeof(uint32_t);
            for (const HLODSubmeshInfo& submesh : submeshes)
            {
                bytes += submesh.meshlets.meshlets.size() * sizeof(resource::Meshlet);
                bytes += submesh.meshlets.meshletVertices.size() * sizeof(uint32_t);
                bytes += submesh.meshlets.meshletPrimitives.size() * sizeof(uint32_t);
            }
            return bytes;
        }
    };

    class VF_SERIALIZATION_API HLODSerialization
    {
    public:
        static bool save(const std::string& filePath, const HLODFileData& data);

        // Reads through the serialization file-access bridge, so a packed .vfHLOD inside a
        // .vfpak resolves exactly like a loose file.
        static bool load(const std::string& filePath, HLODFileData& outData);
        static bool readHeader(const std::string& filePath, HLODFileHeader& outHeader);

        // Same parse, over bytes the caller already holds. sourceLabel only names the buffer
        // in error logs.
        static bool loadFromMemory(std::span<const uint8_t> bytes, HLODFileData& outData,
                                   std::string_view sourceLabel = {});
        static bool parseHeader(std::span<const uint8_t> bytes, HLODFileHeader& outHeader);
    };

} // namespace world
