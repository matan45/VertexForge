#pragma once
#include "../../data/EntityHandle.hpp"
#include "navigation/NavmeshData.hpp"
#include "types/NavmeshTypes.hpp"
#include <glm/glm.hpp>
#include <string>

namespace services
{
    class INavmeshService
    {
    public:
        virtual ~INavmeshService() = default;

        virtual void registerEventHandlers() = 0;

        virtual void bakeNavmesh(const types::NavmeshBakeSettings& settings) = 0;
        virtual types::NavmeshBakeProgress getBakeProgress() const = 0;

        virtual bool saveNavmesh(const std::string& filePath) = 0;
        virtual bool loadNavmesh(const std::string& filePath) = 0;
        virtual bool hasNavmesh() const = 0;
        virtual void clearNavmesh() = 0;

        // Per-tile operations
        virtual bool bakeSingleTile(int tileX, int tileZ) = 0;
        virtual bool saveNavmeshTiled(const std::string& directory) = 0;
        virtual bool loadNavmeshTiled(const std::string& directory) = 0;

        virtual navigation::NavPath findPath(const glm::vec3& start, const glm::vec3& end,
                                              float agentRadius = 0.3f, float agentHeight = 2.0f) = 0;
        virtual glm::vec3 getClosestPointOnNavmesh(const glm::vec3& point, float searchRadius = 5.0f) = 0;
        virtual bool isPointOnNavmesh(const glm::vec3& point, float tolerance = 0.5f) = 0;

        virtual void addAgent(EntityHandle entity) = 0;
        virtual void removeAgent(EntityHandle entity) = 0;
        virtual void setAgentDestination(EntityHandle entity, const glm::vec3& target) = 0;
        virtual void stopAgent(EntityHandle entity) = 0;

        // Per-frame pipeline: bake polls, tile streaming, dirty tiles, agent simulation.
        // playMode: Play or the Runtime, also while paused. It keeps tile bakes off the disk and stops a world bake.
        // gameDelta: scaled game seconds of this frame. 0 (paused, frozen, Edit) holds the agents; the rest still runs.
        virtual void update(bool playMode, float gameDelta) = 0;

        virtual void getNavmeshDebugMesh(std::vector<glm::vec3>& outVertices,
                                          std::vector<uint32_t>& outIndices) const = 0;
    };
}
