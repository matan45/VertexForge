#include <doctest.h>

#include "impl/navmesh/NavmeshServiceImpl.hpp"
#include "providers/navmesh/INavmeshProvider.hpp"
#include "data/EntityConversion.hpp"
#include "events/EventDispatcher.hpp"
#include "events/navmesh/NavigationDebugEvents.hpp"
#include "events/navmesh/NavmeshEvents.hpp"
#include "events/render/RenderEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "components/Components.hpp"
#include "scene/EntityRegistry.hpp"

#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

// VK-1818: GetNavigationDebugQuery against the real NavmeshServiceImpl: the crowd's agents, the group moves and their
// arrivals (the same rule as GetGroupStatusQuery), and nothing left after the navmesh is cleared.
namespace
{
    // A navmesh that covers everything; agents stand where the test puts them.
    class FakeNavmeshProvider : public services::INavmeshProvider
    {
    public:
        bool mesh = true;
        int nextAgent = 0;
        std::unordered_map<int, glm::vec3> agentPositions;

        bool init() override { return true; }
        void cleanUp() override {}
        bool isInitialized() const override { return true; }

        bool buildNavmesh(const navigation::NavmeshInputGeometry&, const types::NavmeshBakeSettings&,
                          const navigation::OffMeshConnectionsMap&, const navigation::AreaModifiersMap&) override
        {
            return false;
        }
        types::NavmeshBakeProgress getBuildProgress() const override { return {}; }
        bool initTiledNavmesh(const types::NavmeshBakeSettings&, const glm::vec3&, const glm::vec3&) override { return true; }
        navigation::NavmeshTileData buildSingleTile(int, int, const navigation::NavmeshInputGeometry&,
                                                    const types::NavmeshBakeSettings&,
                                                    const navigation::NavmeshOffMeshConnections&,
                                                    const std::vector<navigation::NavmeshAreaModifier>&,
                                                    uint8_t) override { return {}; }
        bool addNavmeshTile(const navigation::NavmeshTileData&) override { return true; }
        bool removeNavmeshTile(int, int) override { return true; }

        std::vector<navigation::NavmeshTileData> serializeNavmesh() const override { return {}; }
        bool deserializeNavmesh(const navigation::NavmeshFileHeader&,
                                const std::vector<navigation::NavmeshTileData>&) override { return true; }
        bool hasNavmesh() const override { return mesh; }
        void clearNavmesh() override { mesh = false; }
        navigation::NavmeshStats getNavmeshStats() const override { return {}; }

        navigation::NavPath findPath(const glm::vec3& start, const glm::vec3& end, float, float) override
        {
            navigation::NavPath path;
            path.isValid = true;
            path.waypoints = {start, (start + end) * 0.5f, end};
            return path;
        }
        navigation::NavmeshRaycastResult navmeshRaycast(const glm::vec3&, const glm::vec3&) override { return {}; }
        glm::vec3 getClosestPoint(const glm::vec3& point, float) override { return point; }
        bool isPointOnNavmesh(const glm::vec3&, float) override { return mesh; }

        int addCrowdAgent(const glm::vec3& position, float, float, float, float) override
        {
            const int index = nextAgent++;
            agentPositions[index] = position;
            return index;
        }
        void removeCrowdAgent(int index) override { agentPositions.erase(index); }
        void setCrowdAgentTarget(int, const glm::vec3&) override {}
        void stopCrowdAgent(int) override {}
        void updateCrowdAgentParams(int, float, float) override {}
        glm::vec3 getCrowdAgentPosition(int index) const override
        {
            const auto it = agentPositions.find(index);
            return it != agentPositions.end() ? it->second : glm::vec3(0.0f);
        }
        glm::vec3 getCrowdAgentVelocity(int) const override { return {3.0f, 0.0f, 4.0f}; }
        float getCrowdAgentMaxSpeed(int) const override { return 6.0f; }
        void updateCrowd(float) override {}
        bool overrideCrowdAgentVelocity(int, const glm::vec3&) override { return false; }
        bool updateCrowdAgentConfig(int, const navigation::CrowdAgentConfig&) override { return true; }

        void configureCrowdFilter(int, const float*, int) override {}
        void setCrowdAgentFilterType(int, uint8_t) override {}
        void onTileAdded(int, int) override {}
        void onTileRemoved(int, int) override {}
        void getDebugMesh(std::vector<glm::vec3>& vertices, std::vector<uint32_t>& indices) const override
        {
            vertices.clear();
            indices.clear();
        }
    };

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };

    struct NavigationFixture
    {
        DispatcherScope dispatcherScope;
        FakeNavmeshProvider provider;
        services::NavmeshServiceImpl service{&provider};
        std::vector<entt::entity> entities;

        NavigationFixture()
        {
            scene::EntityRegistry::init();
            auto& d = events::EventDispatcher::instance();
            service.registerEventHandlers();
            d.registerQueryHandler<events::render::GetShowNavmeshDebugQuery>(
                [](const events::render::GetShowNavmeshDebugQuery&) { return false; });
            d.registerCommandHandler<events::render::ClearNavmeshDebugMeshCommand>(
                [](const events::render::ClearNavmeshDebugMeshCommand&) {});
            d.registerCommandHandler<events::scene::SetEntityStaticCommand>(
                [](const events::scene::SetEntityStaticCommand&) { return true; });
        }

        ~NavigationFixture()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            for (const entt::entity entity : entities)
            {
                if (registry.valid(entity))
                {
                    registry.destroy(entity);
                }
            }
        }

        services::EntityHandle makeAgent(const glm::vec3& position)
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            const entt::entity entity = registry.create();
            registry.emplace<components::TransformComponent>(entity).position = position;
            registry.emplace<components::NavmeshAgentComponent>(entity);
            entities.push_back(entity);
            return services::internal::toHandle(entity);
        }

        int crowdIndex(const services::EntityHandle& entity)
        {
            return scene::EntityRegistry::getRegistry()
                .get<components::NavmeshAgentComponent>(services::internal::fromHandle(entity)).crowdAgentIndex;
        }

        void send(const services::EntityHandle& entity, const glm::vec3& target)
        {
            events::navmesh::SetAgentDestinationCommand move;
            move.entity = entity;
            move.target = target;
            events::EventDispatcher::instance().execute(move);
        }

        uint64_t sendGroup(const std::vector<services::EntityHandle>& members, const glm::vec3& destination)
        {
            events::navmesh::SetGroupDestinationCommand move;
            move.entities = members;
            move.destination = destination;
            move.spacing = 4.0f;
            move.formationKind = static_cast<uint8_t>(navigation::FormationKind::Line);
            return events::EventDispatcher::instance().execute(move);
        }

        events::navmesh::NavigationDebugData data()
        {
            return events::EventDispatcher::instance().query(events::navmesh::GetNavigationDebugQuery{});
        }

        events::navmesh::GroupStatus status(uint64_t group)
        {
            events::navmesh::GetGroupStatusQuery query;
            query.groupId = group;
            return events::EventDispatcher::instance().query(query);
        }
    };

    const events::navmesh::CrowdAgentRow* rowOf(const events::navmesh::NavigationDebugData& data,
                                                const services::EntityHandle& entity)
    {
        const auto it = std::find_if(data.agents.begin(), data.agents.end(),
                                     [&entity](const events::navmesh::CrowdAgentRow& row) { return row.entity == entity; });
        return it != data.agents.end() ? &*it : nullptr;
    }
}

TEST_SUITE("NavigationDebugQuery")
{
    TEST_CASE("it lists the crowd's agents with their targets and the group moves with their arrivals")
    {
        NavigationFixture fixture;
        const services::EntityHandle lone = fixture.makeAgent({50.0f, 0.0f, 50.0f});
        const services::EntityHandle first = fixture.makeAgent({0.0f, 0.0f, -1.0f});
        const services::EntityHandle second = fixture.makeAgent({0.0f, 0.0f, 1.0f});
        fixture.makeAgent({80.0f, 0.0f, 80.0f}); // never sent anywhere: not in the crowd

        CHECK(fixture.data().agents.empty());

        const glm::vec3 loneTarget{60.0f, 0.0f, 50.0f};
        fixture.send(lone, loneTarget);
        const glm::vec3 destination{20.0f, 0.0f, 0.0f};
        const uint64_t group = fixture.sendGroup({first, second}, destination);
        REQUIRE(group != 0);

        events::navmesh::NavigationDebugData data = fixture.data();
        CHECK(data.agents.size() == 3);
        CHECK(data.suspendedAgents == 0);
        CHECK(data.waitingDestinations == 0);
        CHECK_FALSE(data.rebuildingCrowd);

        const events::navmesh::CrowdAgentRow* loneRow = rowOf(data, lone);
        REQUIRE(loneRow != nullptr);
        CHECK(loneRow->groupId == 0);
        REQUIRE(loneRow->target.has_value());
        CHECK(*loneRow->target == loneTarget);
        CHECK(loneRow->position == glm::vec3(50.0f, 0.0f, 50.0f));
        CHECK(loneRow->velocity == glm::vec3(3.0f, 0.0f, 4.0f));
        CHECK(loneRow->maxSpeed == 6.0f);
        CHECK(loneRow->stuckSeconds == 0.0f);

        const events::navmesh::CrowdAgentRow* firstRow = rowOf(data, first);
        const events::navmesh::CrowdAgentRow* secondRow = rowOf(data, second);
        REQUIRE(firstRow != nullptr);
        REQUIRE(secondRow != nullptr);
        CHECK(firstRow->groupId == group);
        CHECK(secondRow->groupId == group);
        REQUIRE(firstRow->target.has_value());
        REQUIRE(secondRow->target.has_value());
        CHECK(glm::distance(*firstRow->target, *secondRow->target) == doctest::Approx(4.0f)); // the spacing

        REQUIRE(data.groups.size() == 1);
        CHECK(data.groups[0].id == group);
        CHECK(data.groups[0].destination == destination);
        CHECK(data.groups[0].formation == navigation::FormationKind::Line);
        CHECK(data.groups[0].corridor.size() == 3);
        REQUIRE(data.groups[0].members.size() == 2);
        CHECK_FALSE(data.groups[0].members[0].arrived);
        CHECK_FALSE(data.groups[0].members[1].arrived);

        // The first member stands on its slot: it counts as arrived before the next update flags it.
        fixture.provider.agentPositions[fixture.crowdIndex(first)] = *firstRow->target;
        data = fixture.data();
        REQUIRE(data.groups.size() == 1);
        REQUIRE(data.groups[0].members.size() == 2);
        for (const events::navmesh::GroupMemberRow& member : data.groups[0].members)
        {
            CHECK(member.arrived == (member.entity == first));
        }
        CHECK(fixture.status(group).total == 2);
        CHECK(fixture.status(group).arrived == 1);
    }

    TEST_CASE("clearing the navmesh empties it")
    {
        NavigationFixture fixture;
        const services::EntityHandle first = fixture.makeAgent({0.0f, 0.0f, 0.0f});
        const services::EntityHandle second = fixture.makeAgent({0.0f, 0.0f, 2.0f});
        REQUIRE(fixture.sendGroup({first, second}, {20.0f, 0.0f, 0.0f}) != 0);
        REQUIRE(fixture.data().agents.size() == 2);

        events::EventDispatcher::instance().execute(events::navmesh::ClearNavmeshCommand{});

        const events::navmesh::NavigationDebugData data = fixture.data();
        CHECK(data.agents.empty());
        CHECK(data.groups.empty());
        CHECK(data.suspendedAgents == 0);
        CHECK(data.waitingDestinations == 0);
        CHECK_FALSE(data.rebuildingCrowd);
    }
}
