#include "print/Log.hpp"
#include "MeshSerializer.hpp"
#include "MeshIKChainWriter.hpp"
#include "resource/EndianUtils.hpp"
#include "resource/VertexQuantization.hpp"

#include <meshoptimizer.h>
#include <algorithm>

namespace
{
    void writeMatrix(std::ofstream& outFile, const glm::mat4& matrix)
    {
        for (int col = 0; col < 4; ++col)
        {
            for (int row = 0; row < 4; ++row)
            {
                resource::endian::writeLE<float>(outFile, matrix[col][row]);
            }
        }
    }
}

namespace types
{
    void MeshSerializer::writeLODLevel(std::ofstream& outFile, const LODMeshData& lodMesh) const
    {
        constexpr size_t verticesPerChunk = chunkSize / sizeof(resource::Vertex);

        resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(lodMesh.vertices.size()));

        for (size_t v = 0; v < lodMesh.vertices.size(); v += verticesPerChunk)
        {
            size_t chunkEnd = std::min(v + verticesPerChunk, lodMesh.vertices.size());

            for (size_t j = v; j < chunkEnd; ++j)
            {
                const auto& vertex = lodMesh.vertices[j];
                resource::endian::writeLE<float>(outFile, vertex.position.x);
                resource::endian::writeLE<float>(outFile, vertex.position.y);
                resource::endian::writeLE<float>(outFile, vertex.position.z);
                resource::endian::writeLE<float>(outFile, vertex.normal.x);
                resource::endian::writeLE<float>(outFile, vertex.normal.y);
                resource::endian::writeLE<float>(outFile, vertex.normal.z);
                resource::endian::writeLE<float>(outFile, vertex.texCoords.x);
                resource::endian::writeLE<float>(outFile, vertex.texCoords.y);
                resource::endian::writeLE<int32_t>(outFile, vertex.boneIndices.x);
                resource::endian::writeLE<int32_t>(outFile, vertex.boneIndices.y);
                resource::endian::writeLE<int32_t>(outFile, vertex.boneIndices.z);
                resource::endian::writeLE<int32_t>(outFile, vertex.boneIndices.w);
                resource::endian::writeLE<float>(outFile, vertex.boneWeights.x);
                resource::endian::writeLE<float>(outFile, vertex.boneWeights.y);
                resource::endian::writeLE<float>(outFile, vertex.boneWeights.z);
                resource::endian::writeLE<float>(outFile, vertex.boneWeights.w);
            }
        }

        resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(lodMesh.indices.size()));

        constexpr size_t indicesPerChunk = chunkSize / sizeof(uint32_t);
        for (size_t i = 0; i < lodMesh.indices.size(); i += indicesPerChunk)
        {
            size_t chunkEnd = std::min(i + indicesPerChunk, lodMesh.indices.size());
            std::vector<uint32_t> indexChunk(lodMesh.indices.begin() + i, lodMesh.indices.begin() + chunkEnd);
            resource::endian::writeVectorLE<uint32_t>(outFile, indexChunk);
        }
    }

    void MeshSerializer::writeLODLevelCompressed(std::ofstream& outFile, const LODMeshData& lodMesh) const
    {
        uint32_t vertexCount = static_cast<uint32_t>(lodMesh.vertices.size());
        resource::endian::writeLE<uint32_t>(outFile, vertexCount);

        // Compute and write AABB
        auto aabb = resource::quantization::computeAABB(lodMesh.vertices);
        resource::endian::writeLE<float>(outFile, aabb.min.x);
        resource::endian::writeLE<float>(outFile, aabb.min.y);
        resource::endian::writeLE<float>(outFile, aabb.min.z);
        resource::endian::writeLE<float>(outFile, aabb.max.x);
        resource::endian::writeLE<float>(outFile, aabb.max.y);
        resource::endian::writeLE<float>(outFile, aabb.max.z);

        // Quantize vertices
        auto compressed = resource::quantization::quantizeVertices(lodMesh.vertices, aabb);

        // Encode vertex buffer with meshoptimizer
        size_t vertexBufBound = meshopt_encodeVertexBufferBound(vertexCount, sizeof(resource::quantization::CompressedVertex));
        std::vector<unsigned char> vertexBlob(vertexBufBound);
        size_t vertexBlobSize = meshopt_encodeVertexBuffer(
            vertexBlob.data(), vertexBlob.size(),
            compressed.data(), vertexCount,
            sizeof(resource::quantization::CompressedVertex));

        resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(vertexBlobSize));
        outFile.write(reinterpret_cast<const char*>(vertexBlob.data()), vertexBlobSize);

        // Write index data
        uint32_t indexCount = static_cast<uint32_t>(lodMesh.indices.size());
        resource::endian::writeLE<uint32_t>(outFile, indexCount);

        // Encode index buffer with meshoptimizer
        size_t indexBufBound = meshopt_encodeIndexBufferBound(indexCount, vertexCount);
        std::vector<unsigned char> indexBlob(indexBufBound);
        size_t indexBlobSize = meshopt_encodeIndexBuffer(
            indexBlob.data(), indexBlob.size(),
            lodMesh.indices.data(), indexCount);

        resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(indexBlobSize));
        outFile.write(reinterpret_cast<const char*>(indexBlob.data()), indexBlobSize);
    }

    void MeshSerializer::writeMeshletData(std::ofstream& outFile,
                                          const std::array<MeshletBuildResult, resource::LOD_LEVEL_COUNT>& meshletResults) const
    {
        for (uint32_t lod = 0; lod < resource::LOD_LEVEL_COUNT; ++lod)
        {
            const auto& result = meshletResults[lod];
            resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(result.meshlets.size()));
            resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(result.meshletVertices.size()));
            resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(result.meshletPrimitives.size()));
        }

        for (uint32_t lod = 0; lod < resource::LOD_LEVEL_COUNT; ++lod)
        {
            for (const auto& meshlet : meshletResults[lod].meshlets)
            {
                resource::endian::writeLE<uint32_t>(outFile, meshlet.descriptor.vertexOffset);
                resource::endian::writeLE<uint32_t>(outFile, meshlet.descriptor.primitiveOffset);
                resource::endian::writeLE<uint8_t>(outFile, meshlet.descriptor.vertexCount);
                resource::endian::writeLE<uint8_t>(outFile, meshlet.descriptor.primitiveCount);
                resource::endian::writeLE<uint16_t>(outFile, 0); // padding

                resource::endian::writeLE<float>(outFile, meshlet.bounds.boundingSphere.x);
                resource::endian::writeLE<float>(outFile, meshlet.bounds.boundingSphere.y);
                resource::endian::writeLE<float>(outFile, meshlet.bounds.boundingSphere.z);
                resource::endian::writeLE<float>(outFile, meshlet.bounds.boundingSphere.w);
                resource::endian::writeLE<float>(outFile, meshlet.bounds.cone.x);
                resource::endian::writeLE<float>(outFile, meshlet.bounds.cone.y);
                resource::endian::writeLE<float>(outFile, meshlet.bounds.cone.z);
                resource::endian::writeLE<float>(outFile, meshlet.bounds.cone.w);
            }
        }

        for (uint32_t lod = 0; lod < resource::LOD_LEVEL_COUNT; ++lod)
        {
            for (uint32_t idx : meshletResults[lod].meshletVertices)
            {
                resource::endian::writeLE<uint32_t>(outFile, idx);
            }
        }

        for (uint32_t lod = 0; lod < resource::LOD_LEVEL_COUNT; ++lod)
        {
            for (uint32_t packed : meshletResults[lod].meshletPrimitives)
            {
                resource::endian::writeLE<uint32_t>(outFile, packed);
            }
        }
    }

    void MeshSerializer::writeConvexDecompositionData(std::ofstream& outFile,
                                                      const resource::ConvexDecompositionData& decomposition) const
    {
        resource::endian::writeLE<uint8_t>(outFile, decomposition.hasDecomposition ? 1 : 0);

        if (!decomposition.hasDecomposition)
        {
            return;
        }

        resource::endian::writeLE<uint32_t>(outFile, decomposition.params.maxConvexHulls);
        resource::endian::writeLE<uint32_t>(outFile, decomposition.params.resolution);
        resource::endian::writeLE<uint32_t>(outFile, decomposition.params.maxVerticesPerHull);
        resource::endian::writeLE<float>(outFile, decomposition.params.minVolumePercentError);
        resource::endian::writeLE<uint32_t>(outFile, decomposition.params.maxRecursionDepth);

        resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(decomposition.hulls.size()));

        for (const auto& hull : decomposition.hulls)
        {
            resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(hull.vertices.size()));
            for (const auto& v : hull.vertices)
            {
                resource::endian::writeLE<float>(outFile, v.x);
                resource::endian::writeLE<float>(outFile, v.y);
                resource::endian::writeLE<float>(outFile, v.z);
            }

            resource::endian::writeLE<uint32_t>(outFile, static_cast<uint32_t>(hull.indices.size()));
            for (uint32_t idx : hull.indices)
            {
                resource::endian::writeLE<uint32_t>(outFile, idx);
            }

            resource::endian::writeLE<float>(outFile, hull.center.x);
            resource::endian::writeLE<float>(outFile, hull.center.y);
            resource::endian::writeLE<float>(outFile, hull.center.z);
            resource::endian::writeLE<float>(outFile, hull.volume);
        }
    }

    void MeshSerializer::writeSkeletonData(std::ofstream& outFile, const ExtractedSkeleton& skeleton) const
    {
        resource::endian::writeLE<uint8_t>(outFile, skeleton.hasSkinning ? 1 : 0);

        if (!skeleton.hasSkinning)
        {
            // Static mesh (VK-1427): still emit a SOK2 socket block (usually empty at
            // import; authored later in the mesh preview window) so static meshes can
            // carry named sockets. Reuse the self-contained writeSocketData. Absence
            // would read as EOF, so this is also forward-safe for old readers.
            writeSocketData(outFile, skeleton.sockets);
            return;
        }

        uint32_t boneCount = static_cast<uint32_t>(skeleton.bones.size());
        resource::endian::writeLE<uint32_t>(outFile, boneCount);

        for (const auto& bone : skeleton.bones)
        {
            uint32_t nameLength = static_cast<uint32_t>(bone.name.length());
            resource::endian::writeLE<uint32_t>(outFile, nameLength);
            if (nameLength > 0)
            {
                outFile.write(bone.name.data(), nameLength);
            }

            resource::endian::writeLE<int32_t>(outFile, bone.parentIndex);
            writeMatrix(outFile, bone.offsetMatrix);
            writeMatrix(outFile, bone.preTransform);
        }

        for (const auto& matrix : skeleton.inverseBindPoses)
        {
            writeMatrix(outFile, matrix);
        }

        writeMatrix(outFile, skeleton.globalInverseTransform);

        // Write socket data after skeleton
        writeSocketData(outFile, skeleton.sockets);

        // Only a reimport has chains. Without the block the reader finds the end of the file: no chains.
        if (!skeleton.ikChains.empty())
            MeshIKChainWriter::writeChainBlock(outFile, skeleton.ikChains);

        vfLogDebug("Written full skeleton data: {} bones with hierarchy, {} sockets", boneCount, skeleton.sockets.size());
    }

    void MeshSerializer::writeSocketData(std::ofstream& outFile, const std::vector<animator::SocketDefinition>& sockets) const
    {
        // Versioned socket block (VK-1402): a magic sentinel + version precede the count so
        // older readers (which expect a raw count < 256) are not confused and newer readers
        // know a per-socket localRotation (w,x,y,z) follows the position. See
        // MeshStreamHandle::readSocketDefinitions for the matching read logic.
        constexpr uint32_t kSocketBlockMagic = 0x534F4B32;   // 'SOK2'
        constexpr uint32_t kSocketBlockVersion = 2;          // 2 = adds localRotation
        resource::endian::writeLE<uint32_t>(outFile, kSocketBlockMagic);
        resource::endian::writeLE<uint32_t>(outFile, kSocketBlockVersion);

        uint32_t socketCount = static_cast<uint32_t>(sockets.size());
        resource::endian::writeLE<uint32_t>(outFile, socketCount);

        for (const auto& socket : sockets)
        {
            // Socket name
            uint32_t nameLength = static_cast<uint32_t>(socket.name.length());
            resource::endian::writeLE<uint32_t>(outFile, nameLength);
            if (nameLength > 0)
            {
                outFile.write(socket.name.data(), nameLength);
            }

            // Target bone name
            uint32_t boneNameLength = static_cast<uint32_t>(socket.targetBoneName.length());
            resource::endian::writeLE<uint32_t>(outFile, boneNameLength);
            if (boneNameLength > 0)
            {
                outFile.write(socket.targetBoneName.data(), boneNameLength);
            }

            // Local position
            resource::endian::writeLE<float>(outFile, socket.localPosition.x);
            resource::endian::writeLE<float>(outFile, socket.localPosition.y);
            resource::endian::writeLE<float>(outFile, socket.localPosition.z);

            // Local rotation (w,x,y,z) — version 2+
            resource::endian::writeLE<float>(outFile, socket.localRotation.w);
            resource::endian::writeLE<float>(outFile, socket.localRotation.x);
            resource::endian::writeLE<float>(outFile, socket.localRotation.y);
            resource::endian::writeLE<float>(outFile, socket.localRotation.z);
        }
    }
}
