#pragma once
#include "DestructionTypes.hpp"
#include <functional>
#include <atomic>
#include <random>
#include <string_view>

namespace destruction
{
    using FractureProgressCallback = std::function<void(float progress, std::string_view stage)>;

    class VoronoiFracture
    {
    public:
        static FractureResult fracture(
            const resource::MeshData& inputMesh,
            const FractureConfig& config,
            FractureProgressCallback progressCallback = nullptr,
            std::atomic<bool>* cancelFlag = nullptr);

        static resource::MeshesData toMeshesData(const FractureResult& result);

        // VK-1868: whether a fragment can be written as a submesh. Cells that fail are dropped before the
        // connectivity, names, hulls and metadata are built, so all of them count the same fragments.
        static bool hasUsableGeometry(const resource::MeshData& mesh);

    private:
        static std::vector<glm::vec3> generateSeeds(
            const glm::vec3& bboxMin,
            const glm::vec3& bboxMax,
            const FractureConfig& config);

        static FragmentData buildFragment(
            const std::vector<resource::Vertex>& vertices,
            const std::vector<uint32_t>& indices,
            const std::vector<glm::vec3>& seeds,
            uint32_t cellIndex,
            const FractureConfig& config,
            float weldDistance,
            const std::atomic<bool>* cancelFlag);

        static void buildConnectivityGraph(
            std::vector<FragmentData>& fragments,
            const std::vector<glm::vec3>& seeds);

        static void computeMass(
            const std::vector<resource::Vertex>& vertices,
            const std::vector<uint32_t>& indices,
            glm::vec3& outCenterOfMass,
            float& outVolume);

        static void capCutFace(
            std::vector<resource::Vertex>& vertices,
            std::vector<uint32_t>& indices,
            const std::vector<std::pair<uint32_t, uint32_t>>& cutEdges,
            const glm::vec4& plane,
            float weldDistance,
            float uvScale);

        // Drops the triangles that welding made a line or a point, and the vertices no triangle uses.
        static void removeUnused(
            std::vector<resource::Vertex>& vertices,
            std::vector<uint32_t>& indices);

        static void computeBoundingBox(
            const std::vector<resource::Vertex>& vertices,
            glm::vec3& outMin,
            glm::vec3& outMax);

        static std::vector<glm::vec3> generateUniformSeeds(
            const glm::vec3& bboxMin,
            const glm::vec3& bboxMax,
            const FractureConfig& config,
            std::mt19937& rng);

        static std::vector<glm::vec3> generateClusteredSeeds(
            const glm::vec3& bboxMin,
            const glm::vec3& bboxMax,
            const FractureConfig& config,
            std::mt19937& rng);

        static void clipMeshToVoronoiCell(
            std::vector<resource::Vertex>& currentVertices,
            std::vector<uint32_t>& currentIndices,
            const std::vector<glm::vec3>& seeds,
            uint32_t cellIndex,
            float weldDistance,
            float innerUVScale,
            const std::atomic<bool>* cancelFlag);

        static bool isVoronoiNeighbor(
            const std::vector<glm::vec3>& seeds,
            uint32_t cellI,
            uint32_t cellJ);

        static bool generateFragments(
            std::vector<FragmentData>& outFragments,
            const resource::LODLevel& lod0,
            const std::vector<glm::vec3>& seeds,
            const FractureConfig& config,
            float weldDistance,
            FractureProgressCallback& progressCallback,
            std::atomic<bool>* cancelFlag);
    };
}
