#include <doctest.h>
#include <adapters/navmesh/NavmeshSolids.hpp>
#include <impl/navigation/SceneGeometryCollector.hpp>
#include <events/EventDispatcher.hpp>
#include <events/render/RenderEvents.hpp>
#include <scene/EntityRegistry.hpp>
#include <components/Components.hpp>
#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include "test_hlod_mesh_helper.hpp" // after Components.hpp: it brings in windows.h
#include <cmath>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// ============================================================
// VK-1660: SceneGeometryCollector - navigation bake geometry is gathered in WORLD space (a parented
// obstacle used to bake at its local transform), and moving entities never contribute.
// ============================================================

namespace
{
    constexpr float kEps = 1e-3f;

    // Far from the origin, so geometry other suites leave in the global registry stays out of the bounds.
    const glm::vec3 kSite{6000.0f, 0.0f, 6000.0f};

    bool vecApprox(const glm::vec3& a, const glm::vec3& b, float eps = kEps)
    {
        return std::abs(a.x - b.x) <= eps && std::abs(a.y - b.y) <= eps && std::abs(a.z - b.z) <= eps;
    }

    // Entities in the global registry, destroyed when the scope ends.
    struct ScopedEntities
    {
        std::vector<entt::entity> entities;

        ScopedEntities() { scene::EntityRegistry::init(); }

        ~ScopedEntities()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            for (auto entity : entities)
            {
                if (registry.valid(entity))
                    registry.destroy(entity);
            }
        }

        entt::entity make(const glm::vec3& position, const glm::vec3& rotation = glm::vec3(0.0f))
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            const entt::entity entity = registry.create();
            auto& transform = registry.emplace<components::TransformComponent>(entity);
            transform.position = position;
            transform.rotation = rotation;
            entities.push_back(entity);
            return entity;
        }
    };

    void setParent(entt::entity child, entt::entity parent)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        registry.emplace_or_replace<components::ParentComponent>(child, components::ParentComponent{parent});
        registry.get_or_emplace<components::ChildrenComponent>(parent).children.push_back(child);
    }

    void addBoxCollider(entt::entity entity, const glm::vec3& size, bool trigger = false)
    {
        auto& collider = scene::EntityRegistry::getRegistry().emplace<components::ColliderComponent>(entity);
        collider.shape = components::ColliderShape::Box;
        collider.size = size;
        collider.isTrigger = trigger;
    }

    services::SceneGeometrySources only(bool colliders, bool obstacles)
    {
        services::SceneGeometrySources sources;
        sources.terrain = false;
        sources.staticMeshes = false;
        sources.foliage = false;
        sources.colliders = colliders;
        sources.obstacles = obstacles;
        return sources;
    }

    navigation::NavmeshTileBounds boundsAround(const glm::vec3& center, float halfSize)
    {
        navigation::NavmeshTileBounds bounds;
        bounds.min = center - glm::vec3(halfSize);
        bounds.max = center + glm::vec3(halfSize);
        return bounds;
    }

    glm::vec3 centroid(const navigation::NavmeshInputGeometry& geometry)
    {
        glm::vec3 sum(0.0f);
        const int count = geometry.getVertexCount();
        for (int i = 0; i < count; ++i)
        {
            sum += glm::vec3(geometry.vertices[i * 3], geometry.vertices[i * 3 + 1], geometry.vertices[i * 3 + 2]);
        }
        return count > 0 ? sum / static_cast<float>(count) : sum;
    }

    // What Recast finds to stand on for an agent 2 m tall, with the steps of NavmeshAdapter up to the erosion.
    class WalkableGround
    {
    public:
        explicit WalkableGround(const navigation::NavmeshInputGeometry& geometry)
        {
            constexpr float cellSize = 0.25f; // also the height, so that the shapes below end exactly on a cell
            constexpr int agentHeight = 8;
            constexpr int climb = 1;
            rcContext context(false);
            const float* vertices = geometry.vertices.data();
            const int* triangles = geometry.triangles.data();
            const int vertexCount = geometry.getVertexCount();
            const int triangleCount = geometry.getTriangleCount();

            int sizeX = 0;
            int sizeZ = 0;
            rcCalcGridSize(&geometry.boundsMin.x, &geometry.boundsMax.x, cellSize, &sizeX, &sizeZ);
            const std::unique_ptr<rcHeightfield, void (*)(rcHeightfield*)> solid(rcAllocHeightfield(), rcFreeHeightField);
            REQUIRE(rcCreateHeightfield(&context, *solid, sizeX, sizeZ, &geometry.boundsMin.x, &geometry.boundsMax.x,
                                        cellSize, cellSize));
            std::vector<unsigned char> areas(triangleCount, RC_NULL_AREA);
            rcMarkWalkableTriangles(&context, 45.0f, vertices, vertexCount, triangles, triangleCount, areas.data());
            REQUIRE(rcRasterizeTriangles(&context, vertices, vertexCount, triangles, areas.data(), triangleCount, *solid, climb));
            rcFilterLowHangingWalkableObstacles(&context, climb, *solid);
            rcFilterLedgeSpans(&context, agentHeight, climb, *solid);
            rcFilterWalkableLowHeightSpans(&context, agentHeight, *solid);
            REQUIRE(rcBuildCompactHeightfield(&context, agentHeight, climb, *solid, *field));
            core::blockGroundInSolids(*field, geometry.solids);
        }

        bool canStandAt(const glm::vec3& point) const
        {
            const int x = static_cast<int>((point.x - field->bmin[0]) / field->cs);
            const int z = static_cast<int>((point.z - field->bmin[2]) / field->cs);
            REQUIRE((x >= 0 && x < field->width && z >= 0 && z < field->height));
            const rcCompactCell& cell = field->cells[x + z * field->width];
            for (unsigned int i = cell.index; i < cell.index + cell.count; ++i)
            {
                const float ground = field->bmin[1] + static_cast<float>(field->spans[i].y) * field->ch;
                if (field->areas[i] != RC_NULL_AREA && std::abs(ground - point.y) <= 0.3f)
                    return true;
            }
            return false;
        }

    private:
        std::unique_ptr<rcCompactHeightfield, void (*)(rcCompactHeightfield*)> field{rcAllocCompactHeightfield(),
                                                                                     rcFreeCompactHeightfield};
    };
}

TEST_SUITE("SceneGeometryCollector")
{
    TEST_CASE("a parented box collider is collected at its world position")
    {
        ScopedEntities scope;
        const entt::entity group = scope.make(kSite, glm::vec3(0.0f, 90.0f, 0.0f));
        const entt::entity wall = scope.make(glm::vec3(10.0f, 0.0f, 0.0f));
        setParent(wall, group);
        addBoxCollider(wall, glm::vec3(2.0f));

        navigation::NavmeshInputGeometry geometry;
        services::SceneGeometryCollector(only(true, false)).collect(boundsAround(kSite, 100.0f), geometry);

        REQUIRE(geometry.getVertexCount() == 8);
        CHECK(geometry.getTriangleCount() == 12);
        // The parent's 90 degree yaw turns the child's local +X offset into world -Z.
        CHECK(vecApprox(centroid(geometry), kSite + glm::vec3(0.0f, 0.0f, -10.0f)));
    }

    TEST_CASE("an unparented collider is collected at its own transform")
    {
        ScopedEntities scope;
        const entt::entity block = scope.make(kSite + glm::vec3(20.0f, 1.0f, 0.0f));
        addBoxCollider(block, glm::vec3(1.0f));

        navigation::NavmeshInputGeometry geometry;
        services::SceneGeometryCollector(only(true, false)).collect(boundsAround(kSite, 100.0f), geometry);

        REQUIRE(geometry.getVertexCount() == 8);
        CHECK(vecApprox(centroid(geometry), kSite + glm::vec3(20.0f, 1.0f, 0.0f)));
    }

    TEST_CASE("bounds match entities by their world origin")
    {
        ScopedEntities scope;
        const services::SceneGeometryCollector collector(only(true, false));

        // Whatever other suites left near the origin.
        navigation::NavmeshInputGeometry baseline;
        collector.collect(boundsAround(glm::vec3(0.0f), 10.0f), baseline);

        const entt::entity group = scope.make(kSite);
        const entt::entity wall = scope.make(glm::vec3(0.0f));
        setParent(wall, group);
        addBoxCollider(wall, glm::vec3(2.0f));

        // The wall's local origin (0,0,0) is inside these bounds, its world origin is not.
        navigation::NavmeshInputGeometry atLocalOrigin;
        collector.collect(boundsAround(glm::vec3(0.0f), 10.0f), atLocalOrigin);
        CHECK(atLocalOrigin.getVertexCount() == baseline.getVertexCount());

        navigation::NavmeshInputGeometry atSite;
        collector.collect(boundsAround(kSite, 10.0f), atSite);
        CHECK(atSite.getVertexCount() == 8);
    }

    TEST_CASE("movers and triggers are never collected")
    {
        ScopedEntities scope;
        auto& registry = scene::EntityRegistry::getRegistry();

        const entt::entity agent = scope.make(kSite);
        addBoxCollider(agent, glm::vec3(1.0f));
        registry.emplace<components::NavmeshAgentComponent>(agent);

        const entt::entity flyer = scope.make(kSite);
        addBoxCollider(flyer, glm::vec3(1.0f));
        registry.emplace<components::VolumetricAgentComponent>(flyer);

        const entt::entity player = scope.make(kSite);
        addBoxCollider(player, glm::vec3(1.0f));
        registry.emplace<components::ControllerComponent>(player);

        const entt::entity crate = scope.make(kSite);
        addBoxCollider(crate, glm::vec3(1.0f));
        registry.emplace<components::RigidBodyComponent>(crate).type = components::RigidBodyType::Dynamic;

        const entt::entity trigger = scope.make(kSite);
        addBoxCollider(trigger, glm::vec3(1.0f), /*trigger=*/true);

        const entt::entity pillar = scope.make(kSite + glm::vec3(3.0f, 0.0f, 0.0f));
        addBoxCollider(pillar, glm::vec3(1.0f));
        registry.emplace<components::RigidBodyComponent>(pillar).type = components::RigidBodyType::Static;

        navigation::NavmeshInputGeometry geometry;
        services::SceneGeometryCollector(only(true, false)).collect(boundsAround(kSite, 100.0f), geometry);

        REQUIRE(geometry.getVertexCount() == 8); // the static pillar only
        CHECK(vecApprox(centroid(geometry), kSite + glm::vec3(3.0f, 0.0f, 0.0f)));
    }

    TEST_CASE("a parented carve obstacle is collected at its world position; avoidance-only is not")
    {
        ScopedEntities scope;
        auto& registry = scene::EntityRegistry::getRegistry();

        const entt::entity group = scope.make(kSite + glm::vec3(0.0f, 5.0f, 0.0f));
        const entt::entity barrier = scope.make(glm::vec3(0.0f, 0.0f, 3.0f));
        setParent(barrier, group);
        auto& carve = registry.emplace<components::NavmeshObstacleComponent>(barrier);
        carve.mode = components::NavmeshObstacleMode::Carve;
        carve.shape = components::NavmeshObstacleShape::Box;
        carve.size = glm::vec3(1.0f, 2.0f, 1.0f);

        const entt::entity post = scope.make(kSite);
        auto& avoid = registry.emplace<components::NavmeshObstacleComponent>(post);
        avoid.mode = components::NavmeshObstacleMode::AvoidanceOnly;

        navigation::NavmeshInputGeometry geometry;
        services::SceneGeometryCollector(only(false, true)).collect(boundsAround(kSite, 100.0f), geometry);

        REQUIRE(geometry.getVertexCount() == 8);
        CHECK(vecApprox(centroid(geometry), kSite + glm::vec3(0.0f, 5.0f, 3.0f)));
    }

    TEST_CASE("VK-1969: an obstacle is collected for every tile that it reaches")
    {
        ScopedEntities scope;
        auto& registry = scene::EntityRegistry::getRegistry();
        const services::SceneGeometryCollector collector(only(false, true));
        const auto reaches = [&collector](const glm::vec3& center)
        {
            navigation::NavmeshInputGeometry geometry;
            collector.collect(boundsAround(center, 1.0f), geometry);
            return !geometry.isEmpty();
        };

        const entt::entity tower = scope.make(kSite);
        auto& obstacle = registry.emplace<components::NavmeshObstacleComponent>(tower);
        obstacle.shape = components::NavmeshObstacleShape::Cylinder;
        obstacle.size = glm::vec3(6.0f, 2.0f, 1.0f); // x is the radius
        CHECK(reaches(kSite + glm::vec3(6.5f, 0.0f, 0.0f)));
        CHECK_FALSE(reaches(kSite + glm::vec3(7.5f, 0.0f, 0.0f)));

        auto& transform = registry.get<components::TransformComponent>(tower);
        transform.scale.x = 2.0f;
        CHECK(reaches(kSite + glm::vec3(12.5f, 0.0f, 0.0f)));
        CHECK_FALSE(reaches(kSite + glm::vec3(0.0f, 0.0f, 12.5f)));

        obstacle.shape = components::NavmeshObstacleShape::Box;
        obstacle.size = glm::vec3(1.0f);
        obstacle.offset = glm::vec3(10.0f, 0.0f, 0.0f);
        transform.scale.x = 1.0f;
        transform.rotation.y = 90.0f; // turns the offset to -Z
        CHECK(reaches(kSite + glm::vec3(0.0f, 0.0f, -10.0f)));
        CHECK_FALSE(reaches(kSite + glm::vec3(10.0f, 0.0f, 0.0f)));
    }

    TEST_CASE("VK-1969: a floor in one piece is collected for a tile far from its origin")
    {
        struct DispatcherScope
        {
            DispatcherScope() { events::EventDispatcher::instance().clear(); }
            ~DispatcherScope() { events::EventDispatcher::instance().clear(); }
        } dispatcher;
        ScopedEntities scope;
        auto& registry = scene::EntityRegistry::getRegistry();
        services::SceneGeometrySources sources = only(true, false);
        sources.staticMeshes = true;
        const auto vertexCountAt = [&sources](const glm::vec3& offset)
        {
            navigation::NavmeshInputGeometry geometry;
            services::SceneGeometryCollector(sources).collect(boundsAround(kSite + offset, 1.0f), geometry);
            return geometry.getVertexCount();
        };
        const glm::vec3 onFloor(140.0f, 0.0f, 90.0f);
        const glm::vec3 besideFloor(140.0f, 0.0f, 110.0f);

        SUBCASE("a box collider")
        {
            const entt::entity floor = scope.make(kSite + glm::vec3(100.0f, 0.0f, 0.0f));
            addBoxCollider(floor, glm::vec3(200.0f, 1.0f, 150.0f));
            registry.get<components::ColliderComponent>(floor).offset = glm::vec3(-100.0f, 0.0f, 0.0f);
            registry.get<components::TransformComponent>(floor).rotation.y = 90.0f; // the offset points to +Z now
            registry.get<components::TransformComponent>(floor).scale.x = 2.0f;
            // Its box: x from 25 to 175, z from 0 to 400
            CHECK(vertexCountAt({165.0f, 0.0f, 390.0f}) == 8);
            CHECK(vertexCountAt({165.0f, 0.0f, 410.0f}) == 0);
            CHECK(vertexCountAt({185.0f, 0.0f, 390.0f}) == 0);
        }
        SUBCASE("a mesh")
        {
            const std::string path = (std::filesystem::temp_directory_path() / "VertexForge_VK1969_floor.vfMesh").generic_string();
            hlod_test::writeBoxes(path, {1.0f});
            const hlod_test::Asset mesh(path, resource::AssetType::Mesh);
            const entt::entity floor = scope.make(kSite);
            registry.get<components::TransformComponent>(floor).scale = glm::vec3(150.0f, 1.0f, 100.0f);
            SUBCASE("drawn") { registry.emplace<components::MeshComponent>(floor).meshRef = mesh.ref; }
            SUBCASE("only to collide with")
            {
                auto& collider = registry.emplace<components::ColliderComponent>(floor);
                collider.shape = components::ColliderShape::TriangleMesh;
                collider.meshRef = mesh.ref;
            }

            CHECK(vertexCountAt(onFloor) == 0); // nobody knows its size
            CHECK(vertexCountAt(glm::vec3(0.0f)) == 8);
            int questions = 0;
            std::optional<services::MeshBoundingBox> box;
            events::EventDispatcher::instance().registerQueryHandler<events::render::GetMeshBoundingBoxQuery>(
                [&](const events::render::GetMeshBoundingBoxQuery& query)
                {
                    const bool isFloor = query.meshPath == mesh.ref.resolve(); // other suites leave entities behind
                    questions += isFloor ? 1 : 0;
                    return isFloor ? box : std::nullopt;
                });
            CHECK(vertexCountAt(onFloor) == 0);
            box = services::MeshBoundingBox{glm::vec3(-1.0f), glm::vec3(1.0f)};
            CHECK(vertexCountAt(onFloor) == 8);
            CHECK(vertexCountAt(besideFloor) == 0);
            CHECK(questions == 3);
            CHECK(vertexCountAt(glm::vec3(0.0f)) == 8);
            CHECK(questions == 3); // not for a mesh that is near
            std::filesystem::remove(path);
        }
    }

    TEST_CASE("the entities of an open prefab window are not collected")
    {
        ScopedEntities scope;
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity window = scope.make(kSite);
        registry.emplace<components::PreviewSandboxTagComponent>(window);

        const entt::entity wall = scope.make(glm::vec3(2.0f, 0.0f, 0.0f));
        addBoxCollider(wall, glm::vec3(1.0f));
        const entt::entity barrier = scope.make(glm::vec3(0.0f, 0.0f, 2.0f));
        registry.emplace<components::NavmeshObstacleComponent>(barrier).mode = components::NavmeshObstacleMode::Carve;
        const entt::entity ball = scope.make(glm::vec3(0.0f));
        registry.emplace<components::ColliderComponent>(ball).shape = components::ColliderShape::Sphere;
        for (const entt::entity part : {wall, barrier, ball})
            setParent(part, window);

        const entt::entity block = scope.make(kSite + glm::vec3(20.0f, 0.0f, 0.0f));
        addBoxCollider(block, glm::vec3(1.0f));

        const services::SceneGeometryCollector collector(only(true, true));
        navigation::NavmeshInputGeometry geometry;
        collector.collect(boundsAround(kSite, 100.0f), geometry);
        REQUIRE(geometry.getVertexCount() == 8); // the block of the scene only
        CHECK(vecApprox(centroid(geometry), kSite + glm::vec3(20.0f, 0.0f, 0.0f)));

        volumetric::VolumetricBakeInput input;
        collector.collectVolumetric(kSite - glm::vec3(100.0f), kSite + glm::vec3(100.0f), input);
        CHECK(input.vertices.size() == 24); // 8 corners of the block
        CHECK(input.spheres.empty());

        registry.remove<components::PreviewSandboxTagComponent>(window); // now an entity of the scene
        navigation::NavmeshInputGeometry all;
        collector.collect(boundsAround(kSite, 100.0f), all);
        CHECK(all.getVertexCount() == 24); // block, wall and barrier; a sphere only counts for a volumetric bake
    }

    TEST_CASE("VK-1955: the far view of an unloaded sector is not collected")
    {
        const std::string path = (std::filesystem::temp_directory_path() / "VertexForge_VK1955_collector.vfMesh").generic_string();
        hlod_test::writeBoxes(path, {1.0f});
        const hlod_test::Asset mesh(path, resource::AssetType::Mesh);

        ScopedEntities scope;
        auto& registry = scene::EntityRegistry::getRegistry();
        const entt::entity rock = scope.make(kSite);
        const entt::entity proxy = scope.make(kSite + glm::vec3(20.0f, 0.0f, 0.0f));
        for (const entt::entity entity : {rock, proxy})
            registry.emplace<components::MeshComponent>(entity).meshRef = mesh.ref;
        registry.emplace<components::HLODProxyComponent>(proxy);

        services::SceneGeometrySources meshes = only(false, false);
        meshes.staticMeshes = true;
        navigation::NavmeshInputGeometry geometry;
        services::SceneGeometryCollector(meshes).collect(boundsAround(kSite, 100.0f), geometry);
        std::filesystem::remove(path);
        REQUIRE(geometry.getVertexCount() == 8);
        CHECK(vecApprox(centroid(geometry), kSite));
    }

    TEST_CASE("colliders and obstacles that are switched off are not baked")
    {
        ScopedEntities scope;
        auto& registry = scene::EntityRegistry::getRegistry();
        const auto addObstacle = [&](const glm::vec3& position) -> entt::entity
        {
            const entt::entity barrier = scope.make(position);
            registry.emplace<components::NavmeshObstacleComponent>(barrier).mode = components::NavmeshObstacleMode::Carve;
            return barrier;
        };

        const entt::entity group = scope.make(kSite);
        registry.emplace<components::NameComponent>(group);
        const entt::entity wall = scope.make(glm::vec3(2.0f, 0.0f, 0.0f));
        addBoxCollider(wall, glm::vec3(1.0f));
        setParent(wall, group);
        setParent(addObstacle(glm::vec3(0.0f, 0.0f, 2.0f)), group);

        const entt::entity block = scope.make(kSite + glm::vec3(8.0f, 0.0f, 0.0f));
        addBoxCollider(block, glm::vec3(1.0f));
        registry.emplace<components::NameComponent>(block);
        const entt::entity barrier = addObstacle(kSite + glm::vec3(0.0f, 0.0f, 8.0f));

        const services::SceneGeometryCollector collector(only(true, true));
        const auto checkBoxes = [&](int colliders, int obstacles)
        {
            navigation::NavmeshInputGeometry geometry;
            collector.collect(boundsAround(kSite, 100.0f), geometry);
            CHECK(geometry.getVertexCount() == (colliders + obstacles) * 8);
            volumetric::VolumetricBakeInput input; // takes no obstacles
            collector.collectVolumetric(kSite - glm::vec3(100.0f), kSite + glm::vec3(100.0f), input);
            CHECK(input.vertices.size() == static_cast<size_t>(colliders) * 24);
        };
        checkBoxes(2, 2);

        registry.get<components::NameComponent>(group).isActive = false; // a parent takes its children with it
        checkBoxes(1, 1);
        registry.get<components::NameComponent>(block).isActive = false;
        checkBoxes(0, 1);
        registry.get<components::NavmeshObstacleComponent>(barrier).enabled = false;
        checkBoxes(0, 0);

        registry.get<components::NameComponent>(group).isActive = true;
        checkBoxes(1, 1);
    }

    TEST_CASE("agents walk on a box collider, not on a carve obstacle, and stand in neither")
    {
        ScopedEntities scope;
        auto& registry = scene::EntityRegistry::getRegistry();
        addBoxCollider(scope.make(kSite), glm::vec3(30.0f, 1.0f, 30.0f)); // a floor with its top at 0.5
        const entt::entity block = scope.make(kSite + glm::vec3(0.0f, 2.5f, 0.0f)); // on the floor, 4 high
        auto& transform = registry.get<components::TransformComponent>(block);
        const auto addObstacle = [&](components::NavmeshObstacleShape shape, const glm::vec3& size)
        {
            auto& obstacle = registry.emplace<components::NavmeshObstacleComponent>(block);
            obstacle.shape = shape;
            obstacle.size = size;
        };
        const auto collect = []
        {
            navigation::NavmeshInputGeometry geometry;
            services::SceneGeometryCollector(only(true, true)).collect(boundsAround(kSite, 100.0f), geometry);
            return geometry;
        };
        const auto checkInsideAndBeside = [](const WalkableGround& ground, const glm::vec3& inside, const glm::vec3& beside)
        {
            CHECK_FALSE(ground.canStandAt(kSite + glm::vec3(0.0f, 0.5f, 0.0f)));
            CHECK_FALSE(ground.canStandAt(kSite + inside));
            CHECK(ground.canStandAt(kSite + beside));
            CHECK(ground.canStandAt(kSite + glm::vec3(10.0f, 0.5f, 0.0f)));
        };
        const glm::vec3 top = kSite + glm::vec3(0.0f, 4.5f, 0.0f);
        const auto forEachPlacement = [&](const auto& check)
        {
            check(WalkableGround(collect()));
            transform.rotation.x = 180.0f;
            check(WalkableGround(collect()));
            transform.rotation.x = 0.0f;
            transform.scale.x = -1.0f; // mirrored
            check(WalkableGround(collect()));
        };

        SUBCASE("a box collider")
        {
            addBoxCollider(block, glm::vec3(8.0f, 4.0f, 8.0f));
            forEachPlacement([&](const WalkableGround& ground)
            {
                CHECK(ground.canStandAt(top));
                checkInsideAndBeside(ground, {3.0f, 0.5f, 3.0f}, {5.0f, 0.5f, 0.0f});
            });
        }
        SUBCASE("a box obstacle")
        {
            addObstacle(components::NavmeshObstacleShape::Box, glm::vec3(8.0f, 4.0f, 8.0f));
            forEachPlacement([&](const WalkableGround& ground)
            {
                CHECK_FALSE(ground.canStandAt(top));
                checkInsideAndBeside(ground, {3.0f, 0.5f, 3.0f}, {5.0f, 0.5f, 0.0f});
            });
        }
        SUBCASE("a cylinder obstacle")
        {
            addObstacle(components::NavmeshObstacleShape::Cylinder, glm::vec3(4.0f, 4.0f, 1.0f)); // x is the radius
            forEachPlacement([&](const WalkableGround& ground)
            {
                CHECK_FALSE(ground.canStandAt(top));
                checkInsideAndBeside(ground, {2.5f, 0.5f, 2.5f}, {3.5f, 0.5f, 3.5f});
            });
        }
        SUBCASE("an obstacle at 45 degrees blocks its own ground only")
        {
            transform.rotation.y = 45.0f;
            addObstacle(components::NavmeshObstacleShape::Box, glm::vec3(8.0f, 4.0f, 8.0f));
            checkInsideAndBeside(WalkableGround(collect()), {5.0f, 0.5f, 0.0f}, {3.5f, 0.5f, 3.5f});
        }
        SUBCASE("a roof has ground below and above it")
        {
            transform.position.y = 5.0f;
            addBoxCollider(block, glm::vec3(8.0f, 1.0f, 8.0f));
            const WalkableGround ground(collect());
            CHECK(ground.canStandAt(kSite + glm::vec3(0.0f, 0.5f, 0.0f)));
            CHECK(ground.canStandAt(kSite + glm::vec3(0.0f, 5.5f, 0.0f)));
        }
        SUBCASE("an obstacle that is only partly on the tile, and some that are nowhere near it")
        {
            addObstacle(components::NavmeshObstacleShape::Box, glm::vec3(8.0f, 4.0f, 8.0f));
            auto geometry = collect();
            geometry.boundsMin.x = kSite.x - 2.0f;
            geometry.boundsMax.z = kSite.z + 2.0f;
            for (const float x : {-1.0e30f, -50.0f, 50.0f, 1.0e30f, std::numeric_limits<float>::quiet_NaN()})
                geometry.solids.push_back({glm::translate(glm::mat4(1.0f), kSite + glm::vec3(x, 0.0f, 0.0f))});
            checkInsideAndBeside(WalkableGround(geometry), {-1.6f, 0.5f, 1.6f}, {5.0f, 0.5f, 1.6f});
        }
    }

    // By rounding, the ground that Recast finds can be exactly as high as the top of the solid.
    TEST_CASE("the ground at the exact top of a solid stays, the ground at its exact bottom does not")
    {
        rcContext context(false);
        const float from[3] = {0.0f, 0.0f, 0.0f};
        const float to[3] = {1.0f, 10.0f, 1.0f};
        const std::unique_ptr<rcHeightfield, void (*)(rcHeightfield*)> spans(rcAllocHeightfield(), rcFreeHeightField);
        REQUIRE(rcCreateHeightfield(&context, *spans, 1, 1, from, to, 1.0f, 1.0f));
        REQUIRE(rcAddSpan(&context, *spans, 0, 0, 0, 2, RC_WALKABLE_AREA, 1)); // the floor below the solid
        REQUIRE(rcAddSpan(&context, *spans, 0, 0, 5, 6, RC_WALKABLE_AREA, 1)); // the top of the solid
        const std::unique_ptr<rcCompactHeightfield, void (*)(rcCompactHeightfield*)> field(rcAllocCompactHeightfield(),
                                                                                           rcFreeCompactHeightfield);
        REQUIRE(rcBuildCompactHeightfield(&context, 1, 1, *spans, *field));
        REQUIRE(field->spanCount == 2);

        const glm::mat4 center = glm::translate(glm::mat4(1.0f), glm::vec3(0.5f, 4.0f, 0.5f));
        core::blockGroundInSolids(*field, {{glm::scale(center, glm::vec3(1.0f, 2.0f, 1.0f))}});
        CHECK(field->areas[0] == RC_NULL_AREA);
        CHECK(field->areas[1] == RC_WALKABLE_AREA);
    }

    TEST_CASE("a disabled source contributes nothing")
    {
        ScopedEntities scope;
        const entt::entity block = scope.make(kSite);
        addBoxCollider(block, glm::vec3(1.0f));

        navigation::NavmeshInputGeometry geometry;
        services::SceneGeometryCollector(only(false, false)).collect(boundsAround(kSite, 100.0f), geometry);
        CHECK(geometry.isEmpty());
    }
}
