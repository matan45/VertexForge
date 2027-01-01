#include <doctest.h>
#include "test_scene_stubs.hpp"
#include "impl/navmesh/NavmeshServiceImpl.hpp"
#include "impl/components/PhysicsComponentService.hpp"
#include "impl/scene/ScenePersistenceService.hpp"
#include "providers/navmesh/INavmeshProvider.hpp"
#include "data/EntityConversion.hpp"
#include "events/EventDispatcher.hpp"
#include "events/navmesh/NavmeshEvents.hpp"
#include "events/navmesh/NavmeshAuthoringEvents.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/render/RenderEvents.hpp"
#include "events/render/PostProcessEvents.hpp"
#include "events/render/AtmosphereEvents.hpp"
#include "events/render/CloudEvents.hpp"
#include "events/physics/PhysicsSettingsEvents.hpp"
#include "events/audio/AudioSettingsEvents.hpp"
#include "events/terrain/BrushEvents.hpp"
#include "events/terrain/OceanEvents.hpp"
#include "events/terrain/TerrainEvents.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "components/Components.hpp"
#include "threading/JobSystem.hpp"
#include "types/NavmeshTypes.hpp"
#include "navigation/NavmeshTileCache.hpp"
#include <entt/entt.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

// ============================================================
// VK-1660: NavmeshServiceImpl tool support - the ticketed bake (RequestNavmeshBakeCommand /
// GetNavmeshBakeOutcomeQuery / GetNavmeshStatusQuery), NavmeshAgent data, crowd bookkeeping across
// bakes and clears, stoppingDistance / baseOffset, NavRoute add/remove, and the navmesh clear on a
// new scene or a disk load (but not on a Play->Stop snapshot restore).
//
// Deterministic whether or not an earlier suite initialized the JobSystem: a bake is harvested only
// by update(), so the tests pump update() until the ticket leaves Running.
// ============================================================

namespace
{
    namespace fs = std::filesystem;
    using events::navmesh::NavmeshBakeState;

    constexpr int kMaxPumpFrames = 5000;
    constexpr float kEps = 1e-4f;

    // Far from the origin, so geometry other suites leave in the global registry stays out of bounded bakes.
    const glm::vec3 kSite{7000.0f, 0.0f, 7000.0f};

    bool vecApprox(const glm::vec3& a, const glm::vec3& b, float eps = kEps)
    {
        return std::abs(a.x - b.x) <= eps && std::abs(a.y - b.y) <= eps && std::abs(a.z - b.z) <= eps;
    }

    using Tile = std::pair<int, int>;
    using Tiles = std::set<Tile>;

    // With the default settings a tile is 32 units wide. kSite is 8 units from the +X and +Z edges of its tile.
    Tile tileAt(const glm::vec3& position)
    {
        return {static_cast<int>(std::floor(position.x / 32.0f)), static_cast<int>(std::floor(position.z / 32.0f))};
    }

    // What one tile was built from
    struct TileBuild
    {
        int triangles = 0;
        std::vector<navigation::NavmeshOffMeshConnection> links;
        std::vector<navigation::NavmeshAreaModifier> volumes;
    };

    // Records what the service asks of Detour. A bake may run on a JobSystem worker, so the state it
    // writes is guarded (the test reads it only after the bake was harvested).
    class FakeNavmeshProvider : public services::INavmeshProvider
    {
    public:
        bool buildResult = true;
        navigation::NavmeshStats builtStats;
        std::atomic<bool> mesh{false};
        int clearCalls = 0;
        std::atomic<bool> buildsTiles{false};
        std::atomic<bool> holdBake{false}; // a scene bake does not end while this is set
        // The navmesh is a square of 4 x 4 around kSite at this height, with ground at y = 0 on all sides of it.
        std::optional<float> ledgeHeight;
        int addedTiles = 0;
        int tiledInits = 0;

        int nextAgent = 0;
        std::unordered_map<int, glm::vec3> agentPositions;
        std::unordered_map<int, float> agentRadii;
        std::vector<int> removedAgents;
        std::vector<int> stoppedAgents;
        std::vector<std::pair<int, glm::vec3>> targets;
        std::vector<std::pair<int, navigation::CrowdAgentConfig>> configs;

        int buildCalls() const
        {
            std::lock_guard lock(mutex);
            return builds;
        }

        navigation::NavmeshInputGeometry lastGeometry() const
        {
            std::lock_guard lock(mutex);
            return geometry;
        }

        bool lastBuildHasLinkFrom(const glm::vec3& start) const
        {
            std::lock_guard lock(mutex);
            for (const auto& [tile, tileLinks] : links)
                for (const auto& link : tileLinks.connections)
                    if (vecApprox(link.start, start)) return true;
            return false;
        }

        bool lastBuildHasVolumeAt(const glm::vec3& center) const
        {
            std::lock_guard lock(mutex);
            for (const auto& [tile, tileVolumes] : volumes)
                for (const auto& volume : tileVolumes)
                    if (vecApprox(volume.position, center)) return true;
            return false;
        }

        // The tiles that were built one by one since the last call
        std::map<Tile, TileBuild> takeBuiltTiles()
        {
            std::lock_guard lock(mutex);
            return std::exchange(builtTiles, {});
        }

        size_t tileBuildCount() const
        {
            std::lock_guard lock(mutex);
            return tileBuilds;
        }

        bool init() override { return true; }
        void cleanUp() override {}
        bool isInitialized() const override { return true; }

        bool buildNavmesh(const navigation::NavmeshInputGeometry& input, const types::NavmeshBakeSettings&,
                          const navigation::OffMeshConnectionsMap& offMeshLinks,
                          const navigation::AreaModifiersMap& areaModifiers) override
        {
            while (holdBake)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::lock_guard lock(mutex);
            ++builds;
            geometry = input;
            links = offMeshLinks;
            volumes = areaModifiers;
            progress.status = buildResult ? types::NavmeshBakeStatus::Complete : types::NavmeshBakeStatus::Failed;
            progress.progress = buildResult ? 1.0f : 0.0f;
            progress.currentStage = buildResult ? "Complete" : "Rasterization failed";
            mesh = buildResult;
            return buildResult;
        }

        types::NavmeshBakeProgress getBuildProgress() const override
        {
            std::lock_guard lock(mutex);
            return progress;
        }

        bool initTiledNavmesh(const types::NavmeshBakeSettings&, const glm::vec3&, const glm::vec3&) override
        {
            ++tiledInits;
            return true;
        }
        navigation::NavmeshTileData buildSingleTile(int x, int z, const navigation::NavmeshInputGeometry& input,
                                                    const types::NavmeshBakeSettings&,
                                                    const navigation::NavmeshOffMeshConnections& tileLinks,
                                                    const std::vector<navigation::NavmeshAreaModifier>& tileVolumes,
                                                    uint8_t) override
        {
            {
                std::lock_guard lock(mutex);
                ++tileBuilds;
                builtTiles[{x, z}] = {input.getTriangleCount(), tileLinks.connections, tileVolumes};
            }
            navigation::NavmeshTileData tile;
            if (!buildsTiles)
                return tile;
            tile.x = x;
            tile.y = z;
            tile.data = {1, 2, 3, 4};
            tile.dataSize = 4;
            return tile;
        }
        bool addNavmeshTile(const navigation::NavmeshTileData&) override
        {
            ++addedTiles;
            return true;
        }
        bool removeNavmeshTile(int, int) override { return true; }

        std::vector<navigation::NavmeshTileData> serializeNavmesh() const override { return {}; }
        bool deserializeNavmesh(const navigation::NavmeshFileHeader&,
                                const std::vector<navigation::NavmeshTileData>&) override { return true; }
        bool hasNavmesh() const override { return mesh; }
        void clearNavmesh() override
        {
            mesh = false;
            ++clearCalls;
        }
        navigation::NavmeshStats getNavmeshStats() const override
        {
            return mesh ? builtStats : navigation::NavmeshStats{};
        }

        navigation::NavPath findPath(const glm::vec3&, const glm::vec3&, float, float) override { return {}; }
        navigation::NavmeshRaycastResult navmeshRaycast(const glm::vec3&, const glm::vec3&) override { return {}; }
        glm::vec3 getClosestPoint(const glm::vec3& point, float searchRadius) override
        {
            return ledgeHeight ? findGround(point, searchRadius).value_or(point) : point;
        }
        bool isPointOnNavmesh(const glm::vec3& point, float tolerance) override
        {
            return ledgeHeight ? findGround(point, tolerance).has_value() : mesh.load();
        }

        // As Detour does it: the nearest ground, also when it is up to two cells farther away than was asked for.
        std::optional<glm::vec3> findGround(const glm::vec3& point, float reach) const
        {
            const glm::vec3 onLedge(std::clamp(point.x, kSite.x - 2.0f, kSite.x + 2.0f), *ledgeHeight,
                                    std::clamp(point.z, kSite.z - 2.0f, kSite.z + 2.0f));
            const glm::vec3 away = glm::abs(onLedge - point);
            std::optional<glm::vec3> result;
            if (away.y <= reach && std::max(away.x, away.z) <= reach + 0.5f)
                result = onLedge;

            const glm::vec3 below(point.x, 0.0f, point.z);
            const bool isUnderLedge = away.x == 0.0f && away.z == 0.0f;
            if (!isUnderLedge && std::abs(point.y) <= reach &&
                (!result || glm::length(below - point) < glm::length(*result - point)))
                result = below;
            return result;
        }

        int addCrowdAgent(const glm::vec3& position, float radius, float, float, float) override
        {
            const int index = nextAgent++;
            agentPositions[index] = position;
            agentRadii[index] = radius;
            return index;
        }
        void removeCrowdAgent(int index) override
        {
            removedAgents.push_back(index);
            agentPositions.erase(index);
        }
        void setCrowdAgentTarget(int index, const glm::vec3& target) override { targets.emplace_back(index, target); }
        void stopCrowdAgent(int index) override { stoppedAgents.push_back(index); }
        void updateCrowdAgentParams(int, float, float) override {}
        glm::vec3 getCrowdAgentPosition(int index) const override
        {
            auto it = agentPositions.find(index);
            return it != agentPositions.end() ? it->second : glm::vec3(0.0f);
        }
        glm::vec3 getCrowdAgentVelocity(int) const override { return glm::vec3(0.0f); }
        float getCrowdAgentMaxSpeed(int) const override { return 0.0f; }
        void updateCrowd(float) override {}
        bool overrideCrowdAgentVelocity(int, const glm::vec3&) override { return false; }
        bool updateCrowdAgentConfig(int index, const navigation::CrowdAgentConfig& config) override
        {
            configs.emplace_back(index, config);
            return true;
        }

        void configureCrowdFilter(int, const float*, int) override {}
        void setCrowdAgentFilterType(int, uint8_t) override {}
        void onTileAdded(int, int) override {}
        void onTileRemoved(int, int) override {}
        void getDebugMesh(std::vector<glm::vec3>& vertices, std::vector<uint32_t>& indices) const override
        {
            vertices.clear();
            indices.clear();
            if (!ledgeHeight)
                return;
            for (const auto& [x, z] : {std::pair{-2.0f, -2.0f}, {2.0f, -2.0f}, {2.0f, 2.0f}, {-2.0f, 2.0f}})
                vertices.push_back(kSite + glm::vec3(x, *ledgeHeight, z));
            indices = {0, 1, 2, 0, 2, 3};
        }

    private:
        mutable std::mutex mutex;
        int builds = 0;
        navigation::NavmeshInputGeometry geometry;
        navigation::OffMeshConnectionsMap links;
        navigation::AreaModifiersMap volumes;
        types::NavmeshBakeProgress progress;
        size_t tileBuilds = 0;
        std::map<Tile, TileBuild> builtTiles;
    };

    struct DispatcherScope
    {
        DispatcherScope() { events::EventDispatcher::instance().clear(); }
        ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
    };

    struct JobSystemScope
    {
        JobSystemScope() { threading::JobSystem::instance().init(4); }
        ~JobSystemScope() { threading::JobSystem::instance().shutdown(); }
    };

    // Leaves nothing of a scene in the registry.
    struct ClosedScene
    {
        scene::SceneGraphSystem& sceneGraph;
        ~ClosedScene()
        {
            sceneGraph.clearScene();
            const entt::entity root = sceneGraph.GetRoot().getHandle();
            if (auto& entities = scene::EntityRegistry::getRegistry(); entities.valid(root))
                entities.destroy(root);
        }
    };

    // Ends a bake that is held, also when a test stops halfway.
    struct ReleasedBake
    {
        std::atomic<bool>& hold;
        ~ReleasedBake() { hold = false; }
    };

    types::NavmeshBakeSettings collidersOnly()
    {
        types::NavmeshBakeSettings settings;
        settings.includeTerrain = false;
        settings.includeStaticMeshes = false;
        settings.includeFoliage = false;
        settings.includeColliders = true;
        return settings;
    }

    // A real NavmeshServiceImpl + PhysicsComponentService over a fake provider. Handlers are cleared
    // with the dispatcher; the entities made here are destroyed first.
    struct NavmeshFixture
    {
        DispatcherScope dispatcherScope;
        FakeNavmeshProvider provider;
        services::NavmeshServiceImpl service{&provider};
        services::PhysicsComponentService physics{nullptr};
        std::vector<entt::entity> entities;
        entt::entity root = entt::null;
        std::vector<std::pair<uint64_t, bool>> staticWrites;
        int arrivals = 0;

        NavmeshFixture()
        {
            scene::EntityRegistry::init();
            auto& d = events::EventDispatcher::instance();
            service.registerEventHandlers();
            physics.registerEventHandlers(d);

            d.registerQueryHandler<events::render::GetShowNavmeshDebugQuery>(
                [](const events::render::GetShowNavmeshDebugQuery&) { return false; });
            d.registerCommandHandler<events::render::ClearNavmeshDebugMeshCommand>(
                [](const events::render::ClearNavmeshDebugMeshCommand&) {});
            d.registerCommandHandler<events::scene::SetEntityStaticCommand>(
                [this](const events::scene::SetEntityStaticCommand& cmd)
                {
                    staticWrites.emplace_back(cmd.entity.id, cmd.isStatic);
                    return true;
                });

            root = make(glm::vec3(0.0f));
            d.registerQueryHandler<events::scene::GetRootEntityQuery>(
                [this](const events::scene::GetRootEntityQuery&) { return services::internal::toHandle(root); });
            (void)d.subscribe<events::navmesh::AgentReachedDestinationNotification>(
                [this](const events::navmesh::AgentReachedDestinationNotification&) { ++arrivals; });
        }

        ~NavmeshFixture()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            for (auto entity : entities)
            {
                if (registry.valid(entity))
                    registry.destroy(entity);
            }
        }

        entt::entity make(const glm::vec3& position)
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            const entt::entity entity = registry.create();
            registry.emplace<components::TransformComponent>(entity).position = position;
            entities.push_back(entity);
            return entity;
        }

        // A 20 x 1 x 20 box collider centred on kSite: spans y -0.5..0.5.
        entt::entity makeGround()
        {
            const entt::entity ground = make(kSite);
            auto& collider = scene::EntityRegistry::getRegistry().emplace<components::ColliderComponent>(ground);
            collider.shape = components::ColliderShape::Box;
            collider.size = glm::vec3(20.0f, 1.0f, 20.0f);
            return ground;
        }

        entt::entity makeAgent(const glm::vec3& position)
        {
            const entt::entity agent = make(position);
            scene::EntityRegistry::getRegistry().emplace<components::NavmeshAgentComponent>(agent);
            return agent;
        }

        // Ground around `center` that is part of its tile and of the next ones in +X and +Z.
        void makeFloor(const glm::vec3& center)
        {
            auto& collider = scene::EntityRegistry::getRegistry().emplace<components::ColliderComponent>(make(center));
            collider.shape = components::ColliderShape::Box;
            collider.size = glm::vec3(40.0f, 1.0f, 40.0f);
        }

        // An entity with a link, an area volume and a carving obstacle, below `parent` when there is one
        entt::entity makeSources(const glm::vec3& position, entt::entity parent = entt::null)
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            const entt::entity entity = make(position);
            if (parent != entt::null)
                registry.emplace<components::ParentComponent>(entity).parent = parent;
            registry.emplace<components::OffMeshLinkComponent>(entity);
            registry.emplace<components::NavmeshModifierVolumeComponent>(entity);
            registry.emplace<components::NavmeshObstacleComponent>(entity);
            return entity;
        }

        // Bakes the scene as it is, so that its tiles are built one by one from here on.
        void bakeScene(const types::NavmeshBakeSettings& settings = collidersOnly())
        {
            provider.buildsTiles = true;
            const auto ticket = requestBake(std::nullopt, settings);
            REQUIRE(ticket.accepted);
            REQUIRE(pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        }

        // Edit-mode frames until no tile is built any more: the tiles that were, and what each was built from.
        std::map<Tile, TileBuild> rebuild()
        {
            const auto here = std::this_thread::get_id();
            const bool jobsRunInline =
                threading::JobSystem::instance().submit([] { return std::this_thread::get_id(); }).get() == here;

            const int quietFrames = jobsRunInline ? 10 : 200; // a busy machine starts a job late
            size_t seen = provider.tileBuildCount();
            for (int quiet = 0; quiet < quietFrames; ++quiet)
            {
                service.update(false, 0.0f);
                if (!jobsRunInline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if (const size_t now = provider.tileBuildCount(); now != seen)
                {
                    seen = now;
                    quiet = 0;
                }
            }
            return provider.takeBuiltTiles();
        }

        Tiles rebuiltTiles()
        {
            Tiles result;
            for (const auto& [tile, build] : rebuild())
                result.insert(tile);
            return result;
        }

        void switchObstacle(entt::entity entity, bool active)
        {
            events::navmesh::SetNavmeshObstacleActiveCommand command;
            command.entity = handle(entity);
            command.active = active;
            events::EventDispatcher::instance().execute(command);
        }

        // An obstacle that the crowd walks around, by an agent that never moves.
        entt::entity makePost(const glm::vec3& position)
        {
            const entt::entity post = make(position);
            scene::EntityRegistry::getRegistry().emplace<components::NavmeshObstacleComponent>(post).mode =
                components::NavmeshObstacleMode::AvoidanceOnly;
            return post;
        }

        components::NavmeshObstacleComponent& obstacleOf(entt::entity entity)
        {
            return scene::EntityRegistry::getRegistry().get<components::NavmeshObstacleComponent>(entity);
        }

        auto timesRemoved(int agent) const
        {
            return std::count(provider.removedAgents.begin(), provider.removedAgents.end(), agent);
        }

        components::NavmeshAgentComponent& agentOf(entt::entity entity)
        {
            return scene::EntityRegistry::getRegistry().get<components::NavmeshAgentComponent>(entity);
        }

        static services::EntityHandle handle(entt::entity entity) { return services::internal::toHandle(entity); }

        events::navmesh::NavmeshBakeTicket requestBake(
            const std::optional<events::navmesh::NavmeshBakeBounds>& bounds = std::nullopt,
            const types::NavmeshBakeSettings& settings = collidersOnly())
        {
            events::navmesh::RequestNavmeshBakeCommand request;
            request.settings = settings;
            request.bounds = bounds;
            return events::EventDispatcher::instance().execute(request);
        }

        events::navmesh::NavmeshBakeOutcome outcome(uint64_t ticket)
        {
            events::navmesh::GetNavmeshBakeOutcomeQuery query;
            query.ticket = ticket;
            return events::EventDispatcher::instance().query(query);
        }

        events::navmesh::NavmeshStatus status()
        {
            return events::EventDispatcher::instance().query(events::navmesh::GetNavmeshStatusQuery{});
        }

        events::navmesh::NavmeshBakeOutcome pumpUntilFinished(uint64_t ticket)
        {
            for (int frame = 0; frame < kMaxPumpFrames; ++frame)
            {
                service.update(false, 0.0f);
                const auto current = outcome(ticket);
                if (current.state != NavmeshBakeState::Running)
                    return current;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return outcome(ticket);
        }

        void registerAgent(entt::entity entity)
        {
            events::navmesh::AddAgentCommand add;
            add.entity = handle(entity);
            events::EventDispatcher::instance().execute(add);
        }

        void setDestination(entt::entity entity, const glm::vec3& target)
        {
            events::navmesh::SetAgentDestinationCommand move;
            move.entity = handle(entity);
            move.target = target;
            events::EventDispatcher::instance().execute(move);
        }

        std::optional<services::NavmeshAgentData> agentData(entt::entity entity)
        {
            events::scene::GetNavmeshAgentDataQuery query;
            query.entity = handle(entity);
            return events::EventDispatcher::instance().query(query);
        }

        bool setAgentData(entt::entity entity, const services::NavmeshAgentData& data)
        {
            events::scene::SetNavmeshAgentDataCommand cmd;
            cmd.entity = handle(entity);
            cmd.data = data;
            return events::EventDispatcher::instance().execute(cmd);
        }
    };

    // The renderer / physics / audio / ocean commands newScene, a disk load and a snapshot restore issue.
    using test_scene_stubs::stubSceneLoadCommands;
}

TEST_SUITE("NavmeshAuthoringEvents")
{
    TEST_CASE("a ticketed bake runs, succeeds and reports its stats")
    {
        NavmeshFixture f;
        f.makeGround();
        f.provider.builtStats.tileCount = 4;
        f.provider.builtStats.polyCount = 37;
        f.provider.builtStats.vertexCount = 80;

        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);
        CHECK(ticket.ticket != 0);
        CHECK(ticket.error.empty());

        // Harvested only by update(), whichever thread built it.
        CHECK(f.outcome(ticket.ticket).state == NavmeshBakeState::Running);
        CHECK(f.status().bakeRunning);

        const auto finished = f.pumpUntilFinished(ticket.ticket);
        REQUIRE(finished.state == NavmeshBakeState::Succeeded);
        CHECK(finished.ticket == ticket.ticket);
        CHECK(finished.message.empty());
        CHECK(finished.stats.tileCount == 4);
        CHECK(finished.stats.polyCount == 37);
        CHECK(finished.stats.vertexCount == 80);
        CHECK(f.provider.buildCalls() == 1);
        CHECK(f.provider.lastGeometry().getTriangleCount() >= 12); // at least the ground box

        const auto status = f.status();
        CHECK(status.hasNavmesh);
        CHECK_FALSE(status.bakeRunning);
        CHECK(status.unsavedChanges);
        CHECK(status.stats.polyCount == 37);
        CHECK(status.indexPath.empty()); // the bake saved nothing
    }

    TEST_CASE("the links and volumes of an open prefab window are not baked into the scene")
    {
        NavmeshFixture f;
        f.makeGround();
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity window = f.make(kSite);
        registry.emplace<components::PreviewSandboxTagComponent>(window);

        const glm::vec3 inWindow(2.0f, 0.0f, 2.0f);
        const glm::vec3 inScene(-3.0f, 0.0f, -3.0f);
        const entt::entity windowPart = f.make(inWindow);
        registry.emplace<components::ParentComponent>(windowPart).parent = window;
        for (const entt::entity entity : {windowPart, f.make(kSite + inScene)})
        {
            registry.emplace<components::OffMeshLinkComponent>(entity);
            registry.emplace<components::NavmeshModifierVolumeComponent>(entity);
        }

        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);
        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        CHECK(f.provider.lastBuildHasLinkFrom(kSite + inScene));
        CHECK(f.provider.lastBuildHasVolumeAt(kSite + inScene));
        CHECK_FALSE(f.provider.lastBuildHasLinkFrom(kSite + inWindow));
        CHECK_FALSE(f.provider.lastBuildHasVolumeAt(kSite + inWindow));
    }

    TEST_CASE("the links and volumes of a switched-off entity, or below one, are not baked")
    {
        NavmeshFixture f;
        f.makeGround();
        auto& registry = scene::EntityRegistry::getRegistry();
        const glm::vec3 on(-3.0f, 0.0f, -3.0f);
        const glm::vec3 off(3.0f, 0.0f, -3.0f);
        const glm::vec3 belowOff(3.0f, 0.0f, 3.0f);

        const entt::entity group = f.make(kSite);
        registry.emplace<components::NameComponent>(group).isActive = false;
        const entt::entity part = f.make(belowOff);
        registry.emplace<components::ParentComponent>(part).parent = group;
        const entt::entity switchedOff = f.make(kSite + off);
        registry.emplace<components::NameComponent>(switchedOff).isActive = false;
        for (const entt::entity entity : {part, switchedOff, f.make(kSite + on)})
        {
            registry.emplace<components::OffMeshLinkComponent>(entity);
            registry.emplace<components::NavmeshModifierVolumeComponent>(entity);
        }

        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);
        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        CHECK(f.provider.lastBuildHasLinkFrom(kSite + on));
        CHECK(f.provider.lastBuildHasVolumeAt(kSite + on));
        for (const glm::vec3& position : {off, belowOff})
        {
            CHECK_FALSE(f.provider.lastBuildHasLinkFrom(kSite + position));
            CHECK_FALSE(f.provider.lastBuildHasVolumeAt(kSite + position));
        }
    }

    TEST_CASE("a NavInvoker below a switched-off entity generates no tiles")
    {
        NavmeshFixture f;
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity group = f.make(kSite);
        registry.emplace<components::NameComponent>(group).isActive = false;
        const entt::entity invoker = f.make(glm::vec3(0.0f));
        registry.emplace<components::ParentComponent>(invoker).parent = group;
        registry.emplace<components::NavInvokerComponent>(invoker).generationRadius = 1.0f;

        f.service.update(false, 0.0f);
        CHECK(f.provider.tiledInits == 0);

        registry.get<components::NameComponent>(group).isActive = true;
        f.service.update(false, 0.0f);
        CHECK(f.provider.tiledInits == 1);
    }

    TEST_CASE("a NavInvoker in an open prefab window generates no tiles")
    {
        NavmeshFixture f;
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity window = f.make(kSite);
        registry.emplace<components::PreviewSandboxTagComponent>(window);
        const entt::entity invoker = f.make(glm::vec3(0.0f));
        registry.emplace<components::ParentComponent>(invoker).parent = window;
        registry.emplace<components::NavInvokerComponent>(invoker).generationRadius = 1.0f;

        f.service.update(false, 0.0f);
        CHECK(f.provider.tiledInits == 0);

        registry.remove<components::PreviewSandboxTagComponent>(window); // now an entity of the scene
        f.service.update(false, 0.0f);
        CHECK(f.provider.tiledInits == 1);
    }

    TEST_CASE("an AvoidanceOnly obstacle that goes takes its crowd agent with it")
    {
        NavmeshFixture f;
        f.provider.mesh = true;
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity post = f.makePost(kSite);
        const entt::entity other = f.makePost(kSite + glm::vec3(5.0f, 0.0f, 0.0f));
        f.service.update(true, 0.0f);
        const int agent = f.obstacleOf(post).phantomAgentIndex;
        const int otherAgent = f.obstacleOf(other).phantomAgentIndex;
        REQUIRE(agent >= 0);
        REQUIRE(otherAgent >= 0);
        REQUIRE(f.provider.agentPositions.contains(agent));

        SUBCASE("its entity is deleted") { registry.destroy(post); }
        SUBCASE("its component is removed") { registry.remove<components::NavmeshObstacleComponent>(post); }
        SUBCASE("it is switched off")
        {
            events::navmesh::SetNavmeshObstacleActiveCommand off;
            off.entity = NavmeshFixture::handle(post);
            off.active = false;
            events::EventDispatcher::instance().execute(off);
        }
        f.service.update(true, 0.0f);
        f.service.update(true, 0.0f);
        CHECK_FALSE(f.provider.agentPositions.contains(agent));
        CHECK(f.timesRemoved(agent) == 1);
        CHECK(f.timesRemoved(otherAgent) == 0);
    }

    TEST_CASE("an obstacle that is deleted during a bake does not remove an agent of the new crowd")
    {
        NavmeshFixture f;
        f.provider.mesh = true;
        f.makeGround();
        const entt::entity post = f.makePost(kSite);
        f.service.update(false, 0.0f);
        const int agent = f.obstacleOf(post).phantomAgentIndex;
        REQUIRE(agent >= 0);

        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);
        CHECK(f.timesRemoved(agent) == 1); // out of the old crowd
        scene::EntityRegistry::getRegistry().destroy(post);
        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        f.service.update(false, 0.0f);
        CHECK(f.timesRemoved(agent) == 1); // in the new crowd this index is somebody else
    }

    TEST_CASE("a copy of an AvoidanceOnly obstacle has a crowd agent of its own")
    {
        NavmeshFixture f;
        f.provider.mesh = true;
        const entt::entity post = f.makePost(kSite);
        f.service.update(true, 0.0f);
        const int agent = f.obstacleOf(post).phantomAgentIndex;
        REQUIRE(agent >= 0);

        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity copy = f.make(kSite + glm::vec3(3.0f, 0.0f, 0.0f));
        const components::NavmeshObstacleComponent copied = f.obstacleOf(post);
        registry.emplace<components::NavmeshObstacleComponent>(copy, copied);
        f.service.update(true, 0.0f);
        const int copyAgent = f.obstacleOf(copy).phantomAgentIndex;
        CHECK(copyAgent >= 0);
        CHECK(copyAgent != agent);

        registry.get<components::TransformComponent>(copy).position += glm::vec3(4.0f, 0.0f, 0.0f);
        f.service.update(true, 0.0f);
        CHECK(f.timesRemoved(copyAgent) == 1); // placed again
        CHECK(f.timesRemoved(agent) == 0);
        const int movedAgent = f.obstacleOf(copy).phantomAgentIndex;
        REQUIRE(f.provider.agentPositions.contains(movedAgent));
        CHECK(vecApprox(f.provider.agentPositions[movedAgent], kSite + glm::vec3(7.0f, 0.0f, 0.0f)));
    }

    TEST_CASE("an obstacle in an open prefab window is not in the crowd")
    {
        NavmeshFixture f;
        f.provider.mesh = true;
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity window = f.make(kSite);
        registry.emplace<components::PreviewSandboxTagComponent>(window);
        const entt::entity post = f.makePost(glm::vec3(1.0f, 0.0f, 0.0f));
        registry.emplace<components::ParentComponent>(post).parent = window;

        f.service.update(false, 0.0f);
        CHECK(f.obstacleOf(post).phantomAgentIndex == -1);
        CHECK_FALSE(f.obstacleOf(post).isRegistered);

        registry.remove<components::PreviewSandboxTagComponent>(window); // now an entity of the scene
        f.service.update(false, 0.0f);
        const int agent = f.obstacleOf(post).phantomAgentIndex;
        REQUIRE(agent >= 0);

        registry.emplace<components::PreviewSandboxTagComponent>(window);
        f.service.update(false, 0.0f);
        CHECK(f.timesRemoved(agent) == 1);
        CHECK(f.obstacleOf(post).phantomAgentIndex == -1);
    }

    TEST_CASE("a second bake is refused while one runs; unknown tickets report Unknown")
    {
        NavmeshFixture f;
        f.makeGround();

        const auto first = f.requestBake();
        REQUIRE(first.accepted);

        const auto second = f.requestBake();
        CHECK_FALSE(second.accepted);
        CHECK(second.ticket == 0);
        CHECK(second.error.find("already running") != std::string::npos);

        CHECK(f.outcome(0).state == NavmeshBakeState::Unknown);
        CHECK(f.outcome(first.ticket + 100).state == NavmeshBakeState::Unknown);

        REQUIRE(f.pumpUntilFinished(first.ticket).state == NavmeshBakeState::Succeeded);
        CHECK(f.outcome(first.ticket).state == NavmeshBakeState::Succeeded); // kept after it finished

        const auto third = f.requestBake();
        REQUIRE(third.accepted);
        CHECK(third.ticket > first.ticket);
        CHECK(f.pumpUntilFinished(third.ticket).state == NavmeshBakeState::Succeeded);
    }

    TEST_CASE("a failed build reports Failed with the provider's reason")
    {
        NavmeshFixture f;
        f.makeGround();
        f.provider.buildResult = false;

        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);

        const auto finished = f.pumpUntilFinished(ticket.ticket);
        REQUIRE(finished.state == NavmeshBakeState::Failed);
        CHECK(finished.message == "Rasterization failed");
        CHECK_FALSE(f.status().unsavedChanges);
        CHECK_FALSE(f.status().hasNavmesh);
    }

    TEST_CASE("a bake over terrain that cannot be read is refused, so the old navmesh has no hole")
    {
        NavmeshFixture f;
        f.makeGround();
        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerQueryHandler<events::terrain::GetTerrainBakeGeometryQuery>(
            [](const events::terrain::GetTerrainBakeGeometryQuery&)
            {
                events::terrain::TerrainBakeGeometryResult result;
                events::terrain::TerrainTileGeometryInfo tile;
                tile.tileSize = 32.0f;
                tile.worldOrigin = kSite;
                result.unreadableTiles.push_back(tile);
                tile.worldOrigin = kSite + glm::vec3(3000.0f, 0.0f, 0.0f);
                result.unreadableTiles.push_back(tile);
                return result;
            });
        std::vector<events::navmesh::NavmeshBakeCompleteNotification> finished;
        const auto token = dispatcher.subscribe<events::navmesh::NavmeshBakeCompleteNotification>(
            [&finished](const events::navmesh::NavmeshBakeCompleteNotification& n) { finished.push_back(n); });

        types::NavmeshBakeSettings settings = collidersOnly();
        settings.includeTerrain = true;
        events::navmesh::NavmeshBakeBounds bounds;
        bounds.min = kSite - glm::vec3(5.0f);
        bounds.max = kSite + glm::vec3(5.0f);
        const auto ticket = f.requestBake(bounds, settings);
        CHECK_FALSE(ticket.accepted);
        CHECK(ticket.error.starts_with("1 terrain tile(s) cannot be read"));
        const auto wholeScene = f.requestBake(std::nullopt, settings);
        CHECK_FALSE(wholeScene.accepted);
        CHECK(wholeScene.error.starts_with("2 terrain tile(s) cannot be read"));
        CHECK(f.provider.buildCalls() == 0);
        REQUIRE(finished.size() == 2);
        CHECK_FALSE(finished[0].success);
        CHECK(finished[0].message == ticket.error);

        // Away from both tiles there is nothing to refuse.
        f.make(kSite + glm::vec3(500.0f, 0.0f, 0.0f));
        auto& collider = scene::EntityRegistry::getRegistry().emplace<components::ColliderComponent>(f.entities.back());
        collider.shape = components::ColliderShape::Box;
        collider.size = glm::vec3(20.0f, 1.0f, 20.0f);
        bounds.min.x += 500.0f;
        bounds.max.x += 500.0f;
        const auto other = f.requestBake(bounds, settings);
        CHECK(other.accepted);
        CHECK(f.pumpUntilFinished(other.ticket).state == NavmeshBakeState::Succeeded);
        dispatcher.unsubscribe(token);
    }

    TEST_CASE("a bake with nothing to rasterize or invalid input is refused at request time")
    {
        NavmeshFixture f;

        events::navmesh::NavmeshBakeBounds empty;
        empty.min = kSite + glm::vec3(2000.0f, -1.0f, 2000.0f);
        empty.max = kSite + glm::vec3(2010.0f, 1.0f, 2010.0f);
        const auto nothing = f.requestBake(empty);
        CHECK_FALSE(nothing.accepted);
        CHECK(nothing.error == "No geometry inside the bake bounds");

        events::navmesh::NavmeshBakeBounds flat;
        flat.min = kSite;
        flat.max = kSite + glm::vec3(5.0f, 0.0f, 5.0f); // no height
        const auto degenerate = f.requestBake(flat);
        CHECK_FALSE(degenerate.accepted);
        CHECK(degenerate.error.find("empty") != std::string::npos);

        events::navmesh::NavmeshBakeBounds infinite;
        infinite.min = glm::vec3(-std::numeric_limits<float>::infinity());
        infinite.max = kSite;
        CHECK_FALSE(f.requestBake(infinite).accepted);

        types::NavmeshBakeSettings broken = collidersOnly();
        broken.cellSize = 0.0f;
        const auto badSettings = f.requestBake(std::nullopt, broken);
        CHECK_FALSE(badSettings.accepted);
        CHECK(badSettings.error.find("cellSize") != std::string::npos);

        CHECK(f.provider.buildCalls() == 0);
        CHECK_FALSE(f.status().bakeRunning);
    }

    TEST_CASE("bounds limit the bake to the box; its Y range is a floor and a ceiling")
    {
        NavmeshFixture f;
        f.makeGround(); // x, z in kSite +- 10, y in -0.5 .. 0.5

        events::navmesh::NavmeshBakeBounds box;
        box.min = kSite + glm::vec3(0.0f, -1.0f, 0.0f);
        box.max = kSite + glm::vec3(5.0f, 0.25f, 5.0f);
        const auto ticket = f.requestBake(box);
        REQUIRE(ticket.accepted);
        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);

        const auto geometry = f.provider.lastGeometry();
        CHECK(geometry.getTriangleCount() == 12); // the ground box, nothing else near kSite
        CHECK(vecApprox(geometry.boundsMin, kSite + glm::vec3(0.0f, -0.5f, 0.0f)));
        CHECK(vecApprox(geometry.boundsMax, kSite + glm::vec3(5.0f, 0.25f, 5.0f)));
    }

    TEST_CASE("NavmeshAgent data round-trips, rejects unusable values and reaches the crowd agent")
    {
        NavmeshFixture f;
        const entt::entity agent = f.makeAgent(kSite);

        const auto defaults = f.agentData(agent);
        REQUIRE(defaults.has_value());
        const components::NavmeshAgentComponent fresh;
        CHECK(defaults->radius == doctest::Approx(fresh.radius));
        CHECK(defaults->stoppingDistance == doctest::Approx(fresh.stoppingDistance));
        CHECK(defaults->avoidanceQuality == fresh.avoidanceQuality);
        CHECK_FALSE(defaults->inCrowd);

        services::NavmeshAgentData data = *defaults;
        data.radius = 0.6f;
        data.height = 1.8f;
        data.baseOffset = -0.25f; // negative offsets are allowed
        data.maxSpeed = 5.0f;
        data.maxAcceleration = 12.0f;
        data.turnSpeed = 270.0f;
        data.stoppingDistance = 1.5f;
        data.avoidanceQuality = 1;
        data.rootMotionDriven = true;
        data.rootMotionSpeedScale = 1.25f;
        REQUIRE(f.setAgentData(agent, data));

        const auto stored = f.agentData(agent);
        REQUIRE(stored.has_value());
        CHECK(stored->radius == doctest::Approx(0.6f));
        CHECK(stored->height == doctest::Approx(1.8f));
        CHECK(stored->baseOffset == doctest::Approx(-0.25f));
        CHECK(stored->maxSpeed == doctest::Approx(5.0f));
        CHECK(stored->maxAcceleration == doctest::Approx(12.0f));
        CHECK(stored->turnSpeed == doctest::Approx(270.0f));
        CHECK(stored->stoppingDistance == doctest::Approx(1.5f));
        CHECK(stored->avoidanceQuality == 1);
        CHECK(stored->rootMotionDriven);
        CHECK(stored->rootMotionSpeedScale == doctest::Approx(1.25f));

        SUBCASE("unusable values are refused and change nothing")
        {
            auto bad = data;
            bad.radius = 0.0f;
            CHECK_FALSE(f.setAgentData(agent, bad));
            bad = data;
            bad.height = -1.0f;
            CHECK_FALSE(f.setAgentData(agent, bad));
            bad = data;
            bad.avoidanceQuality = 4;
            CHECK_FALSE(f.setAgentData(agent, bad));
            bad = data;
            bad.stoppingDistance = -0.1f;
            CHECK_FALSE(f.setAgentData(agent, bad));
            bad = data;
            bad.maxSpeed = std::numeric_limits<float>::quiet_NaN();
            CHECK_FALSE(f.setAgentData(agent, bad));
            bad = data;
            bad.baseOffset = std::numeric_limits<float>::infinity();
            CHECK_FALSE(f.setAgentData(agent, bad));
            CHECK(f.agentData(agent)->radius == doctest::Approx(0.6f));
        }

        SUBCASE("an agent in the crowd takes the new shape, speed and avoidance at once")
        {
            f.registerAgent(agent);
            REQUIRE(f.agentData(agent)->inCrowd);
            REQUIRE_FALSE(f.provider.configs.empty());
            CHECK(f.provider.configs.back().second.avoidanceQuality == 1); // applied at registration

            data.radius = 0.4f;
            data.maxSpeed = 2.0f;
            data.avoidanceQuality = 2;
            REQUIRE(f.setAgentData(agent, data));
            const auto& pushed = f.provider.configs.back();
            CHECK(pushed.first == f.agentOf(agent).crowdAgentIndex);
            CHECK(pushed.second.radius == doctest::Approx(0.4f));
            CHECK(pushed.second.height == doctest::Approx(1.8f));
            CHECK(pushed.second.maxSpeed == doctest::Approx(2.0f));
            CHECK(pushed.second.maxAcceleration == doctest::Approx(12.0f));
            CHECK(pushed.second.avoidanceQuality == 2);
        }

        SUBCASE("an entity without the component has no data")
        {
            const entt::entity plain = f.make(kSite);
            CHECK_FALSE(f.agentData(plain).has_value());
            CHECK_FALSE(f.setAgentData(plain, data));
        }
    }

    TEST_CASE("registration: the crowd gets the navmesh surface point and the agent turns dynamic")
    {
        NavmeshFixture f;
        const entt::entity agent = f.makeAgent(kSite + glm::vec3(0.0f, 1.0f, 0.0f));
        f.agentOf(agent).baseOffset = 1.0f; // a capsule whose pivot is its centre

        f.registerAgent(agent);
        const int index = f.agentOf(agent).crowdAgentIndex;
        REQUIRE(index >= 0);
        CHECK(f.agentOf(agent).isActive);
        CHECK(vecApprox(f.provider.agentPositions[index], kSite)); // spawned on the surface

        REQUIRE(f.staticWrites.size() == 1);
        CHECK(f.staticWrites[0].first == NavmeshFixture::handle(agent).id);
        CHECK_FALSE(f.staticWrites[0].second);

        // Write-back: the transform sits baseOffset above the point the crowd moved.
        f.provider.agentPositions[index] = kSite + glm::vec3(3.0f, 0.0f, 0.0f);
        f.service.update(true, 0.016f);
        const auto& transform = scene::EntityRegistry::getRegistry().get<components::TransformComponent>(agent);
        CHECK(vecApprox(transform.position, kSite + glm::vec3(3.0f, 1.0f, 0.0f)));

        // VK-1931: paused Play (no game time) holds the agent, the next running frame moves it.
        f.provider.agentPositions[index] = kSite + glm::vec3(5.0f, 0.0f, 0.0f);
        f.service.update(true, 0.0f);
        CHECK(vecApprox(transform.position, kSite + glm::vec3(3.0f, 1.0f, 0.0f)));
        f.service.update(true, 0.016f);
        CHECK(vecApprox(transform.position, kSite + glm::vec3(5.0f, 1.0f, 0.0f)));
    }

    TEST_CASE("VK-1931: a tile rebuilt while Play is paused is not written to the project")
    {
        const fs::path directory = fs::temp_directory_path() / "vf_test_nav_paused_play";
        std::error_code ignored;
        fs::remove_all(directory, ignored);
        fs::create_directories(directory);
        const auto writtenTiles = [&directory]
        {
            int count = 0;
            for (const auto& entry : fs::directory_iterator(directory))
                count += entry.path().extension() == ".vfNavTile" ? 1 : 0;
            return count;
        };

        {
            NavmeshFixture f;
            f.provider.mesh = true;
            f.provider.buildsTiles = true;
            // No scene root, so the load does not register the temporary index as an asset.
            events::EventDispatcher::instance().registerQueryHandler<events::scene::GetRootEntityQuery>(
                [](const events::scene::GetRootEntityQuery&) { return services::EntityHandle::invalid(); });
            navigation::NavmeshTileIndex index;
            index.settings = collidersOnly();
            REQUIRE(navigation::NavmeshTileCache(directory.string()).saveIndex(index));
            REQUIRE(f.service.loadNavmeshTiled(directory.string()));

            f.makeGround();
            const entt::entity crate = f.make(kSite);
            scene::EntityRegistry::getRegistry().emplace<components::NavmeshObstacleComponent>(crate).enabled = false;

            // An obstacle that turns active rebuilds the tiles under it.
            const auto rebuildTiles = [&](bool playMode)
            {
                events::navmesh::SetNavmeshObstacleActiveCommand activate;
                activate.entity = NavmeshFixture::handle(crate);
                activate.active = false;
                events::EventDispatcher::instance().execute(activate);
                activate.active = true;
                events::EventDispatcher::instance().execute(activate);

                const int before = f.provider.addedTiles;
                for (int frame = 0; frame < kMaxPumpFrames && f.provider.addedTiles == before; ++frame)
                {
                    f.service.update(playMode, 0.0f);
                    std::this_thread::yield();
                }
                return f.provider.addedTiles > before;
            };

            REQUIRE(rebuildTiles(/*playMode=*/true));
            CHECK(writtenTiles() == 0);
            REQUIRE(rebuildTiles(/*playMode=*/false)); // Edit mode still saves
            CHECK(writtenTiles() > 0);
            f.service.clearNavmesh(); // waits for the bakes still running
        }
        fs::remove_all(directory, ignored);
    }

    TEST_CASE("VK-1979: a navmesh without tile files does not write into the folder of the one before it")
    {
        const fs::path directory = fs::temp_directory_path() / "vf_test_nav_old_folder";
        std::error_code ignored;
        fs::remove_all(directory, ignored);
        fs::create_directories(directory);
        {
            NavmeshFixture f;
            f.provider.mesh = true;
            f.provider.buildsTiles = true;
            // No scene root, so the load does not register the temporary index as an asset.
            events::EventDispatcher::instance().registerQueryHandler<events::scene::GetRootEntityQuery>(
                [](const events::scene::GetRootEntityQuery&) { return services::EntityHandle::invalid(); });
            navigation::NavmeshTileIndex index;
            index.settings = collidersOnly();
            REQUIRE(navigation::NavmeshTileCache(directory.string()).saveIndex(index));
            REQUIRE(f.service.loadNavmeshTiled(directory.string()));
            f.makeGround();

            SUBCASE("a scene bake")
            {
                const auto ticket = f.requestBake();
                REQUIRE(ticket.accepted);
                REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
            }
            SUBCASE("a navmesh in one file")
            {
                const std::string file = (directory / "old.vfNavmesh").string();
                REQUIRE(f.service.saveNavmesh(file));
                REQUIRE(f.service.loadNavmesh(file));
            }

            events::brush::BrushAppliedNotification brush; // changes a tile and the four around it
            brush.position = kSite;
            events::EventDispatcher::instance().publish(brush);
            const int before = f.provider.addedTiles;
            for (int frame = 0; frame < kMaxPumpFrames && f.provider.addedTiles < before + 5; ++frame)
            {
                f.service.update(false, 0.0f);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            CHECK(f.provider.addedTiles == before + 5);
            for (const auto& entry : fs::recursive_directory_iterator(directory))
                CHECK(entry.path().extension() != ".vfNavTile");
            f.service.clearNavmesh();
        }
        fs::remove_all(directory, ignored);
    }

    TEST_CASE("VK-1979: Stop builds the tiles of Play again when the navmesh was not saved")
    {
        NavmeshFixture f;
        stubSceneLoadCommands();
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        ClosedScene closedScene{*sceneGraph};
        services::ScenePersistenceService persistence(sceneGraph, nullptr);
        auto& dispatcher = events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();
        dispatcher.registerQueryHandler<events::scene::GetRootEntityQuery>(
            [&](const events::scene::GetRootEntityQuery&)
            { return services::internal::toHandle(sceneGraph->GetRoot().getHandle()); });

        f.makeFloor(kSite); // not in the scene graph, so Stop leaves it
        scene::Entity wall("Wall");
        sceneGraph->addChild(sceneGraph->GetRoot(), wall);
        const entt::entity wallId = wall.getHandle();
        registry.get<components::TransformComponent>(wallId).position = kSite;
        registry.emplace_or_replace<components::NavmeshObstacleComponent>(wallId);
        f.bakeScene();
        CHECK(f.rebuild().empty());
        REQUIRE(f.status().unsavedChanges);
        REQUIRE(persistence.captureSnapshot());

        f.service.update(true, 0.016f);
        events::scene::EntityDeletedNotification gone;
        gone.entity = NavmeshFixture::handle(wallId);
        dispatcher.publish(gone);
        sceneGraph->removeEntity(wall);
        for (int frame = 0; frame < 200; ++frame)
        {
            f.service.update(true, 0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        auto built = f.provider.takeBuiltTiles();
        REQUIRE(built.contains(tileAt(kSite)));
        const int floorTriangles = built[tileAt(kSite)].triangles;

        REQUIRE(persistence.restoreSnapshot());
        persistence.update();
        CHECK(registry.view<components::NavmeshObstacleComponent>().size() == 1);
        built = f.rebuild();
        REQUIRE(built.contains(tileAt(kSite)));
        CHECK(built[tileAt(kSite)].triangles == floorTriangles + 12); // the wall is back
        CHECK(f.rebuild().empty());
    }

    TEST_CASE("VK-1979: an edit that is not built when Play starts reaches the files after Stop")
    {
        const fs::path directory = fs::temp_directory_path() / "vf_test_nav_edit_then_play";
        std::error_code ignored;
        fs::remove_all(directory, ignored);
        {
            NavmeshFixture f;
            // No scene root, so the save does not register the temporary index as an asset.
            events::EventDispatcher::instance().registerQueryHandler<events::scene::GetRootEntityQuery>(
                [](const events::scene::GetRootEntityQuery&) { return services::EntityHandle::invalid(); });
            f.makeFloor(kSite);
            f.bakeScene();
            REQUIRE(f.service.saveNavmeshTiled(directory.string()));

            events::scene::AddNavmeshObstacleComponentCommand obstacle;
            obstacle.entity = NavmeshFixture::handle(f.make(kSite));
            REQUIRE(events::EventDispatcher::instance().execute(obstacle));
            SUBCASE("its tile is known") { f.service.update(false, 0.0f); }
            SUBCASE("it is from the last frame before Play") {}

            for (int frame = 0; frame < 200; ++frame)
            {
                f.service.update(true, 0.016f);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            CHECK(f.provider.takeBuiltTiles().contains(tileAt(kSite)));
            const auto writtenTiles = [&directory]
            {
                int count = 0;
                for (const auto& entry : fs::recursive_directory_iterator(directory))
                    count += entry.path().extension() == ".vfNavTile" ? 1 : 0;
                return count;
            };
            CHECK(writtenTiles() == 0);

            REQUIRE(f.service.loadNavmeshTiled(directory.string())); // Stop loads the scene again
            CHECK((f.rebuiltTiles() == Tiles{tileAt(kSite)}));
            CHECK(writtenTiles() == 1);
            f.service.clearNavmesh();
        }
        fs::remove_all(directory, ignored);
    }

    TEST_CASE("VK-1979: a navmesh whose index cannot be read leaves the one in use as it is")
    {
        NavmeshFixture f;
        f.makeFloor(kSite);
        auto settings = collidersOnly();
        settings.agentRadius = 0.77f;
        f.bakeScene(settings);
        CHECK_FALSE(f.service.loadNavmeshTiled((fs::temp_directory_path() / "vf_test_nav_no_such_folder").string()));
        CHECK(f.provider.hasNavmesh());
        CHECK(f.status().settings.agentRadius == 0.77f);
        CHECK(f.status().unsavedChanges);
    }

    TEST_CASE("VK-1979: a tile that changes during a scene bake is rebuilt after it")
    {
        NavmeshFixture f;
        f.provider.mesh = true;
        f.provider.buildsTiles = true;
        f.makeGround();
        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);

        events::brush::BrushAppliedNotification brush;
        brush.position = kSite;
        events::EventDispatcher::instance().publish(brush);
        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        const int before = f.provider.addedTiles;
        for (int frame = 0; frame < kMaxPumpFrames && f.provider.addedTiles < before + 5; ++frame)
        {
            f.service.update(false, 0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(f.provider.addedTiles == before + 5);
        f.service.clearNavmesh();
    }

    // Its navmesh would be the one of the game, and after Stop a Save would write it over the scene's own.
    TEST_CASE("VK-1979: a scene bake is refused in Play")
    {
        NavmeshFixture f;
        f.makeFloor(kSite);
        f.provider.mesh = true;
        const entt::entity unit = f.makeAgent(kSite);
        f.service.update(true, 0.016f);
        f.registerAgent(unit);

        auto& dispatcher = events::EventDispatcher::instance();
        SUBCASE("from the Navigation window")
        {
            events::navmesh::BakeNavmeshCommand bake;
            bake.settings = collidersOnly();
            dispatcher.execute(bake);
        }
        SUBCASE("of all tiles")
        {
            events::navmesh::BakeAllTilesCommand bake;
            bake.settings = collidersOnly();
            dispatcher.execute(bake);
        }
        SUBCASE("with a ticket")
        {
            const auto ticket = f.requestBake();
            CHECK_FALSE(ticket.accepted);
            CHECK(ticket.error.find("edit-mode only") != std::string::npos);
        }
        CHECK_FALSE(f.status().bakeRunning);
        for (int frame = 0; frame < 50; ++frame)
        {
            f.service.update(true, 0.0f); // also while paused
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(f.provider.buildCalls() == 0);
        CHECK(f.provider.removedAgents.empty());
        CHECK_FALSE(f.status().unsavedChanges);

        f.service.update(false, 0.0f);
        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);
        CHECK(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
    }

    TEST_CASE("VK-1979: no tile is rebuilt while a scene bake runs")
    {
        JobSystemScope jobSystem;
        NavmeshFixture f;
        ReleasedBake released{f.provider.holdBake};

        f.provider.mesh = true;
        f.provider.buildsTiles = true;
        f.makeFloor(kSite);
        f.provider.holdBake = true;
        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);

        events::brush::BrushAppliedNotification brush; // changes a tile and the four around it
        brush.position = kSite;
        events::EventDispatcher::instance().publish(brush);
        CHECK(f.rebuild().empty()); // the bake would put its own older tile over a new one
        REQUIRE(f.outcome(ticket.ticket).state == NavmeshBakeState::Running);

        f.provider.holdBake = false;
        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        CHECK(f.rebuiltTiles().contains(tileAt(kSite)));
    }

    TEST_CASE("VK-1969: a link, area volume or obstacle that an edit brings is built into the navmesh")
    {
        NavmeshFixture f;
        auto& dispatcher = events::EventDispatcher::instance();
        const Tile tile = tileAt(kSite);
        f.makeFloor(kSite);
        const entt::entity holder = f.make(kSite);
        f.bakeScene();
        CHECK(f.rebuild().empty());

        SUBCASE("as a component of an entity that is there")
        {
            events::scene::AddOffMeshLinkComponentCommand link;
            link.entity = NavmeshFixture::handle(holder);
            REQUIRE(dispatcher.execute(link));
            auto built = f.rebuild();
            REQUIRE(built.size() == 1);
            REQUIRE(built.contains(tile));
            CHECK(built[tile].links.size() == 1);
            const int floorTriangles = built[tile].triangles;

            events::scene::AddNavmeshModifierVolumeComponentCommand volume;
            volume.entity = NavmeshFixture::handle(holder);
            REQUIRE(dispatcher.execute(volume));
            built = f.rebuild();
            REQUIRE(built.size() == 1);
            REQUIRE(built.contains(tile));
            CHECK(built[tile].volumes.size() == 1);

            events::scene::AddNavmeshObstacleComponentCommand obstacle;
            obstacle.entity = NavmeshFixture::handle(holder);
            REQUIRE(dispatcher.execute(obstacle));
            built = f.rebuild();
            REQUIRE(built.size() == 1);
            REQUIRE(built.contains(tile));
            CHECK(built[tile].triangles == floorTriangles + 12); // the box of the obstacle
        }
        SUBCASE("below the root of a paste, or of a delete that is undone")
        {
            const entt::entity pasted = f.make(kSite);
            f.makeSources(glm::vec3(0.0f), f.make(glm::vec3(0.0f)));
            f.makeSources(glm::vec3(1.0f, 0.0f, 1.0f), pasted);
            events::scene::EntityCreatedNotification created;
            created.entity = NavmeshFixture::handle(pasted);
            dispatcher.publish(created);
            auto built = f.rebuild();
            REQUIRE(built.size() == 1); // not the tile of the other parent at the origin
            REQUIRE(built.contains(tile));
            CHECK(built[tile].links.size() == 1);
            CHECK(built[tile].volumes.size() == 1);
        }
        SUBCASE("below the root of a prefab")
        {
            const entt::entity prefab = f.make(kSite);
            f.makeSources(glm::vec3(1.0f, 0.0f, 1.0f), prefab);
            events::scene::PrefabInstantiatedNotification placed;
            placed.rootEntity = NavmeshFixture::handle(prefab);
            dispatcher.publish(placed);
            CHECK((f.rebuiltTiles() == Tiles{tile}));
        }
        CHECK(f.rebuild().empty());
    }

    TEST_CASE("a ledge gets its drop links for every agent radius")
    {
        for (const float radius : {0.2f, 0.25f, 0.4f, 0.6f, 0.8f})
        {
            CAPTURE(radius);
            NavmeshFixture f;
            f.makeFloor(kSite);
            auto settings = collidersOnly();
            settings.autoGenerateDropLinks = true;
            settings.agentRadius = radius;
            f.bakeScene(settings);
            f.provider.ledgeHeight = 3.0f;
            f.bakeScene(settings); // finds the ledge on the navmesh of the first one
            for (const glm::vec2 side : {glm::vec2(2.0f, 0.0f), {-2.0f, 0.0f}, {0.0f, 2.0f}, {0.0f, -2.0f}})
                CHECK(f.provider.lastBuildHasLinkFrom(kSite + glm::vec3(side.x, 3.0f, side.y)));
        }
    }

    TEST_CASE("VK-1969: a tile that is built again keeps its generated drop links")
    {
        const fs::path directory = fs::temp_directory_path() / "vf_test_nav_drop_links";
        std::error_code ignored;
        fs::remove_all(directory, ignored);
        {
            NavmeshFixture f;
            // No scene root, so the save does not register the temporary index as an asset.
            events::EventDispatcher::instance().registerQueryHandler<events::scene::GetRootEntityQuery>(
                [](const events::scene::GetRootEntityQuery&) { return services::EntityHandle::invalid(); });
            f.makeFloor(kSite);
            const entt::entity holder = f.make(kSite);
            auto settings = collidersOnly();
            settings.autoGenerateDropLinks = true;
            f.bakeScene(settings);
            f.provider.ledgeHeight = 3.0f;
            f.bakeScene(settings); // finds the ledge on the navmesh of the first one
            const glm::vec3 edge = kSite + glm::vec3(2.0f, 3.0f, 0.0f);
            REQUIRE(f.provider.lastBuildHasLinkFrom(edge));

            // The drop links that the tile of the ledge is built with after an edit there
            const auto dropLinks = [&f]
            {
                events::brush::BrushAppliedNotification brush; // changes a tile and the four around it
                brush.position = kSite;
                events::EventDispatcher::instance().publish(brush);
                const auto built = f.rebuild();
                REQUIRE(built.contains(tileAt(kSite)));
                std::vector<navigation::NavmeshOffMeshConnection> found;
                for (const auto& [tile, build] : built)
                {
                    for (const auto& link : build.links)
                    {
                        CHECK((tile == tileAt(link.start)));
                        if (link.areaType == types::NAVMESH_AREA_DROP)
                            found.push_back(link);
                    }
                }
                return found;
            };

            const auto links = dropLinks();
            REQUIRE(links.size() == 4); // one for each edge of the ledge
            const auto link = std::ranges::find_if(links, [&](const auto& item) { return vecApprox(item.start, edge); });
            REQUIRE((link != links.end()));
            CHECK(vecApprox(link->end, kSite + glm::vec3(2.5f, 0.0f, 0.0f)));

            events::scene::AddOffMeshLinkComponentCommand add;
            add.entity = NavmeshFixture::handle(holder);
            REQUIRE(events::EventDispatcher::instance().execute(add));
            const auto built = f.rebuild();
            REQUIRE(built.contains(tileAt(kSite)));
            CHECK(built.at(tileAt(kSite)).links.size() == 5);

            f.provider.buildsTiles = false; // an obstacle covers all of the tile
            (void)dropLinks();
            f.provider.buildsTiles = true; // and leaves
            CHECK(dropLinks().size() == 4);

            REQUIRE(f.service.saveNavmeshTiled(directory.string()));
            CHECK(dropLinks().size() == 4);
            f.service.clearNavmesh();
            f.provider.mesh = true; // the load brings it
            REQUIRE(f.service.loadNavmeshTiled(directory.string()));
            CHECK(dropLinks().size() == 4);

            SUBCASE("a bake without the option has none") { f.bakeScene(); }
            SUBCASE("a navmesh in one file does not get those of the one before it")
            {
                const std::string file = (directory / "single.vfNavmesh").string();
                REQUIRE(f.service.saveNavmesh(file));
                REQUIRE(f.service.loadNavmesh(file));
            }
            CHECK(dropLinks().empty());
        }
        fs::remove_all(directory, ignored);
    }

    TEST_CASE("VK-1969: what came with a loaded scene or sector is in the navmesh already")
    {
        const fs::path directory = fs::temp_directory_path() / "vf_test_nav_loaded_sources";
        std::error_code ignored;
        fs::remove_all(directory, ignored);
        fs::create_directories(directory);
        {
            NavmeshFixture f;
            f.provider.mesh = true;
            f.provider.buildsTiles = true;
            // No scene root, so the load does not register the temporary index as an asset.
            events::EventDispatcher::instance().registerQueryHandler<events::scene::GetRootEntityQuery>(
                [](const events::scene::GetRootEntityQuery&) { return services::EntityHandle::invalid(); });
            f.makeFloor(kSite);
            const entt::entity inScene = f.makeSources(kSite);
            events::scene::EntityCreatedNotification created; // an edit of the scene that these files are of
            created.entity = NavmeshFixture::handle(inScene);
            events::EventDispatcher::instance().publish(created);

            navigation::NavmeshTileIndex index;
            index.settings = collidersOnly();
            REQUIRE(navigation::NavmeshTileCache(directory.string()).saveIndex(index));
            REQUIRE(f.service.loadNavmeshTiled(directory.string()));
            CHECK(f.rebuild().empty());

            const entt::entity inSector = f.makeSources(kSite - glm::vec3(6.0f, 0.0f, 6.0f));
            CHECK(f.rebuild().empty());

            scene::EntityRegistry::getRegistry().get<components::TransformComponent>(inSector).position.x += 2.0f;
            CHECK((f.rebuiltTiles() == Tiles{tileAt(kSite)}));
            f.service.clearNavmesh();
        }
        fs::remove_all(directory, ignored);
    }

    TEST_CASE("VK-1969: what an edit takes away leaves the navmesh, a sector that streams out does not")
    {
        NavmeshFixture f;
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = events::EventDispatcher::instance();
        const Tile tile = tileAt(kSite);
        f.makeFloor(kSite);
        const entt::entity group = f.makeSources(kSite);
        const entt::entity part = f.makeSources(glm::vec3(1.0f, 0.0f, 1.0f), group);
        f.bakeScene();
        REQUIRE(f.rebuild().empty());

        const auto announce = [&dispatcher](entt::entity entity, bool streamedOut)
        {
            events::scene::EntityDeletedNotification deleted;
            deleted.entity = NavmeshFixture::handle(entity);
            deleted.streamedOut = streamedOut;
            dispatcher.publish(deleted);
        };
        const auto destroyBoth = [&]
        {
            registry.destroy(part);
            registry.destroy(group);
        };

        SUBCASE("its entities are deleted")
        {
            announce(group, false);
            announce(part, false);
            destroyBoth();
            auto built = f.rebuild();
            REQUIRE(built.size() == 1);
            REQUIRE(built.contains(tile));
            CHECK(built[tile].links.empty());
            CHECK(built[tile].volumes.empty());
            CHECK(built[tile].triangles == 12); // the floor
        }
        SUBCASE("its components are removed")
        {
            registry.remove<components::OffMeshLinkComponent>(part);
            CHECK((f.rebuiltTiles() == Tiles{tile}));
            registry.remove<components::NavmeshModifierVolumeComponent>(part);
            CHECK((f.rebuiltTiles() == Tiles{tile}));
            registry.remove<components::NavmeshObstacleComponent>(part);
            CHECK((f.rebuiltTiles() == Tiles{tile}));
        }
        SUBCASE("its sector streams out")
        {
            announce(group, true); // the loader names the root only
            destroyBoth();
        }
        SUBCASE("its scene is closed") { destroyBoth(); }
        CHECK(f.rebuild().empty());
    }

    TEST_CASE("VK-1969: an edited link, area volume or obstacle is built again where it was and where it is")
    {
        NavmeshFixture f;
        auto& registry = scene::EntityRegistry::getRegistry();
        const glm::vec3 apart(96.0f, 0.0f, 0.0f); // three tiles further
        const Tile here = tileAt(kSite);
        const Tile there = tileAt(kSite + apart);
        f.makeFloor(kSite);
        f.makeFloor(kSite + apart);
        const entt::entity entity = f.make(kSite);

        SUBCASE("a link")
        {
            auto& link = registry.emplace<components::OffMeshLinkComponent>(entity);
            f.bakeScene();
            const std::vector<std::pair<std::string, std::function<void()>>> edits{
                {"end", [&] { link.endOffset = apart; }},
                {"radius", [&] { link.radius = 0.5f; }},
                {"type", [&] { link.linkType = components::OffMeshLinkType::Climb; }},
                {"direction", [&] { link.direction = components::OffMeshLinkDirection::Bidirectional; }},
                {"area", [&] { link.areaType = 3; }},
                {"flags", [&] { link.polyFlags = 2; }},
            };
            for (const auto& [name, edit] : edits)
            {
                CAPTURE(name);
                edit();
                CHECK((f.rebuiltTiles() == Tiles{here}));
            }
            link.startOffset = apart;
            auto built = f.rebuild();
            CHECK(built.size() == 2);
            CHECK(built[here].links.empty());
            REQUIRE(built[there].links.size() == 1);
            CHECK(built[there].links[0].radius == 0.5f);
        }
        SUBCASE("a volume")
        {
            auto& volume = registry.emplace<components::NavmeshModifierVolumeComponent>(entity);
            f.bakeScene();
            volume.areaType = 2;
            CHECK((f.rebuiltTiles() == Tiles{here}));
            volume.shape = components::NavmeshModifierVolumeShape::Cylinder;
            CHECK((f.rebuiltTiles() == Tiles{here}));
            volume.offset = apart;
            CHECK((f.rebuiltTiles() == Tiles{here, there}));
            volume.size = glm::vec3(10.0f, 4.0f, 4.0f); // 2 units over the edges at 8
            CHECK((f.rebuiltTiles() == Tiles{there, {there.first + 1, there.second}, {there.first, there.second + 1},
                                             {there.first + 1, there.second + 1}}));
        }
        SUBCASE("an obstacle")
        {
            auto& wall = registry.emplace<components::NavmeshObstacleComponent>(entity);
            auto& transform = registry.get<components::TransformComponent>(entity);
            wall.size = glm::vec3(8.0f, 2.0f, 1.0f);
            transform.rotation.y = 45.0f;
            f.bakeScene();

            transform.rotation.y = -45.0f; // the box around it stays the same
            CHECK((f.rebuiltTiles() == Tiles{here}));
            transform.scale.x = 1.5f;
            CHECK((f.rebuiltTiles() == Tiles{here}));
            wall.size.y = 2.1f; // less than its movement threshold of 0.5
            CHECK((f.rebuiltTiles() == Tiles{here}));

            transform.position.z -= 0.4f;
            CHECK(f.rebuild().empty());
            transform.position.z -= 0.4f;
            CHECK((f.rebuiltTiles() == Tiles{here}));
            transform.position += apart;
            CHECK((f.rebuiltTiles() == Tiles{here, there}));
        }
        CHECK(f.rebuild().empty());
    }

    TEST_CASE("VK-1969: an obstacle beside the edge of its tile is built into the next tile too")
    {
        NavmeshFixture f;
        f.makeFloor(kSite);
        const glm::vec3 beside = kSite + glm::vec3(7.0f, 0.0f, 0.0f); // half a unit to the edge
        const entt::entity crate = f.make(beside);
        auto& obstacle = scene::EntityRegistry::getRegistry().emplace<components::NavmeshObstacleComponent>(crate);
        f.bakeScene();

        const Tile tile = tileAt(kSite);
        const Tile next{tile.first + 1, tile.second};
        obstacle.size.y = 3.0f;
        auto built = f.rebuild();
        REQUIRE(built.size() == 2);
        CHECK(built[tile].triangles == 24); // floor and crate
        CHECK(built[next].triangles == 24);
    }

    TEST_CASE("VK-1969: an obstacle that switches between Carve and AvoidanceOnly changes the ground and the crowd")
    {
        NavmeshFixture f;
        const Tile tile = tileAt(kSite);
        f.makeFloor(kSite);
        const entt::entity post = f.makePost(kSite);
        f.bakeScene();
        const int agent = f.obstacleOf(post).phantomAgentIndex;
        REQUIRE(agent >= 0);
        CHECK(f.provider.agentRadii[agent] == 0.5f);

        f.obstacleOf(post).size = glm::vec3(3.0f, 2.0f, 1.0f);
        CHECK(f.rebuild().empty()); // it carves nothing
        CHECK(f.timesRemoved(agent) == 1);
        const int larger = f.obstacleOf(post).phantomAgentIndex;
        REQUIRE(larger != agent);
        CHECK(f.provider.agentRadii[larger] == 1.5f);

        f.obstacleOf(post).mode = components::NavmeshObstacleMode::Carve;
        auto built = f.rebuild();
        REQUIRE(built.size() == 1);
        CHECK(built[tile].triangles == 24); // floor and post
        CHECK(f.timesRemoved(larger) == 1);
        CHECK(f.obstacleOf(post).phantomAgentIndex == -1);
        CHECK_FALSE(f.obstacleOf(post).isRegistered);

        f.obstacleOf(post).mode = components::NavmeshObstacleMode::AvoidanceOnly;
        built = f.rebuild();
        REQUIRE(built.size() == 1);
        CHECK(built[tile].triangles == 12);
        CHECK(f.provider.agentPositions.contains(f.obstacleOf(post).phantomAgentIndex));
    }

    TEST_CASE("VK-1969: a placement ghost carves nothing until it is switched on; switched off it frees its ground")
    {
        NavmeshFixture f;
        const Tile tile = tileAt(kSite);
        f.makeFloor(kSite);
        f.bakeScene();

        const entt::entity ghost = f.make(kSite);
        scene::EntityRegistry::getRegistry().emplace<components::NavmeshObstacleComponent>(ghost);
        events::scene::PrefabInstantiatedNotification placed;
        placed.rootEntity = NavmeshFixture::handle(ghost);
        events::EventDispatcher::instance().publish(placed);
        f.switchObstacle(ghost, false);
        CHECK(f.rebuild().empty());
        scene::EntityRegistry::getRegistry().get<components::TransformComponent>(ghost).position.x -= 5.0f;
        CHECK(f.rebuild().empty());

        f.switchObstacle(ghost, true);
        auto built = f.rebuild();
        REQUIRE(built.size() == 1);
        CHECK(built[tile].triangles == 24);
        CHECK(f.rebuild().empty());

        f.switchObstacle(ghost, false);
        built = f.rebuild();
        REQUIRE(built.size() == 1);
        CHECK(built[tile].triangles == 12);
    }

    TEST_CASE("VK-1968: switching a link, volume or obstacle off and on, or its parent, builds its tile again")
    {
        NavmeshFixture f;
        auto& registry = scene::EntityRegistry::getRegistry();
        const glm::vec3 apart(96.0f, 0.0f, 0.0f);
        const Tile here = tileAt(kSite);
        f.makeFloor(kSite);
        f.makeFloor(kSite + apart);
        const entt::entity group = f.make(kSite);
        registry.emplace<components::NameComponent>(group);
        const entt::entity part = f.makeSources(glm::vec3(1.0f, 0.0f, 1.0f), group);
        registry.emplace<components::NameComponent>(part);
        const entt::entity post = f.makePost(glm::vec3(3.0f, 0.0f, 3.0f));
        registry.emplace<components::ParentComponent>(post).parent = group;
        f.bakeScene();
        REQUIRE(f.rebuild().empty());
        const int agent = f.obstacleOf(post).phantomAgentIndex;
        REQUIRE(agent >= 0);

        entt::entity switched = group;
        SUBCASE("the parent") { switched = group; }
        SUBCASE("the entity") { switched = part; }
        const auto setActive = [&](bool active) { registry.get<components::NameComponent>(switched).isActive = active; };

        setActive(false);
        auto built = f.rebuild();
        REQUIRE(built.size() == 1);
        CHECK(built[here].links.empty());
        CHECK(built[here].volumes.empty());
        CHECK(built[here].triangles == 12);
        CHECK(f.timesRemoved(agent) == (switched == group ? 1 : 0));

        registry.get<components::TransformComponent>(part).position += apart;
        CHECK(f.rebuild().empty());

        setActive(true);
        built = f.rebuild();
        REQUIRE(built.size() == 1);
        const Tile there = tileAt(kSite + apart);
        REQUIRE(built.contains(there));
        CHECK(built[there].links.size() == 1);
        CHECK(built[there].volumes.size() == 1);
        CHECK(built[there].triangles == 24);
        CHECK(f.provider.agentPositions.contains(f.obstacleOf(post).phantomAgentIndex));
        CHECK(f.provider.agentPositions.size() == 1);
        CHECK(f.rebuild().empty());
    }

    TEST_CASE("VK-1969: what moves during the first bake is built again after it")
    {
        NavmeshFixture f;
        f.provider.buildsTiles = true;
        const glm::vec3 apart(96.0f, 0.0f, 0.0f);
        f.makeFloor(kSite);
        f.makeFloor(kSite + apart);
        const entt::entity part = f.makeSources(kSite);
        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);
        scene::EntityRegistry::getRegistry().get<components::TransformComponent>(part).position += apart;
        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        CHECK((f.rebuiltTiles() == Tiles{tileAt(kSite), tileAt(kSite + apart)}));
    }

    TEST_CASE("VK-1969: an open prefab window changes no tile")
    {
        NavmeshFixture f;
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = events::EventDispatcher::instance();
        f.makeFloor(kSite);
        f.bakeScene();

        const entt::entity window = f.make(kSite);
        registry.emplace<components::PreviewSandboxTagComponent>(window);
        const entt::entity part = f.makeSources(glm::vec3(1.0f, 0.0f, 1.0f), window);
        events::scene::PrefabInstantiatedNotification opened;
        opened.rootEntity = NavmeshFixture::handle(window);
        dispatcher.publish(opened);
        CHECK(f.rebuild().empty());

        registry.get<components::OffMeshLinkComponent>(part).radius = 2.0f;
        registry.get<components::TransformComponent>(part).position.x += 3.0f;
        CHECK(f.rebuild().empty());

        events::scene::EntityDeletedNotification closed;
        closed.entity = NavmeshFixture::handle(part);
        dispatcher.publish(closed);
        registry.destroy(part);
        CHECK(f.rebuild().empty());
    }

    TEST_CASE("stoppingDistance stops the crowd agent short of its destination")
    {
        NavmeshFixture f;
        f.provider.mesh = true; // destinations resolve onto the navmesh
        const glm::vec3 target = kSite + glm::vec3(10.0f, 0.0f, 0.0f);

        SUBCASE("shorter than arrivalDistance: arrive first, stop once within reach")
        {
            const entt::entity agent = f.makeAgent(kSite);
            f.agentOf(agent).stoppingDistance = 0.5f; // arrivalDistance stays 1.0

            f.setDestination(agent, target);
            const int index = f.agentOf(agent).crowdAgentIndex;
            REQUIRE(index >= 0);
            REQUIRE_FALSE(f.provider.targets.empty());
            CHECK(f.provider.targets.back().first == index);

            f.provider.agentPositions[index] = target - glm::vec3(2.0f, 0.0f, 0.0f);
            f.service.update(true, 0.016f);
            CHECK(f.arrivals == 0);
            CHECK(f.provider.stoppedAgents.empty());

            f.provider.agentPositions[index] = target - glm::vec3(0.8f, 0.0f, 0.0f);
            f.service.update(true, 0.016f);
            CHECK(f.arrivals == 1);
            CHECK(f.provider.stoppedAgents.empty()); // still closing in

            f.provider.agentPositions[index] = target - glm::vec3(0.4f, 0.0f, 0.0f);
            f.service.update(true, 0.016f);
            CHECK(f.arrivals == 1);
            REQUIRE(f.provider.stoppedAgents.size() == 1);
            CHECK(f.provider.stoppedAgents[0] == index);
        }

        SUBCASE("longer than arrivalDistance: arrive and stop together")
        {
            const entt::entity agent = f.makeAgent(kSite);
            f.agentOf(agent).stoppingDistance = 1.5f;

            f.setDestination(agent, target);
            const int index = f.agentOf(agent).crowdAgentIndex;
            REQUIRE(index >= 0);

            f.provider.agentPositions[index] = target - glm::vec3(1.2f, 0.0f, 0.0f);
            f.service.update(true, 0.016f);
            CHECK(f.arrivals == 1);
            REQUIRE(f.provider.stoppedAgents.size() == 1);
            CHECK(f.provider.stoppedAgents[0] == index);
        }

        SUBCASE("zero walks right to the point, as before")
        {
            const entt::entity agent = f.makeAgent(kSite);
            f.agentOf(agent).stoppingDistance = 0.0f;

            f.setDestination(agent, target);
            const int index = f.agentOf(agent).crowdAgentIndex;
            REQUIRE(index >= 0);

            f.provider.agentPositions[index] = target;
            f.service.update(true, 0.016f);
            CHECK(f.arrivals == 1);
            CHECK(f.provider.stoppedAgents.empty());
        }
    }

    TEST_CASE("removing a NavmeshAgent component takes it out of the crowd first")
    {
        NavmeshFixture f;
        const entt::entity unit = f.make(kSite);
        auto& d = events::EventDispatcher::instance();

        events::scene::AddNavmeshAgentComponentCommand add;
        add.entity = NavmeshFixture::handle(unit);
        REQUIRE(d.execute(add));
        f.registerAgent(unit);
        const int index = f.agentOf(unit).crowdAgentIndex;
        REQUIRE(index >= 0);

        events::scene::RemoveNavmeshAgentComponentCommand remove;
        remove.entity = NavmeshFixture::handle(unit);
        REQUIRE(d.execute(remove));
        REQUIRE(f.provider.removedAgents.size() == 1);
        CHECK(f.provider.removedAgents[0] == index);
        CHECK_FALSE(scene::EntityRegistry::getRegistry().all_of<components::NavmeshAgentComponent>(unit));
    }

    TEST_CASE("VK-1950: a unit that is deleted or streamed out leaves the crowd")
    {
        NavmeshFixture f;
        const entt::entity unit = f.makeAgent(kSite);
        f.registerAgent(unit);
        const int index = f.agentOf(unit).crowdAgentIndex;
        REQUIRE(index >= 0);

        events::scene::EntityDeletedNotification gone;
        gone.entity = NavmeshFixture::handle(unit);
        SUBCASE("deleted") {}
        SUBCASE("streamed out") { gone.streamedOut = true; }
        events::EventDispatcher::instance().publish(gone);
        CHECK(f.timesRemoved(index) == 1);
    }

    TEST_CASE("a unit that arrives may be destroyed in the callback, with its squad or with another unit")
    {
        const glm::vec3 target = kSite + glm::vec3(10.0f, 0.0f, 0.0f);
        const glm::vec3 halfway = kSite + glm::vec3(5.0f, 0.0f, 0.0f);

        for (const std::string doomed : {"nobody", "itself", "the squad", "the one that arrived before"})
        {
            for (size_t at = 0; at < 3; ++at)
            {
                INFO("destroyed: ", doomed, " in callback ", at);
                NavmeshFixture f;
                f.provider.mesh = true;
                auto& registry = scene::EntityRegistry::getRegistry();
                auto& dispatcher = events::EventDispatcher::instance();

                const entt::entity squad = f.make(kSite);
                std::vector<entt::entity> units;
                for (int i = 0; i < 3; ++i)
                {
                    units.push_back(f.makeAgent(kSite));
                    registry.emplace<components::ParentComponent>(units.back()).parent = squad;
                }
                const entt::entity walking = f.makeAgent(kSite);
                for (const entt::entity unit : units)
                {
                    f.setDestination(unit, target);
                    f.provider.agentPositions[f.agentOf(unit).crowdAgentIndex] = target;
                }
                f.setDestination(walking, target);
                f.provider.agentPositions[f.agentOf(walking).crowdAgentIndex] = halfway;

                const auto destroy = [&](entt::entity entity)
                {
                    if (!registry.valid(entity))
                        return;
                    events::scene::EntityDeletedNotification gone;
                    gone.entity = NavmeshFixture::handle(entity);
                    dispatcher.publish(gone);
                    registry.destroy(entity);
                };

                std::vector<entt::entity> arrived;
                const events::ScopedSubscription listener(
                    dispatcher.subscribe<events::navmesh::AgentReachedDestinationNotification>(
                        [&](const events::navmesh::AgentReachedDestinationNotification& n)
                        {
                            arrived.push_back(services::internal::fromHandle(n.entity));
                            if (arrived.size() != at + 1)
                                return;
                            if (doomed == "itself")
                                destroy(arrived.back());
                            else if (doomed == "the one that arrived before")
                                destroy(arrived.front());
                            else if (doomed == "the squad")
                            {
                                for (const entt::entity unit : units)
                                    destroy(unit);
                                destroy(squad);
                            }
                            // Reinforcements, so many that they take the memory of the ones that are gone.
                            for (int i = 0; i < 200; ++i)
                                f.setDestination(f.makeAgent(kSite), target);
                        }));

                f.service.update(true, 0.016f);

                // Each arrives once, except those that were gone before their turn; the one that walks goes on.
                std::vector<entt::entity> heard = arrived;
                std::ranges::sort(heard);
                CHECK(std::ranges::adjacent_find(heard) == heard.end());
                CHECK(arrived.size() == (doomed == "the squad" ? at + 1 : 3));
                CHECK(std::ranges::all_of(units, [&](entt::entity unit)
                    { return !registry.valid(unit) || std::ranges::binary_search(heard, unit); }));
                CHECK(registry.get<components::TransformComponent>(walking).position == halfway);

                size_t left = 0;
                for (const entt::entity unit : units)
                {
                    if (!registry.valid(unit))
                        continue;
                    ++left;
                    CHECK(registry.get<components::TransformComponent>(unit).position == target);
                }
                CHECK(left == (doomed == "nobody" ? 3 : doomed == "the squad" ? 0 : 2));
                CHECK(f.provider.removedAgents.size() == 3 - left);

                const size_t before = arrived.size();
                f.service.update(true, 0.016f);
                CHECK(arrived.size() == before);
            }
        }
    }

    TEST_CASE("a group that is sent on in the callback of its arrival arrives again")
    {
        NavmeshFixture f;
        f.provider.mesh = true;
        auto& dispatcher = events::EventDispatcher::instance();

        events::navmesh::SetGroupDestinationCommand move;
        move.spacing = 0.1f; // all slots are within reach of the destination
        move.destination = kSite + glm::vec3(10.0f, 0.0f, 0.0f);
        const auto sendTo = [&](const glm::vec3& destination)
        {
            move.destination = destination;
            return dispatcher.execute(move);
        };
        const auto putAt = [&](const glm::vec3& position)
        {
            for (const services::EntityHandle unit : move.entities)
            {
                const int index = f.agentOf(services::internal::fromHandle(unit)).crowdAgentIndex;
                f.provider.agentPositions[index] = position;
            }
        };
        for (int i = 0; i < 2; ++i)
            move.entities.push_back(NavmeshFixture::handle(f.makeAgent(kSite)));

        const glm::vec3 first = kSite + glm::vec3(10.0f, 0.0f, 0.0f);
        const glm::vec3 second = kSite + glm::vec3(0.0f, 0.0f, 10.0f);
        std::vector<uint64_t> reached;
        uint64_t secondMove = 0;
        const events::ScopedSubscription listener(
            dispatcher.subscribe<events::navmesh::GroupReachedDestinationNotification>(
                [&](const events::navmesh::GroupReachedDestinationNotification& n)
                {
                    CHECK(n.entities.size() == 2);
                    reached.push_back(n.groupId);
                    if (reached.size() == 1)
                        secondMove = sendTo(second);
                }));

        const uint64_t firstMove = sendTo(first);
        REQUIRE(firstMove != 0);
        putAt(first);
        f.service.update(true, 0.016f);
        REQUIRE(reached == std::vector<uint64_t>{firstMove});
        REQUIRE(secondMove != 0);
        CHECK(f.arrivals == 2);

        f.service.update(true, 0.016f);
        CHECK(reached.size() == 1); // on its way

        // The units of the second move arrive one by one as well, not only as a group.
        putAt(second);
        f.service.update(true, 0.016f);
        CHECK(reached == std::vector<uint64_t>{firstMove, secondMove});
        CHECK(f.arrivals == 4);
    }

    TEST_CASE("a group arrives without the units that the callback of another group destroyed or sent on")
    {
        const glm::vec3 first = kSite + glm::vec3(10.0f, 0.0f, 0.0f);
        const glm::vec3 second = kSite + glm::vec3(0.0f, 0.0f, 10.0f);

        for (const std::string what : {"sent on", "destroyed"})
        {
            for (size_t gone = 0; gone <= 3; ++gone)
            {
                INFO(what, ": ", gone, " of 3");
                NavmeshFixture f;
                f.provider.mesh = true;
                auto& registry = scene::EntityRegistry::getRegistry();
                auto& dispatcher = events::EventDispatcher::instance();

                std::vector<services::EntityHandle> groups[2];
                for (auto& units : groups)
                {
                    events::navmesh::SetGroupDestinationCommand move;
                    move.spacing = 0.1f; // all slots are within reach of the destination
                    move.destination = first;
                    for (int i = 0; i < 3; ++i)
                        move.entities.push_back(NavmeshFixture::handle(f.makeAgent(kSite)));
                    REQUIRE(dispatcher.execute(move) != 0);
                    for (const services::EntityHandle unit : move.entities)
                        f.provider.agentPositions[f.agentOf(services::internal::fromHandle(unit)).crowdAgentIndex] = first;
                    units = move.entities;
                }

                // Which group is told first is up to a hash map.
                std::vector<std::vector<services::EntityHandle>> told;
                const events::ScopedSubscription listener(
                    dispatcher.subscribe<events::navmesh::GroupReachedDestinationNotification>(
                        [&](const events::navmesh::GroupReachedDestinationNotification& n)
                        {
                            told.push_back(n.entities);
                            if (told.size() > 1)
                                return;
                            const auto& other = n.entities == groups[0] ? groups[1] : groups[0];
                            for (size_t i = 0; i < gone; ++i)
                            {
                                const entt::entity unit = services::internal::fromHandle(other[i]);
                                if (what == "sent on")
                                {
                                    f.setDestination(unit, second);
                                    continue;
                                }
                                events::scene::EntityDeletedNotification deleted;
                                deleted.entity = other[i];
                                dispatcher.publish(deleted);
                                registry.destroy(unit);
                            }
                        }));
                f.service.update(true, 0.016f);

                REQUIRE(told.size() == (gone < 3 ? 2 : 1));
                CHECK(told[0].size() == 3);
                if (told.size() < 2)
                    continue;
                const auto& other = told[0] == groups[0] ? groups[1] : groups[0];
                CHECK(told[1] == std::vector<services::EntityHandle>(other.begin() + gone, other.end()));
            }
        }
    }

    TEST_CASE("an agent that the callback of another one sends on does not hear of its old destination")
    {
        const glm::vec3 first = kSite + glm::vec3(10.0f, 0.0f, 0.0f);
        const glm::vec3 second = kSite + glm::vec3(0.0f, 0.0f, 10.0f);

        for (const bool asGroups : {false, true})
        {
            INFO("as groups: ", asGroups);
            NavmeshFixture f;
            f.provider.mesh = true;
            auto& dispatcher = events::EventDispatcher::instance();

            const entt::entity units[2] = {f.makeAgent(kSite), f.makeAgent(kSite)};
            const auto send = [&](entt::entity unit, const glm::vec3& destination)
            {
                if (!asGroups)
                {
                    f.setDestination(unit, destination);
                    return;
                }
                events::navmesh::SetGroupDestinationCommand move;
                move.entities = {NavmeshFixture::handle(unit)};
                move.destination = destination;
                REQUIRE(dispatcher.execute(move) != 0);
            };
            const auto putAt = [&](entt::entity unit, const glm::vec3& position)
            { f.provider.agentPositions[f.agentOf(unit).crowdAgentIndex] = position; };

            // Who hears it first sends the other one on, as a squad leader does.
            std::vector<entt::entity> reached;
            entt::entity sentOn = entt::null;
            const auto onReached = [&](services::EntityHandle entity)
            {
                reached.push_back(services::internal::fromHandle(entity));
                if (reached.size() > 1)
                    return;
                sentOn = reached.front() == units[0] ? units[1] : units[0];
                send(sentOn, second);
            };
            events::ScopedSubscription listener;
            if (asGroups)
                listener = events::ScopedSubscription(
                    dispatcher.subscribe<events::navmesh::GroupReachedDestinationNotification>(
                        [&](const events::navmesh::GroupReachedDestinationNotification& n)
                        {
                            REQUIRE(n.entities.size() == 1);
                            onReached(n.entities.front());
                        }));
            else
                listener = events::ScopedSubscription(
                    dispatcher.subscribe<events::navmesh::AgentReachedDestinationNotification>(
                        [&](const events::navmesh::AgentReachedDestinationNotification& n) { onReached(n.entity); }));

            for (const entt::entity unit : units)
            {
                send(unit, first);
                putAt(unit, first);
            }
            f.service.update(true, 0.016f);
            REQUIRE(reached.size() == 1);

            f.service.update(true, 0.016f);
            CHECK(reached.size() == 1); // on its way

            putAt(sentOn, second);
            f.service.update(true, 0.016f);
            REQUIRE(reached.size() == 2);
            CHECK(reached.back() == sentOn);
        }
    }

    TEST_CASE("VK-1969: Stop takes the agents out of the crowd, also when the navmesh was never saved")
    {
        NavmeshFixture f;
        stubSceneLoadCommands();
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        ClosedScene closedScene{*sceneGraph};
        services::ScenePersistenceService persistence(sceneGraph, nullptr);
        auto& registry = scene::EntityRegistry::getRegistry();
        const auto units = registry.view<components::NavmeshAgentComponent>();
        const std::vector<entt::entity> others(units.begin(), units.end()); // left by test cases before this one

        scene::Entity unit("Unit");
        sceneGraph->addChild(sceneGraph->GetRoot(), unit);
        const entt::entity unitId = unit.getHandle();
        registry.get<components::TransformComponent>(unitId).position = kSite;
        registry.emplace_or_replace<components::NavmeshAgentComponent>(unitId);
        f.provider.mesh = true; // baked, and the scene names no file
        REQUIRE(persistence.captureSnapshot());

        const glm::vec3 target = kSite + glm::vec3(6.0f, 0.0f, 2.0f);
        f.service.update(true, 0.016f);
        f.setDestination(unitId, target);
        const int index = f.agentOf(unitId).crowdAgentIndex;
        REQUIRE(index >= 0);
        f.service.update(true, 0.016f);
        f.provider.agentPositions[index] = target; // one more frame of Play, and it arrives

        const auto restoreScene = [&]
        {
            REQUIRE(persistence.restoreSnapshot());
            persistence.update();
        };
        SUBCASE("the scene is back first") { restoreScene(); }
        SUBCASE("the scene comes back a frame later")
        {
            f.service.update(false, 0.0f);
            restoreScene();
        }
        SUBCASE("the scene has released them already, as with a navmesh of its own")
        {
            restoreScene();
            events::EventDispatcher::instance().execute(events::navmesh::ClearNavmeshCommand{});
        }
        f.service.update(false, 0.0f);
        CHECK(f.provider.agentPositions.empty());
        CHECK(f.provider.removedAgents == std::vector<int>{index});

        f.provider.mesh = true;
        for (int frame = 0; frame < 3; ++frame)
            f.service.update(true, 0.016f);
        CHECK(f.arrivals == 0);
        std::vector<entt::entity> restored(units.begin(), units.end());
        std::erase_if(restored, [&others](entt::entity agent) { return std::ranges::find(others, agent) != others.end(); });
        REQUIRE(restored.size() == 1);
        f.setDestination(restored.front(), target);
        CHECK(f.provider.agentPositions.size() == 1); // nobody of the last Play stands in its way
    }

    TEST_CASE("VK-1969: a scene bake that runs across Stop keeps the agents out of the crowd until it ends")
    {
        JobSystemScope jobSystem;
        NavmeshFixture f;
        ReleasedBake released{f.provider.holdBake};
        f.provider.mesh = true;
        f.makeFloor(kSite);
        const entt::entity unit = f.makeAgent(kSite);
        const glm::vec3 target = kSite + glm::vec3(6.0f, 0.0f, 2.0f);
        f.provider.holdBake = true;
        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);

        for (int play = 0; play < 2; ++play)
        {
            f.service.update(true, 0.016f);
            f.setDestination(unit, target); // waits for the new crowd
            CHECK(f.provider.nextAgent == 0);
            f.service.update(false, 0.0f);
        }

        f.provider.holdBake = false;
        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        CHECK(f.provider.nextAgent == 0); // the moves of Play ended with it
    }

    TEST_CASE("a clear releases every crowd agent and resets its crowd state")
    {
        NavmeshFixture f;
        const entt::entity agent = f.makeAgent(kSite);
        f.registerAgent(agent);
        const int index = f.agentOf(agent).crowdAgentIndex;
        REQUIRE(index >= 0);

        events::EventDispatcher::instance().execute(events::navmesh::ClearNavmeshCommand{});

        REQUIRE(f.provider.removedAgents.size() == 1);
        CHECK(f.provider.removedAgents[0] == index);
        CHECK(f.provider.clearCalls == 1);
        CHECK_FALSE(f.agentOf(agent).isActive);
        CHECK(f.agentOf(agent).crowdAgentIndex == -1);
        CHECK_FALSE(f.agentData(agent)->inCrowd);
        CHECK_FALSE(f.status().unsavedChanges);
    }

    TEST_CASE("a bake releases the crowd agents and issues moves set meanwhile once it is harvested")
    {
        NavmeshFixture f;
        f.makeGround();
        const entt::entity agent = f.makeAgent(kSite);
        f.registerAgent(agent);
        const int before = f.agentOf(agent).crowdAgentIndex;
        REQUIRE(before >= 0);

        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);
        REQUIRE(f.provider.removedAgents.size() == 1);
        CHECK(f.provider.removedAgents[0] == before);
        CHECK(f.agentOf(agent).crowdAgentIndex == -1);

        // The crowd is being rebuilt: the move waits instead of joining the old crowd.
        const glm::vec3 target = kSite + glm::vec3(4.0f, 0.0f, 4.0f);
        const size_t targetsBefore = f.provider.targets.size();
        const int agentsBefore = f.provider.nextAgent;
        f.setDestination(agent, target);
        CHECK(f.provider.targets.size() == targetsBefore);
        CHECK(f.provider.nextAgent == agentsBefore);

        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        REQUIRE(f.provider.targets.size() == targetsBefore + 1);
        CHECK(vecApprox(f.provider.targets.back().second, target));
        CHECK(f.agentOf(agent).isActive);
        CHECK(f.agentOf(agent).crowdAgentIndex == f.provider.targets.back().first);
    }

    TEST_CASE("a bake sends the moves that were in progress again once it is harvested")
    {
        NavmeshFixture f;
        f.makeGround();
        f.provider.mesh = true; // an earlier navmesh: the destination resolves onto it
        const entt::entity agent = f.makeAgent(kSite);
        const glm::vec3 target = kSite + glm::vec3(6.0f, 0.0f, 2.0f);
        f.setDestination(agent, target); // joins the crowd and starts walking
        REQUIRE(f.agentOf(agent).crowdAgentIndex >= 0);
        const size_t targetsBefore = f.provider.targets.size();

        const auto ticket = f.requestBake();
        REQUIRE(ticket.accepted);
        CHECK(f.agentOf(agent).crowdAgentIndex == -1);

        REQUIRE(f.pumpUntilFinished(ticket.ticket).state == NavmeshBakeState::Succeeded);
        REQUIRE(f.provider.targets.size() == targetsBefore + 1);
        CHECK(vecApprox(f.provider.targets.back().second, target));
        CHECK(f.agentOf(agent).isActive);
    }

    TEST_CASE("NavRoute components are added and removed through the scene events")
    {
        NavmeshFixture f;
        const entt::entity route = f.make(kSite);
        auto& d = events::EventDispatcher::instance();

        events::scene::AddNavRouteComponentCommand add;
        add.entity = NavmeshFixture::handle(route);
        CHECK(d.execute(add));
        CHECK(scene::EntityRegistry::getRegistry().all_of<components::NavRouteComponent>(route));
        CHECK_FALSE(d.execute(add)); // already a route

        events::scene::RemoveNavRouteComponentCommand remove;
        remove.entity = NavmeshFixture::handle(route);
        CHECK(d.execute(remove));
        CHECK_FALSE(scene::EntityRegistry::getRegistry().all_of<components::NavRouteComponent>(route));
        CHECK_FALSE(d.execute(remove));

        add.entity = services::EntityHandle::invalid();
        CHECK_FALSE(d.execute(add));
    }

    TEST_CASE("a new scene or a disk load clears the navmesh; a Play->Stop snapshot restore keeps it")
    {
        NavmeshFixture f;
        stubSceneLoadCommands();
        auto sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::ScenePersistenceService persistence(sceneGraph, nullptr);
        f.provider.mesh = true;

        REQUIRE(persistence.captureSnapshot());
        REQUIRE(persistence.restoreSnapshot());
        persistence.update();
        CHECK(f.provider.clearCalls == 0);
        CHECK(f.provider.hasNavmesh());

        const fs::path directory = fs::temp_directory_path() / "vf_navmesh_scene_change_tests";
        std::error_code ec;
        fs::remove_all(directory, ec);
        fs::create_directories(directory);
        const fs::path scenePath = directory / "NavmeshClear.vfScene";
        REQUIRE(persistence.saveScene(scenePath.string()));
        REQUIRE(persistence.loadScene(scenePath.string()));
        persistence.update();
        CHECK(f.provider.clearCalls == 1);
        CHECK_FALSE(f.provider.hasNavmesh());

        f.provider.mesh = true;
        REQUIRE(persistence.newScene());
        CHECK(f.provider.clearCalls == 2);
        CHECK_FALSE(f.provider.hasNavmesh());

        sceneGraph->clearScene();
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity sceneRoot = sceneGraph->GetRoot().getHandle();
        if (registry.valid(sceneRoot))
            registry.destroy(sceneRoot);
        fs::remove_all(directory, ec);
    }
}
