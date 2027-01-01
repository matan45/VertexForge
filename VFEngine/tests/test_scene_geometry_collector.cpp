#include <doctest.h>
#include <adapters/navmesh/NavmeshSolids.hpp>
#include <impl/navigation/SceneGeometryCollector.hpp>
#include <events/EventDispatcher.hpp>
#include <events/render/RenderEvents.hpp>
#include <scene/EntityRegistry.hpp>
#include <components/Components.hpp>
#include <entt/entt.hpp>
#include <glm/glm.hpp>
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
