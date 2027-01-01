#include <doctest.h>

#include "test_fake_physics_provider.hpp"
#include "test_scene_ownership_fixture.hpp"

#include "impl/physics/PhysicsPlayModeHandler.hpp"
#include "impl/physics/PhysicsServiceImpl.hpp"

#include <functional>
#include <unordered_map>
#include <utility>
#include <vector>

// The physics bodies of entities that a sector brings: one per entity and only in Play, the same as in a scene, and
// none after Stop. The real world service, physics service and physics handler, with a fake physics world.

using namespace world_test;

namespace
{
    const glm::vec3 farAway(-5000.0f, 0.0f, 0.0f);

    // As the real one: it knows the last body of an entity, and an earlier one that was not removed stays in the world.
    struct BodyWorld : physics_test::FakePhysicsProvider
    {
        using Made = std::pair<services::RigidBodyData, services::ColliderData>;
        std::unordered_map<uint64_t, std::vector<Made>> made;
        int inWorld = 0;
        glm::vec3 velocity{0.0f};
        bool sleeping = false;

        void addRigidBody(services::EntityHandle entity, const services::RigidBodyData& body,
                          const services::ColliderData& collider) override
        {
            ++inWorld;
            made[entity.id].emplace_back(body, collider);
            FakePhysicsProvider::addRigidBody(entity, body, collider);
        }
        void addCollider(services::EntityHandle entity, const services::ColliderData& collider) override
        {
            ++inWorld;
            made[entity.id].emplace_back(services::RigidBodyData{}, collider);
            FakePhysicsProvider::addCollider(entity, collider);
        }
        void removeRigidBody(services::EntityHandle entity) override
        {
            inWorld -= bodies.has(entity);
            FakePhysicsProvider::removeRigidBody(entity);
        }
        glm::vec3 getLinearVelocity(services::EntityHandle) const override { return velocity; }
        bool isBodySleeping(services::EntityHandle) const override { return sleeping; }
    };

    struct BodySystems
    {
        BodyWorld physics;
        services::PhysicsServiceImpl service{&physics};
        services::PhysicsPlayModeHandler handler{&physics};
    };

    struct BodyFixture : OwnershipFixture
    {
        BodySystems& systems;

        BodyFixture(const char* directory, BodySystems& systems)
            : OwnershipFixture(prepared(directory, systems)), systems(systems)
        {
            systems.service.registerEventHandlers();
            createWorld();
        }

        // As in the Editor: the physics handler hears of Play before the world service.
        static const char* prepared(const char* directory, BodySystems& systems)
        {
            subscribeBeforeServices = [&systems] { systems.handler.subscribeToEvents(); };
            return directory;
        }

        uint64_t createBody(const char* name, const glm::vec3& position, components::RigidBodyType type)
        {
            const uint64_t uuid = createWall(name, position);
            registry().emplace<components::RigidBodyComponent>(raw(live(uuid))).type = type;
            return uuid;
        }

        uint64_t createWall(const char* name, const glm::vec3& position)
        {
            const auto entity = createEntity(name, position);
            registry().emplace<components::ColliderComponent>(raw(entity));
            return uuidOf(entity);
        }

        void frames(int count)
        {
            for (int i = 0; i < count; ++i)
            {
                worldService.update();
                systems.handler.kickUpdate(0.016f);
            }
        }

        void framesUntil(const std::function<bool()>& done)
        {
            for (int i = 0; i < 1000; ++i)
            {
                frames(1);
                if (done() && !isLoading())
                {
                    frames(2);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            FAIL("the world did not settle");
        }

        const std::vector<BodyWorld::Made>& madeFor(uint64_t uuid) const { return systems.physics.made[live(uuid).id]; }
    };
}

TEST_SUITE("StreamedBodies")
{
    TEST_CASE("VK-1950: an entity of a sector has one body in Play, and none in Edit")
    {
        BodySystems systems;
        BodyFixture f("VertexForge_VK1950_Bodies", systems);
        const uint64_t unit = f.createBody("Unit", homePosition, components::RigidBodyType::Dynamic);
        f.setDynamic(f.live(unit));
        const uint64_t rock = f.createBody("Rock", homePosition + glm::vec3(5.0f, 0.0f, 0.0f), components::RigidBodyType::Static);
        const uint64_t wall = f.createWall("Wall", homePosition + glm::vec3(9.0f, 0.0f, 0.0f));
        REQUIRE(f.save());
        f.reopen(); // as in the next editor session: the sector comes from its file
        REQUIRE(f.loadAndWait(home));
        REQUIRE(f.alive(unit));
        CHECK(systems.physics.inWorld == 0);

        f.lookFrom(homePosition);
        for (int round = 0; round < 3; ++round)
        {
            CAPTURE(round);
            f.play();
            f.framesUntil([&] { return f.alive(unit) && f.alive(rock) && f.alive(wall); });
            CHECK(systems.physics.inWorld == 3);
            for (const uint64_t uuid : {unit, rock, wall})
                CHECK(systems.physics.hasRigidBody(f.live(uuid)));

            f.stop();
            f.frames(3);
            CHECK(systems.physics.inWorld == 0);
        }
    }

    TEST_CASE("VK-1950: a sector gives an entity the collider that a scene gives it")
    {
        components::ColliderShape shape = components::ColliderShape::Box;
        SUBCASE("box") {}
        SUBCASE("sphere") { shape = components::ColliderShape::Sphere; }
        SUBCASE("capsule") { shape = components::ColliderShape::Capsule; }

        std::vector<services::ColliderData> colliders;
        for (const bool streamed : {false, true})
        {
            BodySystems systems;
            BodyFixture f("VertexForge_VK1950_BodyShapes", systems);
            if (!streamed)
                REQUIRE(f.save());
            const uint64_t unit = f.createBody("Unit", homePosition, components::RigidBodyType::Dynamic);
            auto& collider = f.registry().get<components::ColliderComponent>(f.raw(f.live(unit)));
            collider.shape = shape;
            collider.size = glm::vec3(50.0f, 60.0f, 70.0f);
            collider.height = 120.0f;
            collider.offset = glm::vec3(0.0f, 90.0f, 0.0f);
            f.registry().get<components::TransformComponent>(f.raw(f.live(unit))).scale = glm::vec3(0.01f, 0.02f, 0.01f);
            if (streamed)
                REQUIRE(f.save());

            f.lookFrom(homePosition);
            f.play();
            f.framesUntil([&] { return f.alive(unit); });
            REQUIRE(f.madeFor(unit).size() == 1);
            colliders.push_back(f.madeFor(unit).front().second);
        }
        const auto& scene = colliders[0];
        const auto& sector = colliders[1];
        CHECK(scene.offset.y == doctest::Approx(1.8f));
        CHECK(sector.shape == scene.shape);
        CHECK(sector.size == scene.size);
        CHECK(sector.height == scene.height);
        CHECK(sector.offset == scene.offset);
    }

    TEST_CASE("VK-1950: a dynamic triangle mesh gets no body, from a sector as from a scene")
    {
        bool streamed = false;
        SUBCASE("scene") {}
        SUBCASE("sector") { streamed = true; }

        BodySystems systems;
        BodyFixture f("VertexForge_VK1950_BodyRefused", systems);
        if (!streamed)
            REQUIRE(f.save());
        const uint64_t unit = f.createBody("Unit", homePosition, components::RigidBodyType::Dynamic);
        f.registry().get<components::ColliderComponent>(f.raw(f.live(unit))).shape = components::ColliderShape::TriangleMesh;
        if (streamed)
            REQUIRE(f.save());
        f.lookFrom(homePosition);
        f.play();
        f.framesUntil([&] { return f.alive(unit); });
        CHECK(f.madeFor(unit).empty());
    }

    TEST_CASE("VK-1950: a body keeps its velocity and its sleep while its sector is away")
    {
        BodySystems systems;
        BodyFixture f("VertexForge_VK1950_BodyVelocity", systems);
        const uint64_t unit = f.createBody("Unit", homePosition, components::RigidBodyType::Dynamic);
        REQUIRE(f.save());
        f.lookFrom(homePosition);
        f.play();
        f.framesUntil([&] { return f.alive(unit); });
        REQUIRE(f.madeFor(unit).size() == 1);
        CHECK(f.madeFor(unit).front().first.activateOnAdd);

        SUBCASE("it moves") { systems.physics.velocity = glm::vec3(3.0f, 0.0f, 0.0f); }
        SUBCASE("it sleeps") { systems.physics.sleeping = true; }
        f.lookFrom(farAway);
        f.framesUntil([&] { return !f.alive(unit); });
        CHECK(systems.physics.inWorld == 0);
        f.lookFrom(homePosition);
        f.framesUntil([&] { return f.alive(unit); });

        const auto& body = f.madeFor(unit).back().first;
        CHECK(body.linearVelocity == systems.physics.velocity);
        CHECK(body.activateOnAdd == !systems.physics.sleeping);
    }
}
