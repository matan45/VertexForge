#include "HLODGenerator.hpp"
#include "WorldSectorSerialization.hpp"
#include "../resource/MeshStreamHandle.hpp"
#include "../resource/MeshletTypes.hpp"
#include "../print/Log.hpp"
#include <meshoptimizer.h>
#include <nlohmann/json.hpp>
#include <glm/glm.hpp>
#include <cfloat>
#include <cmath>
#include <exception>
#include <filesystem>
#include <iterator>

namespace world
{
    using json = nlohmann::json;

    namespace
    {
        // Unchanged when it lies outside the project, as services::toProjectRelativePath leaves it.
        std::string relativeToProject(const std::string& path, const std::string& projectRoot)
        {
            namespace fs = std::filesystem;
            if (path.empty() || projectRoot.empty())
                return path;

            std::error_code ec;
            const fs::path relative = fs::relative(fs::path(path), fs::path(projectRoot), ec);
            if (ec || relative.empty() || *relative.begin() == "..")
                return path;
            return relative.generic_string();
        }

        // Laid out as in a .vfMesh: the offsets in a meshlet count from the start of its LOD.
        void appendMeshlets(const std::vector<resource::Vertex>& vertices, const std::vector<uint32_t>& indices,
                            resource::LODMeshletInfo& lod, resource::SubmeshMeshletData& out)
        {
            const size_t maxMeshlets = meshopt_buildMeshletsBound(indices.size(), resource::MAX_MESHLET_VERTICES,
                                                                  resource::MAX_MESHLET_PRIMITIVES);
            std::vector<meshopt_Meshlet> built(maxMeshlets);
            std::vector<unsigned int> builtVertices(maxMeshlets * resource::MAX_MESHLET_VERTICES);
            std::vector<unsigned char> builtTriangles(maxMeshlets * resource::MAX_MESHLET_PRIMITIVES * 3);
            const auto* positions = reinterpret_cast<const float*>(vertices.data());

            built.resize(meshopt_buildMeshlets(built.data(), builtVertices.data(), builtTriangles.data(),
                                               indices.data(), indices.size(),
                                               positions, vertices.size(), sizeof(resource::Vertex),
                                               resource::MAX_MESHLET_VERTICES, resource::MAX_MESHLET_PRIMITIVES, 0.0f));

            lod.meshletOffset = static_cast<uint32_t>(out.meshlets.size());
            lod.vertexDataOffset = static_cast<uint32_t>(out.meshletVertices.size());
            lod.primitiveDataOffset = static_cast<uint32_t>(out.meshletPrimitives.size());
            for (const meshopt_Meshlet& source : built)
            {
                const unsigned int* meshletVertices = &builtVertices[source.vertex_offset];
                const unsigned char* triangles = &builtTriangles[source.triangle_offset];
                const meshopt_Bounds bounds = meshopt_computeMeshletBounds(
                    meshletVertices, triangles, source.triangle_count, positions, vertices.size(), sizeof(resource::Vertex));

                resource::Meshlet& meshlet = out.meshlets.emplace_back();
                meshlet.descriptor.vertexOffset = static_cast<uint32_t>(out.meshletVertices.size()) - lod.vertexDataOffset;
                meshlet.descriptor.primitiveOffset =
                    static_cast<uint32_t>(out.meshletPrimitives.size()) - lod.primitiveDataOffset;
                meshlet.descriptor.vertexCount = static_cast<uint8_t>(source.vertex_count);
                meshlet.descriptor.primitiveCount = static_cast<uint8_t>(source.triangle_count);
                meshlet.bounds.boundingSphere =
                    glm::vec4(bounds.center[0], bounds.center[1], bounds.center[2], bounds.radius);
                meshlet.bounds.cone = glm::vec4(bounds.cone_axis[0], bounds.cone_axis[1], bounds.cone_axis[2],
                                                bounds.cone_cutoff);

                out.meshletVertices.insert(out.meshletVertices.end(), meshletVertices,
                                           meshletVertices + source.vertex_count);
                for (const unsigned char* t = triangles; t != triangles + source.triangle_count * 3; t += 3)
                    out.meshletPrimitives.push_back(uint32_t{t[0]} | uint32_t{t[1]} << 8 | uint32_t{t[2]} << 16);
            }
            lod.meshletCount = static_cast<uint32_t>(out.meshlets.size()) - lod.meshletOffset;
            lod.vertexDataCount = static_cast<uint32_t>(out.meshletVertices.size()) - lod.vertexDataOffset;
            lod.primitiveDataCount = static_cast<uint32_t>(out.meshletPrimitives.size()) - lod.primitiveDataOffset;
        }
    }

    void HLODGenerator::mergeSource(const HLODSourceMesh& source,
                                    const std::string& projectRoot,
                                    std::unordered_map<std::string, MergedSubmesh>& materialGroups)
    {
        const std::string& meshPath = source.mesh.resolve();
        resource::MeshStreamHandle meshHandle;
        if (meshPath.empty() || !meshHandle.openStream(meshPath))
        {
            vfLogWarning("HLODGenerator: a mesh is left out because it cannot be read: {}",
                         meshPath.empty() ? source.mesh.toHexString() : meshPath);
            return;
        }

        const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(source.transform)));
        const auto& meshHeader = meshHandle.getHeader();

        for (uint32_t si = 0; si < meshHeader.numSubmeshes; ++si)
        {
            if (source.submeshIndex >= 0 && static_cast<uint32_t>(source.submeshIndex) != si)
                continue;

            std::vector<resource::Vertex> vertices;
            std::vector<uint32_t> indices;

            if (!meshHandle.readLODLevel(si, 0, vertices, indices))
                continue;

            if (vertices.empty() || indices.empty())
                continue;

            for (auto& v : vertices)
            {
                v.position = glm::vec3(source.transform * glm::vec4(v.position, 1.0f));

                // A scale of 0 on one axis leaves no normal to transform.
                const glm::vec3 normal = normalMatrix * v.normal;
                const float length = glm::length(normal);
                v.normal = std::isfinite(length) && length > 0.0f ? normal / length : glm::vec3(0.0f, 1.0f, 0.0f);

                // Zero out bone data for proxy meshes
                v.boneIndices = glm::ivec4(-1);
                v.boneWeights = glm::vec4(0.0f);
            }

            const auto ownMaterial = source.submeshMaterials.find(meshHeader.submeshes[si].name);
            const asset::AssetRef& material =
                ownMaterial != source.submeshMaterials.end() ? ownMaterial->second : source.defaultMaterial;

            const auto [entry, isNew] = materialGroups.try_emplace(material.toHexString());
            MergedSubmesh& group = entry->second;
            if (isNew)
                group.materialPath = relativeToProject(material.resolve(), projectRoot); // empty: no material

            const auto baseVertex = static_cast<uint32_t>(group.vertices.size());
            group.vertices.insert(group.vertices.end(), vertices.begin(), vertices.end());
            for (const uint32_t idx : indices)
                group.indices.push_back(baseVertex + idx);
        }
    }

    void HLODGenerator::simplifySubmesh(std::vector<resource::Vertex>& vertices,
                                         std::vector<uint32_t>& indices,
                                         float targetRatio)
    {
        if (indices.empty() || vertices.empty() || targetRatio >= 1.0f)
            return;

        size_t targetIndexCount = static_cast<size_t>(indices.size() * targetRatio);
        targetIndexCount = std::max(targetIndexCount, static_cast<size_t>(3));
        targetIndexCount = (targetIndexCount / 3) * 3;

        std::vector<uint32_t> simplified(indices.size());
        size_t actualCount = meshopt_simplifySloppy(
            simplified.data(),
            indices.data(),
            indices.size(),
            reinterpret_cast<const float*>(vertices.data()),
            vertices.size(),
            sizeof(resource::Vertex),
            targetIndexCount,
            FLT_MAX,
            nullptr
        );

        // So few triangles are wanted that nothing would be left of the shape, as for a sector with one box in it.
        if (actualCount == 0)
            return;

        simplified.resize(actualCount);

        meshopt_optimizeVertexCache(
            simplified.data(),
            simplified.data(),
            simplified.size(),
            vertices.size()
        );

        // Compact: remove unreferenced vertices
        std::vector<uint32_t> remap(vertices.size(), UINT32_MAX);
        uint32_t newCount = 0;
        for (uint32_t idx : simplified)
        {
            if (remap[idx] == UINT32_MAX)
                remap[idx] = newCount++;
        }

        std::vector<resource::Vertex> compactVerts(newCount);
        for (size_t i = 0; i < vertices.size(); ++i)
        {
            if (remap[i] != UINT32_MAX)
                compactVerts[remap[i]] = vertices[i];
        }

        for (auto& idx : simplified)
            idx = remap[idx];

        vertices = std::move(compactVerts);
        indices = std::move(simplified);
    }

    bool HLODGenerator::buildHLODFileData(const HLODCellCoord& cellCoord,
                                           const HLODTierConfig& tierConfig,
                                           std::unordered_map<std::string, MergedSubmesh>& materialGroups,
                                           HLODFileData& outData)
    {
        static constexpr std::array<float, HLOD_LOD_LEVELS> proxyLODRatios = {1.0f, 0.5f, 0.25f, 0.125f};

        outData = {};
        outData.header.magic = HLOD_MAGIC;
        outData.header.version = HLOD_FORMAT_VERSION;
        outData.header.tier = cellCoord.tier;
        outData.header.cellSize = tierConfig.cellSize;
        outData.header.cellX = cellCoord.x;
        outData.header.cellZ = cellCoord.z;
        outData.header.lodLevelCount = HLOD_LOD_LEVELS;

        glm::vec3 globalMin(FLT_MAX);
        glm::vec3 globalMax(-FLT_MAX);

        uint32_t totalVertexOffset = 0;
        uint32_t totalIndexOffset = 0;

        for (auto& [materialGuid, group] : materialGroups)
        {
            if (group.vertices.empty() || group.indices.empty())
                continue;

            // Simplify the merged group to the tier's target ratio (this becomes proxy LOD0)
            simplifySubmesh(group.vertices, group.indices, tierConfig.simplificationRatio);

            if (group.indices.empty())
                continue;

            HLODSubmeshInfo submeshInfo;
            submeshInfo.materialPath = group.materialPath;

            // Generate 4 LOD levels from the proxy LOD0
            auto proxyLOD0Verts = group.vertices;
            auto proxyLOD0Indices = group.indices;

            for (uint32_t lod = 0; lod < HLOD_LOD_LEVELS; ++lod)
            {
                auto lodVerts = proxyLOD0Verts;
                auto lodIndices = proxyLOD0Indices;

                if (proxyLODRatios[lod] < 1.0f)
                {
                    simplifySubmesh(lodVerts, lodIndices, proxyLODRatios[lod]);
                }

                appendMeshlets(lodVerts, lodIndices, submeshInfo.meshlets.lodLevels[lod], submeshInfo.meshlets);

                // Record LOD info
                submeshInfo.lods[lod].vertexOffset = totalVertexOffset;
                submeshInfo.lods[lod].vertexCount = static_cast<uint32_t>(lodVerts.size());
                submeshInfo.lods[lod].indexOffset = totalIndexOffset;
                submeshInfo.lods[lod].indexCount = static_cast<uint32_t>(lodIndices.size());

                // Append data
                outData.vertices.insert(outData.vertices.end(), lodVerts.begin(), lodVerts.end());
                outData.indices.insert(outData.indices.end(), lodIndices.begin(), lodIndices.end());

                totalVertexOffset += static_cast<uint32_t>(lodVerts.size());
                totalIndexOffset += static_cast<uint32_t>(lodIndices.size());

                // Update bounds from LOD0 only
                if (lod == 0)
                {
                    for (const auto& v : lodVerts)
                    {
                        globalMin = glm::min(globalMin, v.position);
                        globalMax = glm::max(globalMax, v.position);
                    }
                }
            }

            outData.submeshes.push_back(std::move(submeshInfo));
        }

        outData.header.submeshCount = static_cast<uint32_t>(outData.submeshes.size());
        outData.header.totalVertexCount = totalVertexOffset;
        outData.header.totalIndexCount = totalIndexOffset;
        outData.header.aabbMinX = globalMin.x;
        outData.header.aabbMinY = globalMin.y;
        outData.header.aabbMinZ = globalMin.z;
        outData.header.aabbMaxX = globalMax.x;
        outData.header.aabbMaxY = globalMax.y;
        outData.header.aabbMaxZ = globalMax.z;

        return outData.header.submeshCount > 0;
    }

    HLODBakeResult HLODGenerator::generateForCell(const HLODCellCoord& cellCoord,
                                                  const std::vector<std::string>& sectorFilePaths,
                                                  const std::string& projectRoot,
                                                  const HLODTierConfig& tierConfig,
                                                  const std::string& outputFilePath)
    {
        try
        {
            return bakeCell(cellCoord, sectorFilePaths, projectRoot, tierConfig, outputFilePath);
        }
        catch (const std::exception& e)
        {
            vfLogError("HLODGenerator: cell [{},{},T{}] could not be baked: {}",
                       cellCoord.x, cellCoord.z, cellCoord.tier, e.what());
            return HLODBakeResult::Failed;
        }
    }

    HLODBakeResult HLODGenerator::bakeCell(const HLODCellCoord& cellCoord,
                                           const std::vector<std::string>& sectorFilePaths,
                                           const std::string& projectRoot,
                                           const HLODTierConfig& tierConfig,
                                           const std::string& outputFilePath)
    {
        std::vector<HLODSourceMesh> sources;
        for (const auto& sectorPath : sectorFilePaths)
        {
            // Without this sector the bake would have a hole that nobody is told about.
            std::vector<json> entityData;
            if (!WorldSectorSerialization::loadSector(sectorPath, entityData))
            {
                vfLogError("HLODGenerator: cell [{},{},T{}] is not baked, a sector cannot be read: {}",
                           cellCoord.x, cellCoord.z, cellCoord.tier, sectorPath);
                return HLODBakeResult::Failed;
            }

            auto sectorSources = collectHLODSources(entityData);
            sources.insert(sources.end(), std::make_move_iterator(sectorSources.begin()),
                           std::make_move_iterator(sectorSources.end()));
        }
        if (sources.empty())
            return HLODBakeResult::Empty;

        std::unordered_map<std::string, MergedSubmesh> materialGroups;
        for (const auto& source : sources)
            mergeSource(source, projectRoot, materialGroups);

        HLODFileData fileData;
        if (!buildHLODFileData(cellCoord, tierConfig, materialGroups, fileData))
        {
            vfLogError("HLODGenerator: cell [{},{},T{}] is not baked, none of its {} meshes has geometry",
                       cellCoord.x, cellCoord.z, cellCoord.tier, sources.size());
            return HLODBakeResult::Failed;
        }

        return HLODSerialization::save(outputFilePath, fileData) ? HLODBakeResult::Baked : HLODBakeResult::Failed;
    }

} // namespace world
