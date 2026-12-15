#include <doctest.h>

#include <impl/destruction/DebrisManager.hpp>
#include <impl/destruction/DestructionHelpers.hpp>
#include <impl/destruction/DestructionServiceImpl.hpp>
#include <events/EventDispatcher.hpp>
#include <events/destruction/DestructionEvents.hpp>
#include <events/physics/PhysicsEvents.hpp>
#include <events/render/MaterialEvents.hpp>
#include <events/scene/ComponentMediaEvents.hpp>
#include <events/scene/EntityTransformEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <data/EntityHandle.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <components/Components.hpp>
#include <asset/AssetGUID.hpp>
#include <asset/AssetRef.hpp>

#include <glm/glm.hpp>
#include <cstdint>
#include <string>
#include <vector>

// VK-1828 (+ VK-1833): the Runtime now runs the destruction service too, so its scene lifecycle matters in shipped
// games.
// - A scene clear destroys every fragment, pooled fragment and decal without telling the managers. The service now
//   forgets their ids and its queued work on SceneClearedNotification, and deletes nothing.
// - Only the instance that registered the command and query handlers removes them again, in its destructor.
// - DebrisManager skips a pooled id whose entity is gone (it read a dead entity), marks a faded fragment Pooled when it
//   pools it (left FadingOut, it was released again every frame and filled the pool with copies of its id), and a
//   reused fragment gets its collider and body replaced instead of emplaced a second time (VK-1833).
// The scene, material and physics commands are stubbed through the dispatcher and removed again. The fragments are real
// entities in the global registry, destroyed when the stubs go.

namespace
{
    namespace scn = ::events::scene;
    namespace phys = ::events::physics;
    namespace dst = ::events::destruction;
    using services::destruction_internal::fromHandle;
    using services::destruction_internal::isValidHandle;
    using services::destruction_internal::toHandle;

    struct StubLog
    {
        std::vector<entt::entity> created; // by CreateEntityCommand, in order
        int deletes = 0;
        int bodiesRemoved = 0;
    };

    // Stubs the commands and the query DebrisManager sends, for one test, and removes them again together with every
    // entity they created that is still alive. test_prefab_rig_live_builder.cpp and test_ui_listview.cpp register some
    // of these once and keep them; they sort after this file, so they register theirs after these are gone.
    class DebrisStubs
    {
    public:
        explicit DebrisStubs(StubLog& stubLog)
            : log(stubLog)
        {
            scene::EntityRegistry::init(); // UUID lookup hooks (idempotent)
            auto& d = ::events::EventDispatcher::instance();
            StubLog* l = &log;

            d.registerCommandHandler<scn::CreateEntityCommand>(
                [l](const scn::CreateEntityCommand& c) -> services::EntityHandle
                {
                    scene::Entity entity(c.name);
                    l->created.push_back(entity.getHandle());
                    return toHandle(entity.getHandle());
                });
            d.registerCommandHandler<scn::DeleteEntityCommand>(
                [l](const scn::DeleteEntityCommand& c) -> bool
                {
                    auto& registry = scene::EntityRegistry::getRegistry();
                    if (!isValidHandle(c.entity, registry))
                        return false;
                    registry.destroy(fromHandle(c.entity));
                    ++l->deletes;
                    return true;
                });
            d.registerCommandHandler<scn::SetEntityStaticCommand>(
                [](const scn::SetEntityStaticCommand&) { return true; });
            d.registerCommandHandler<scn::SetTransformCommand>([](const scn::SetTransformCommand&) {});
            d.registerCommandHandler<scn::SetEntityActiveCommand>([](const scn::SetEntityActiveCommand&) {});
            d.registerCommandHandler<scn::AddMeshComponentCommand>(
                [](const scn::AddMeshComponentCommand& c)
                {
                    scene::EntityRegistry::getRegistry().emplace_or_replace<components::MeshComponent>(
                        fromHandle(c.entity));
                    return true;
                });
            d.registerCommandHandler<scn::SetMeshDataCommand>(
                [](const scn::SetMeshDataCommand& c)
                {
                    auto& mesh = scene::EntityRegistry::getRegistry().get_or_emplace<components::MeshComponent>(
                        fromHandle(c.entity));
                    mesh.meshRef = c.meshData.meshRef;
                    mesh.submeshIndex = c.meshData.submeshIndex;
                    return true;
                });
            d.registerCommandHandler<::events::material::SetMaterialDataCommand>(
                [](const ::events::material::SetMaterialDataCommand&) { return true; });
            d.registerCommandHandler<phys::AddRigidBodyCommand>([](const phys::AddRigidBodyCommand&) {});
            d.registerCommandHandler<phys::RemoveRigidBodyCommand>(
                [l](const phys::RemoveRigidBodyCommand&) { ++l->bodiesRemoved; });
            d.registerCommandHandler<phys::SetPhysicsPositionCommand>([](const phys::SetPhysicsPositionCommand&) {});
            d.registerCommandHandler<phys::SetPhysicsRotationCommand>([](const phys::SetPhysicsRotationCommand&) {});
            d.registerCommandHandler<phys::ApplyImpulseCommand>([](const phys::ApplyImpulseCommand&) {});
            // Every body sleeps at once: a fragment is Sleeping after the update that spawned it.
            d.registerQueryHandler<phys::IsBodySleepingQuery>([](const phys::IsBodySleepingQuery&) { return true; });
        }

        ~DebrisStubs()
        {
            auto& d = ::events::EventDispatcher::instance();
            d.unregisterCommandHandler<scn::CreateEntityCommand>();
            d.unregisterCommandHandler<scn::DeleteEntityCommand>();
            d.unregisterCommandHandler<scn::SetEntityStaticCommand>();
            d.unregisterCommandHandler<scn::SetTransformCommand>();
            d.unregisterCommandHandler<scn::SetEntityActiveCommand>();
            d.unregisterCommandHandler<scn::AddMeshComponentCommand>();
            d.unregisterCommandHandler<scn::SetMeshDataCommand>();
            d.unregisterCommandHandler<::events::material::SetMaterialDataCommand>();
            d.unregisterCommandHandler<phys::AddRigidBodyCommand>();
            d.unregisterCommandHandler<phys::RemoveRigidBodyCommand>();
            d.unregisterCommandHandler<phys::SetPhysicsPositionCommand>();
            d.unregisterCommandHandler<phys::SetPhysicsRotationCommand>();
            d.unregisterCommandHandler<phys::ApplyImpulseCommand>();
            d.unregisterQueryHandler<phys::IsBodySleepingQuery>();

            auto& registry = scene::EntityRegistry::getRegistry();
            for (entt::entity entity : log.created)
            {
                if (registry.valid(entity))
                    registry.destroy(entity);
            }
        }

        DebrisStubs(const DebrisStubs&) = delete;
        DebrisStubs& operator=(const DebrisStubs&) = delete;

    private:
        StubLog& log;
    };

    // A fracture mesh whose path resolves without the AssetDatabase: the pool keys fragments by that path.
    asset::AssetRef fragmentMesh()
    {
        return asset::AssetRef::fromGUIDAndPath(asset::AssetGUID::generate(), "tests/destruction_lifecycle_rock.vfMesh");
    }

    services::FragmentSpawnRequest fragmentRequest(const asset::AssetRef& mesh, uint32_t index)
    {
        services::FragmentSpawnRequest request;
        request.fractureAssetRef = mesh;
        request.fragmentIndex = index;
        request.mass = 1.0f + static_cast<float>(index);
        request.lifetime = 0.0f; // starts fading on its first sleeping update
        return request;
    }

    // A one-second fade at half-second updates: a fragment is Sleeping after the update that spawns it, FadingOut
    // (0.5) after the next one, and pooled by the third (1.0).
    constexpr float kUpdateSeconds = 0.5f;

    services::DebrisConfig debrisConfig()
    {
        services::DebrisConfig config;
        config.fadeOutDuration = 1.0f;
        return config;
    }

    struct DebrisRun
    {
        services::DebrisManager manager{debrisConfig()};
        uint32_t frame = 0;

        void step(int updates = 1)
        {
            for (int i = 0; i < updates; ++i)
                manager.update(kUpdateSeconds, ++frame);
        }
    };

    components::FragmentComponent& fragmentOf(entt::entity entity)
    {
        return scene::EntityRegistry::getRegistry().get<components::FragmentComponent>(entity);
    }

    // Spawns one fragment and runs it until it is pooled; returns it.
    entt::entity spawnAndPool(DebrisRun& run, const StubLog& log, const asset::AssetRef& mesh)
    {
        const size_t createdBefore = log.created.size();
        run.manager.requestSpawn({fragmentRequest(mesh, 0)});
        run.step(3);
        REQUIRE(log.created.size() == createdBefore + 1);
        const entt::entity fragment = log.created.back();
        REQUIRE(scene::EntityRegistry::getRegistry().valid(fragment));
        CHECK(fragmentOf(fragment).state == components::FragmentState::Pooled);
        return fragment;
    }
}

TEST_SUITE("DestructionSceneLifecycle")
{
    TEST_CASE("VK-1828: a scene clear drops the queued explosions, so the next update publishes none")
    {
        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();

        services::DestructionServiceImpl service;
        service.registerEventHandlers();

        int explosions = 0;
        ::events::ScopedSubscription subscription(d.subscribe<dst::ExplosionOccurredNotification>(
            [&explosions](const dst::ExplosionOccurredNotification&) { ++explosions; }));

        // Far from anything another test left in the registry: only the notification is observed.
        dst::ExplosionDamageCommand explosion;
        explosion.center = glm::vec3(1.0e6f);
        explosion.radius = 1.0f;

        d.execute(explosion);
        service.update(0.016f);
        CHECK(explosions == 1); // a queued explosion goes out with the next update

        d.execute(explosion);
        d.publish(scn::SceneClearedNotification{});
        service.update(0.016f);
        CHECK(explosions == 1);
        CHECK(log.deletes == 0);
    }

    TEST_CASE("VK-1828: only the instance that registered the destruction handlers removes them")
    {
        auto& d = ::events::EventDispatcher::instance();
        {
            services::DestructionServiceImpl owner;
            owner.registerEventHandlers();
            owner.registerEventHandlers(); // guarded: registers and subscribes once
            {
                services::DestructionServiceImpl bystander; // never registered: its destructor removes nothing
            }

            // Invalid handles: every handler returns at once.
            CHECK_NOTHROW(d.execute(dst::ApplyDamageCommand{}));
            CHECK_NOTHROW(d.execute(dst::TriggerDestructionCommand{}));
            CHECK(d.query(dst::GetHealthQuery{}) == 0.0f);
            CHECK_FALSE(d.query(dst::IsDestroyedQuery{}));
        }

        CHECK_THROWS(d.execute(dst::ApplyDamageCommand{}));
        CHECK_THROWS(d.execute(dst::ExplosionDamageCommand{}));
        CHECK_THROWS(d.execute(dst::TriggerDestructionCommand{}));
        CHECK_THROWS(d.query(dst::GetHealthQuery{}));
        CHECK_THROWS(d.query(dst::IsDestroyedQuery{}));
    }

    TEST_CASE("VK-1828: a faded fragment is pooled once and marked Pooled; its reuse replaces its collider and body "
              "(VK-1833)")
    {
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun run;
        auto& registry = scene::EntityRegistry::getRegistry();

        const entt::entity pooled = spawnAndPool(run, log, mesh);
        CHECK(log.bodiesRemoved == 1);

        run.step(20);
        CHECK(fragmentOf(pooled).state == components::FragmentState::Pooled);
        CHECK(log.bodiesRemoved == 1); // released exactly once
        CHECK(log.deletes == 0);
        CHECK(run.manager.getActiveCount() == 0);

        // The pool holds the fragment once: of two spawns, one reuses it and the other creates an entity.
        run.manager.requestSpawn({fragmentRequest(mesh, 1), fragmentRequest(mesh, 2)});
        run.step();
        REQUIRE(log.created.size() == 2);
        const entt::entity created = log.created.back();
        REQUIRE(registry.valid(pooled));
        REQUIRE(registry.valid(created));
        CHECK(created != pooled);
        CHECK(run.manager.getActiveCount() == 2);

        // VK-1833: the reused fragment still had the collider and body of its first spawn; both now describe the new
        // request instead of asserting in emplace.
        CHECK(fragmentOf(pooled).state != components::FragmentState::Pooled);
        CHECK(fragmentOf(pooled).fragmentIndex == 1);
        CHECK(registry.get<components::ColliderComponent>(pooled).submeshIndex == 1);
        CHECK(registry.get<components::RigidBodyComponent>(pooled).mass == doctest::Approx(2.0f));
        // VK-1828: the reused entity draws the new request's piece, the one its collider uses, not its first spawn's.
        CHECK(registry.get<components::MeshComponent>(pooled).submeshIndex == 1);
        CHECK(fragmentOf(created).fragmentIndex == 2);
        CHECK(registry.get<components::ColliderComponent>(created).submeshIndex == 2);
    }

    TEST_CASE("VK-1828: a pooled id whose entity is gone, or lost its FragmentComponent, is skipped and a new fragment "
              "is created")
    {
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun run;
        auto& registry = scene::EntityRegistry::getRegistry();

        const entt::entity pooled = spawnAndPool(run, log, mesh);

        SUBCASE("destroyed outside the manager (a sector unload)")
        {
            registry.destroy(pooled);
        }
        SUBCASE("alive without its FragmentComponent")
        {
            registry.remove<components::FragmentComponent>(pooled);
        }

        run.manager.requestSpawn({fragmentRequest(mesh, 3)});
        run.step();

        REQUIRE(log.created.size() == 2);
        const entt::entity created = log.created.back();
        REQUIRE(registry.valid(created));
        CHECK(created != pooled);
        CHECK(fragmentOf(created).fragmentIndex == 3);
        CHECK(registry.get<components::ColliderComponent>(created).submeshIndex == 3);
        CHECK(log.deletes == 0);
    }

    TEST_CASE("VK-1828: forgetSceneEntities drops the pool and the spawn queue and deletes nothing")
    {
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun run;

        const entt::entity pooled = spawnAndPool(run, log, mesh);
        run.manager.requestSpawn({fragmentRequest(mesh, 4), fragmentRequest(mesh, 5)});
        run.manager.forgetSceneEntities();
        CHECK(run.manager.getActiveCount() == 0);

        run.step();
        CHECK(log.created.size() == 1); // the queued spawns are gone
        CHECK(fragmentOf(pooled).state == components::FragmentState::Pooled); // and nothing reused the fragment
        CHECK(log.deletes == 0);

        run.manager.requestSpawn({fragmentRequest(mesh, 6)});
        run.step();
        REQUIRE(log.created.size() == 2); // the pool is empty: a new entity
        CHECK(fragmentOf(log.created.back()).fragmentIndex == 6);
        CHECK(fragmentOf(pooled).state == components::FragmentState::Pooled);
        CHECK(log.deletes == 0);
        CHECK(log.bodiesRemoved == 1);
    }
}
