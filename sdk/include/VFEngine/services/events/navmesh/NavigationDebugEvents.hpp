#pragma once
#include "../EventTypes.hpp"
#include "../../data/EntityHandle.hpp"
#include "navigation/FormationSlots.hpp"
#include <glm/glm.hpp>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

// VK-1818: the navmesh movement that is running, for tools (MCP navigation_debug_get). Handled by
// services::NavmeshServiceImpl. MAIN THREAD ONLY.
namespace events::navmesh
{
    struct CrowdAgentRow
    {
        services::EntityHandle entity;
        glm::vec3 position{0.0f}; // the crowd's feet position, not the entity's
        glm::vec3 velocity{0.0f};
        float maxSpeed = 0.0f;
        std::optional<glm::vec3> target; // where it walks; nullopt = it stands
        float stuckSeconds = 0.0f;
        uint64_t groupId = 0; // 0 = not in a group move
    };

    struct GroupMemberRow
    {
        services::EntityHandle entity;
        bool arrived = false;
    };

    // A move started by SetGroupDestinationCommand; it is forgotten when all its members arrived.
    struct GroupMoveRow
    {
        uint64_t id = 0;
        glm::vec3 destination{0.0f};
        navigation::FormationKind formation = navigation::FormationKind::Grid;
        std::vector<GroupMemberRow> members; // in slot order
        std::vector<glm::vec3> corridor;     // the shared path's waypoints
    };

    struct NavigationDebugData
    {
        std::vector<CrowdAgentRow> agents; // no particular order
        std::vector<GroupMoveRow> groups;  // no particular order
        uint32_t suspendedAgents = 0;      // out of the crowd: their navmesh tile streamed out
        uint32_t waitingDestinations = 0;  // moves a crowd rebuild will issue on the new crowd
        bool rebuildingCrowd = false;      // a scene bake is replacing the crowd: no agent is in it
    };

    struct GetNavigationDebugQuery : IQuery<NavigationDebugData>
    {
        std::string_view getName() const override { return "GetNavigationDebug"; }
    };
}
