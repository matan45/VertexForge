#include "MeshStreamHandle.hpp"
#include "SharedReadStream.hpp"
#include "VertexQuantization.hpp"
#include "../print/Log.hpp"
#include "EndianUtils.hpp"
#include <meshoptimizer.h>
#include <filesystem>

namespace resource
{
    MeshStreamHandle::~MeshStreamHandle()
    {
        close();
    }

    MeshStreamHandle::MeshStreamHandle(MeshStreamHandle&& other) noexcept
        : file(std::move(other.file))
          , header(std::move(other.header))
          , filePath(std::move(other.filePath))
          , baseOffset(other.baseOffset)
          , hasMeshlets(other.hasMeshlets)
          , hasConvexHulls(other.hasConvexHulls)
          , hasSkeleton(other.hasSkeleton)
          , compressionFlags(other.compressionFlags)
          , hasSockets(other.hasSockets)
          , socketDataOffset(other.socketDataOffset)
          , hasIKChains(other.hasIKChains)
          , ikChainDataOffset(other.ikChainDataOffset)
    {
    }

    MeshStreamHandle& MeshStreamHandle::operator=(MeshStreamHandle&& other) noexcept
    {
        if (this != &other)
        {
            close();
            file = std::move(other.file);
            header = std::move(other.header);
            filePath = std::move(other.filePath);
            baseOffset = other.baseOffset;
            hasMeshlets = other.hasMeshlets;
            hasConvexHulls = other.hasConvexHulls;
            hasSkeleton = other.hasSkeleton;
            compressionFlags = other.compressionFlags;
            hasSockets = other.hasSockets;
            socketDataOffset = other.socketDataOffset;
            hasIKChains = other.hasIKChains;
            ikChainDataOffset = other.ikChainDataOffset;
        }
        return *this;
    }

    bool MeshStreamHandle::openStream(std::string_view path)
    {
        close();

        filePath = std::string(path);

        if (resource::VirtualFileSystem::instance().isArchiveMode())
        {
            auto region = resource::VirtualFileSystem::instance().openStream(filePath);
            if (region)
            {
                baseOffset = region->baseOffset;
                file = std::move(region->stream);
            }
            else
            {
                vfLogError("MeshStreamHandle: Failed to open mesh file from archive: {}", path);
                return false;
            }
        }
        else
        {
            // The renderer keeps this handle open for as long as the mesh is in the scene: a reimport must
            // still be able to replace the file (VK-1903).
            file = openSharedForRead(filePath);
        }

        if (!file)
        {
            vfLogError("MeshStreamHandle: Failed to open mesh file: {}", path);
            return false;
        }

        if (!parseHeader())
        {
            vfLogError("MeshStreamHandle: Failed to parse header: {}", path);
            close();
            return false;
        }

        return true;
    }

    void MeshStreamHandle::close()
    {
        if (file.is_open())
        {
            file.close();
        }
        header = MeshStreamHeader{};
        filePath.clear();
        baseOffset = 0;
    }

    std::streampos MeshStreamHandle::getSocketDataOffset()
    {
        // Valid for static meshes too (VK-1427): socketDataOffset is recorded by
        // detectSocketBlock() right after the skeleton (or the hasSkinning byte for a
        // static mesh), whether or not a socket block is actually present. The latter
        // case is the first-write offset used by MeshSocketWriter.
        if (socketDataOffset == std::streampos(0))
            return 0;
        return socketDataOffset;
    }

    std::streampos MeshStreamHandle::getIKChainDataOffset()
    {
        if (!hasSkeleton || ikChainDataOffset == std::streampos(0))
            return 0;
        return ikChainDataOffset;
    }

    bool MeshStreamHandle::readLODLevel(uint32_t submeshIdx, uint32_t lodLevel,
                                        std::vector<Vertex>& outVertices,
                                        std::vector<uint32_t>& outIndices)
    {
        uint32_t vertexCount = 0;
        uint32_t indexCount = 0;
        quantization::QuantizationAABB aabb;
        std::vector<unsigned char> vertexBlob;
        std::vector<unsigned char> indexBlob;
        bool compressed = false;
        {
            // Only while the stream is read: the main thread waits here for its meshlets while a streaming thread
            // decodes a LOD.
            std::lock_guard<std::mutex> lock(fileMutex);

            if (!file.is_open())
            {
                vfLogError("MeshStreamHandle: File not open");
                return false;
            }

            if (submeshIdx >= header.numSubmeshes)
            {
                vfLogError("MeshStreamHandle: Invalid submesh index {} (max {})",
                           submeshIdx, header.numSubmeshes);
                return false;
            }

            if (lodLevel >= LOD_LEVEL_COUNT)
            {
                vfLogError("MeshStreamHandle: Invalid LOD level {}", lodLevel);
                return false;
            }

            const auto& lodInfo = header.submeshes[submeshIdx].lods[lodLevel];

            if (!seekTo(lodInfo.fileOffset))
            {
                vfLogError("MeshStreamHandle: Failed to seek to LOD {} of submesh {}",
                           lodLevel, submeshIdx);
                return false;
            }

            vertexCount = endian::readLE<uint32_t>(file);
            if (vertexCount != lodInfo.vertexCount)
            {
                vfLogError("MeshStreamHandle: Vertex count mismatch at LOD {} of submesh {}",
                           lodLevel, submeshIdx);
                return false;
            }

            compressed = compressionFlags != 0;
            if (compressed)
            {
                aabb.min.x = endian::readLE<float>(file);
                aabb.min.y = endian::readLE<float>(file);
                aabb.min.z = endian::readLE<float>(file);
                aabb.max.x = endian::readLE<float>(file);
                aabb.max.y = endian::readLE<float>(file);
                aabb.max.z = endian::readLE<float>(file);

                vertexBlob.resize(endian::readLE<uint32_t>(file));
                file.read(reinterpret_cast<char*>(vertexBlob.data()), static_cast<std::streamsize>(vertexBlob.size()));

                indexCount = endian::readLE<uint32_t>(file);
                indexBlob.resize(endian::readLE<uint32_t>(file));
                file.read(reinterpret_cast<char*>(indexBlob.data()), static_cast<std::streamsize>(indexBlob.size()));
            }
            else
            {
                // Uncompressed path (legacy)
                outVertices.resize(vertexCount);
                for (uint32_t v = 0; v < vertexCount; ++v)
                {
                    outVertices[v].position.x = endian::readLE<float>(file);
                    outVertices[v].position.y = endian::readLE<float>(file);
                    outVertices[v].position.z = endian::readLE<float>(file);
                    outVertices[v].normal.x = endian::readLE<float>(file);
                    outVertices[v].normal.y = endian::readLE<float>(file);
                    outVertices[v].normal.z = endian::readLE<float>(file);
                    outVertices[v].texCoords.x = endian::readLE<float>(file);
                    outVertices[v].texCoords.y = endian::readLE<float>(file);
                    outVertices[v].boneIndices.x = endian::readLE<int32_t>(file);
                    outVertices[v].boneIndices.y = endian::readLE<int32_t>(file);
                    outVertices[v].boneIndices.z = endian::readLE<int32_t>(file);
                    outVertices[v].boneIndices.w = endian::readLE<int32_t>(file);
                    outVertices[v].boneWeights.x = endian::readLE<float>(file);
                    outVertices[v].boneWeights.y = endian::readLE<float>(file);
                    outVertices[v].boneWeights.z = endian::readLE<float>(file);
                    outVertices[v].boneWeights.w = endian::readLE<float>(file);
                }

                indexCount = endian::readLE<uint32_t>(file);
                endian::readVectorLE<uint32_t>(file, outIndices, indexCount);
            }

            if (file.fail())
            {
                vfLogError("MeshStreamHandle: Failed to read LOD {} submesh {}",
                           lodLevel, submeshIdx);
                return false;
            }
        }

        if (!compressed)
            return true;

        std::vector<quantization::CompressedVertex> compressedVerts(vertexCount);
        if (meshopt_decodeVertexBuffer(compressedVerts.data(), vertexCount, sizeof(quantization::CompressedVertex),
                                       vertexBlob.data(), vertexBlob.size()) != 0)
        {
            vfLogError("MeshStreamHandle: meshopt_decodeVertexBuffer failed for LOD {} submesh {}",
                       lodLevel, submeshIdx);
            return false;
        }
        quantization::dequantizeVertices(compressedVerts.data(), vertexCount, aabb, outVertices);

        outIndices.resize(indexCount);
        if (meshopt_decodeIndexBuffer(outIndices.data(), indexCount, indexBlob.data(), indexBlob.size()) != 0)
        {
            vfLogError("MeshStreamHandle: meshopt_decodeIndexBuffer failed for LOD {} submesh {}",
                       lodLevel, submeshIdx);
            return false;
        }
        return true;
    }

    bool MeshStreamHandle::seekTo(std::streamoff offset)
    {
        file.clear(); // an earlier read that failed must not fail this one
        file.seekg(baseOffset + offset);
        return !file.fail();
    }

    std::unique_ptr<MeshStreamHandle> MeshStreamResource::openStream(std::string_view path)
    {
        auto handle = std::make_unique<MeshStreamHandle>();
        if (!handle->openStream(path))
        {
            return nullptr;
        }
        return handle;
    }

    MeshesData MeshStreamResource::loadAll(std::string_view path)
    {
        MeshesData result;

        auto stream = openStream(path);
        if (!stream)
        {
            return result;
        }

        const auto& header = stream->getHeader();
        result.headerFileType = header.headerFileType;
        result.version = header.version;
        result.numberOfMeshes = header.numSubmeshes;
        result.meshes.resize(header.numSubmeshes);

        for (uint32_t i = 0; i < header.numSubmeshes; ++i)
        {
            auto& meshData = result.meshes[i];
            meshData.name = header.submeshes[i].name;
            meshData.lodLevels.resize(LOD_LEVEL_COUNT);

            for (uint32_t lod = 0; lod < LOD_LEVEL_COUNT; ++lod)
            {
                if (!stream->readLODLevel(i, lod,
                                          meshData.lodLevels[lod].vertices,
                                          meshData.lodLevels[lod].indices))
                {
                    vfLogError("MeshStreamResource: Failed to read LOD {} of submesh {} from {}",
                               lod, i, path);
                    return MeshesData{};
                }
            }
        }

        // Read skeleton data (v0.0.7+)
        if (stream->hasSkeletonData())
        {
            if (!stream->readSkeleton(result.skeleton))
            {
                vfLogError("MeshStreamResource: Failed to read skeleton from {}", path);
                return MeshesData{};
            }
        }
        else if (stream->hasSocketData())
        {
            // Static mesh with named sockets but no skeleton (VK-1427): read the SOK2
            // block into result.skeleton.sockets so the unified socket accessor works.
            if (!stream->readSockets(result.skeleton))
            {
                vfLogError("MeshStreamResource: Failed to read static sockets from {}", path);
                return MeshesData{};
            }
        }

        return result;
    }
}
