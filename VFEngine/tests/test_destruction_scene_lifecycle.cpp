#include <doctest.h>

#include <impl/destruction/DamagePropagationManager.hpp>
#include <impl/destruction/DebrisManager.hpp>
#include <impl/destruction/DestructionHelpers.hpp>
#include <impl/destruction/DestructionServiceImpl.hpp>
#include <events/EventDispatcher.hpp>
#include <events/destruction/DestructionEvents.hpp>
#include <events/editor/EditorModeEvents.hpp>
#include <events/lifecycle/AssetLifecycleEvents.hpp>
#include <events/physics/PhysicsEvents.hpp>
#include <events/render/MaterialEvents.hpp>
#include <events/render/RenderEvents.hpp>
#include <events/scene/ComponentMediaEvents.hpp>
#include <events/scene/EntityTransformEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <data/EditorMode.hpp>
#include <data/EntityHandle.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <components/Components.hpp>
#include <asset/AssetGUID.hpp>
#include <asset/AssetRef.hpp>
#include <print/Log.hpp>
#include <resource/VirtualFileSystem.hpp>

#include "test_packed_game_folder.hpp"

#include <nlohmann/json.hpp>

#include <glm/glm.hpp>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// VK-1828 (+ VK-1833): the Runtime now runs the destruction service too, so its scene lifecycle matters in shipped
// games.
// - A scene clear destroys every fragment, pooled fragment and decal without telling the managers. The service now
//   forgets their ids and its queued work on SceneClearedNotification, and deletes nothing.
// - Only the instance that registered the command and query handlers removes them again, in its destructor.
// - DebrisManager skips a pooled id whose entity is gone (it read a dead entity), marks a faded fragment Pooled when it
//   pools it (left FadingOut, it was released again every frame and filled the pool with copies of its id), and a
//   reused fragment gets its collider and body replaced instead of emplaced a second time, and its FragmentComponent
//   (collision sound included) initialized exactly as a new fragment's (VK-1833), and it draws the new request's
//   material (VK-1837).
// - VK-1842: a fracture's fragment centres come from its .vfmeta through the VirtualFileSystem (a shipped game's
//   .vfpak); a missing one is an error, logged once per fracture mesh.
// - VK-1849: a full budget with spawns waiting fades out sleeping fragments, the farthest from the camera first
//   (nothing was ever evicted, and the distance was measured from the world origin).
// - VK-1873: a fading fragment shrinks from the scale it spawned with.
// - VK-1874: fragments, propagation and explosions use WORLD transforms of parented entities.
// - VK-1844: GetDestructionStateQuery reports the queue, the pieces and the entity each came from. An entity without a
//   fracture mesh breaks without pieces (it stayed, undamageable); an explosion's centre is its strongest point (it did
//   nothing there); damage that deletes entities does not disturb the walk over the others; a piece of a mesh with
//   submesh materials only draws with one of them; pieces lost to a full queue are counted. Damage reads the
//   Destructible again after its notification, whose subscribers may remove it.
// - VK-1952: a piece whose body never sleeps fades too, 30 seconds and its lifetime after it spawned, and makes room
//   for new debris when no resting piece is left to do so (500 of them blocked every new piece until Stop).
// - VK-1954: a collision damages with a type of its own, not Any, which passed every damage filter. A full explosion
//   queue tells its caller; propagations have no limit; the two take turns.
// - VK-1958: a break spawns every piece the fracture mesh has now, or as many as the Destructible's limit. A number
//   stored in the component missed the pieces that a Reimport added.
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

    // An AddRigidBodyCommand (add) or a RemoveRigidBodyCommand, as the physics stub received it.
    struct BodyCommand
    {
        bool add = false;
        entt::entity entity = entt::null;
        // An add's body: the entity's RigidBodyComponent / ColliderComponent when the command arrived, and what the
        // command itself carries to physics.
        float componentMass = 0.0f;
        int32_t componentSubmesh = -1;
        float commandMass = 0.0f;
        int32_t commandSubmesh = -1;
    };

    // A SetMaterialDataCommand, as the material stub received it (VK-1837).
    struct MaterialCommand
    {
        entt::entity entity = entt::null;
        asset::AssetRef defaultMaterialRef;
    };

    struct StubLog
    {
        std::vector<entt::entity> created; // by CreateEntityCommand, in order
        int deletes = 0;
        int bodiesRemoved = 0;
        std::vector<BodyCommand> bodyCommands; // in order
        std::vector<MaterialCommand> materialCommands; // in order
        std::vector<glm::vec3> positions; // SetTransformCommand positions of the entities in `created` (VK-1842)
        std::vector<glm::vec3> rotations; // and their rotations and scales (VK-1873, VK-1874)
        std::vector<glm::vec3> scales;
        std::vector<std::pair<entt::entity, glm::vec3>> impulses; // ApplyImpulseCommand (VK-1874)
        bool asleep = true; // what the physics stub says of every body (VK-1952)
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
            d.registerCommandHandler<scn::SetTransformCommand>(
                [l](const scn::SetTransformCommand& c)
                {
                    // Only this test's fragments: a fading fragment another test left would be moved too.
                    if (std::find(l->created.begin(), l->created.end(), fromHandle(c.entity)) != l->created.end())
                    {
                        l->positions.push_back(c.transform.position);
                        l->rotations.push_back(c.transform.rotation);
                        l->scales.push_back(c.transform.scale);
                    }
                });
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
                [l](const ::events::material::SetMaterialDataCommand& c)
                {
                    l->materialCommands.push_back({fromHandle(c.entity), c.materialData.defaultMaterialRef});
                    auto& material =
                        scene::EntityRegistry::getRegistry().get_or_emplace<components::MaterialComponent>(
                            fromHandle(c.entity));
                    material.defaultMaterialRef = c.materialData.defaultMaterialRef;
                    return true;
                });
            d.registerCommandHandler<phys::AddRigidBodyCommand>(
                [l](const phys::AddRigidBodyCommand& c)
                {
                    auto& registry = scene::EntityRegistry::getRegistry();
                    BodyCommand command;
                    command.add = true;
                    command.entity = fromHandle(c.entity);
                    if (const auto* body = registry.try_get<components::RigidBodyComponent>(command.entity))
                        command.componentMass = body->mass;
                    if (const auto* collider = registry.try_get<components::ColliderComponent>(command.entity))
                        command.componentSubmesh = collider->submeshIndex;
                    command.commandMass = c.rigidBody.mass;
                    command.commandSubmesh = c.collider.submeshIndex;
                    l->bodyCommands.push_back(command);
                });
            d.registerCommandHandler<phys::RemoveRigidBodyCommand>(
                [l](const phys::RemoveRigidBodyCommand& c)
                {
                    ++l->bodiesRemoved;
                    BodyCommand command;
                    command.entity = fromHandle(c.entity);
                    l->bodyCommands.push_back(command);
                });
            d.registerCommandHandler<phys::SetPhysicsPositionCommand>([](const phys::SetPhysicsPositionCommand&) {});
            d.registerCommandHandler<phys::SetPhysicsRotationCommand>([](const phys::SetPhysicsRotationCommand&) {});
            d.registerCommandHandler<phys::ApplyImpulseCommand>(
                [l](const phys::ApplyImpulseCommand& c) { l->impulses.emplace_back(fromHandle(c.entity), c.impulse); });
            // Every body sleeps at once unless a test says otherwise: a fragment is Sleeping after the update that
            // spawned it.
            d.registerQueryHandler<phys::IsBodySleepingQuery>(
                [l](const phys::IsBodySleepingQuery&) { return l->asleep; });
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

    services::DebrisConfig debrisConfig(uint32_t maxActiveFragments = 500)
    {
        services::DebrisConfig config;
        config.maxActiveFragments = maxActiveFragments;
        config.fadeOutDuration = 1.0f;
        return config;
    }

    struct DebrisRun
    {
        services::DebrisManager manager;
        uint32_t frame = 0;
        std::optional<glm::vec3> camera; // VK-1849

        explicit DebrisRun(uint32_t maxActiveFragments = 500) : manager(debrisConfig(maxActiveFragments)) {}
        explicit DebrisRun(const services::DebrisConfig& config) : manager(config) {}

        void step(int updates = 1)
        {
            for (int i = 0; i < updates; ++i)
                manager.update(kUpdateSeconds, ++frame, camera);
        }
    };

    components::FragmentComponent& fragmentOf(entt::entity entity)
    {
        return scene::EntityRegistry::getRegistry().get<components::FragmentComponent>(entity);
    }

    // Spawns one fragment that stays until it is evicted, at rest or moving as log.asleep says, and puts it at
    // `position` (the transform stub moves nothing).
    entt::entity spawnAt(DebrisRun& run, const StubLog& log, const asset::AssetRef& mesh, uint32_t index,
                         const glm::vec3& position)
    {
        const size_t createdBefore = log.created.size();
        services::FragmentSpawnRequest request = fragmentRequest(mesh, index);
        request.lifetime = 1.0e6f;
        run.manager.requestSpawn({request});
        run.step();
        REQUIRE(log.created.size() == createdBefore + 1);
        const entt::entity fragment = log.created.back();
        scene::EntityRegistry::getRegistry().get<components::TransformComponent>(fragment).position = position;
        REQUIRE(fragmentOf(fragment).state ==
                (log.asleep ? components::FragmentState::Sleeping : components::FragmentState::Active));
        return fragment;
    }

    // Queues one more fragment that stays until it is evicted.
    void queueSpawn(DebrisRun& run, const asset::AssetRef& mesh, uint32_t index)
    {
        services::FragmentSpawnRequest request = fragmentRequest(mesh, index);
        request.lifetime = 1.0e6f;
        run.manager.requestSpawn({request});
    }

    void checkVec3(const glm::vec3& actual, const glm::vec3& expected)
    {
        for (int i = 0; i < 3; ++i)
        {
            CAPTURE(i);
            CHECK(actual[i] == doctest::Approx(expected[i]).epsilon(0.001));
        }
    }

    // An empty folder in the temp folder, deleted at the end of the test.
    struct TempFolder
    {
        std::filesystem::path path;

        explicit TempFolder(const std::wstring& name) : path(std::filesystem::temp_directory_path() / name)
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            std::filesystem::create_directories(path);
        }
        ~TempFolder()
        {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
        TempFolder(const TempFolder&) = delete;
        TempFolder& operator=(const TempFolder&) = delete;
    };

    // An entity with a LOCAL transform under `parent` (none: a root), destroyed at the end of the test (VK-1874).
    struct PlacedEntity
    {
        entt::entity handle = entt::null;

        PlacedEntity(const glm::vec3& position, const glm::vec3& rotation, const glm::vec3& scale,
                     entt::entity parent = entt::null)
        {
            scene::Entity entity("vk1874_entity");
            handle = entity.getHandle();
            auto& transform = entity.getComponent<components::TransformComponent>();
            transform.position = position;
            transform.rotation = rotation;
            transform.scale = scale;
            if (parent != entt::null)
                scene::EntityRegistry::getRegistry().emplace_or_replace<components::ParentComponent>(handle, parent);
        }
        ~PlacedEntity()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            if (registry.valid(handle)) // a destroyed destructible is gone already
                registry.destroy(handle);
        }
        PlacedEntity(const PlacedEntity&) = delete;
        PlacedEntity& operator=(const PlacedEntity&) = delete;

        components::DestructibleComponent& makeDestructible() const
        {
            return scene::EntityRegistry::getRegistry().emplace<components::DestructibleComponent>(handle);
        }
    };

    // VK-1844. A root entity that breaks into the pieces of `mesh`, at most `maxFragments` unless that is 0. A mesh
    // without a .vfmeta, as fragmentMesh(), gives exactly the limit.
    components::DestructibleComponent& makeBreakable(const PlacedEntity& entity, const std::string& name,
                                                     const asset::AssetRef& mesh, uint32_t maxFragments)
    {
        scene::EntityRegistry::getRegistry().get<components::NameComponent>(entity.handle).name = name;
        auto& destructible = entity.makeDestructible();
        destructible.fractureAssetRef = mesh;
        destructible.maxFragments = maxFragments;
        return destructible;
    }

    services::DestructionStateData destructionState()
    {
        return ::events::EventDispatcher::instance().query(dst::GetDestructionStateQuery{});
    }

    void breakEntity(entt::entity entity)
    {
        dst::TriggerDestructionCommand command;
        command.entity = toHandle(entity);
        ::events::EventDispatcher::instance().execute(command);
    }

    uint64_t nextLogSequence()
    {
        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        return util::logSequenceCounter.load();
    }

    size_t warningsSince(uint64_t firstSequence, const std::string& text)
    {
        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        return static_cast<size_t>(std::count_if(
            util::imguiConsoleBuffer.begin(), util::imguiConsoleBuffer.end(),
            [firstSequence, &text](const util::LogEntry& entry)
            {
                return entry.sequenceNumber >= firstSequence && entry.level == util::LogLevel::Warning &&
                       entry.message.find(text) != std::string::npos;
            }));
    }

    // How many SetMaterialDataCommands the entity received, and the default material of the last one (invalid when
    // none).
    size_t materialCommandsFor(const StubLog& log, entt::entity entity)
    {
        size_t count = 0;
        for (const MaterialCommand& command : log.materialCommands)
        {
            if (command.entity == entity)
                ++count;
        }
        return count;
    }

    asset::AssetRef lastMaterialOf(const StubLog& log, entt::entity entity)
    {
        for (auto it = log.materialCommands.rbegin(); it != log.materialCommands.rend(); ++it)
        {
            if (it->entity == entity)
                return it->defaultMaterialRef;
        }
        return {};
    }

    // Spawns one fragment (piece 0, with this collision sound and default material) and runs it until it is pooled;
    // returns it.
    entt::entity spawnAndPool(DebrisRun& run, const StubLog& log, const asset::AssetRef& mesh,
                              const asset::AssetRef& collisionAudio = {}, const asset::AssetRef& material = {})
    {
        const size_t createdBefore = log.created.size();
        services::FragmentSpawnRequest request = fragmentRequest(mesh, 0);
        request.collisionAudioRef = collisionAudio;
        request.sourceMaterial.defaultMaterialRef = material;
        run.manager.requestSpawn({request});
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
            CHECK_NOTHROW(d.query(dst::GetDestructionStateQuery{})); // VK-1844
        }

        CHECK_THROWS(d.execute(dst::ApplyDamageCommand{}));
        CHECK_THROWS(d.execute(dst::ExplosionDamageCommand{}));
        CHECK_THROWS(d.execute(dst::TriggerDestructionCommand{}));
        CHECK_THROWS(d.query(dst::GetHealthQuery{}));
        CHECK_THROWS(d.query(dst::IsDestroyedQuery{}));
        CHECK_THROWS(d.query(dst::GetDestructionStateQuery{}));
    }

    TEST_CASE("VK-1828: a faded fragment is pooled once and marked Pooled; its reuse replaces its collider and body "
              "(VK-1833)")
    {
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun run;
        auto& registry = scene::EntityRegistry::getRegistry();

        // Two destructibles that share the fracture mesh but not their collision sound.
        const asset::AssetRef firstSound = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const asset::AssetRef secondSound = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        REQUIRE(firstSound.isValid());
        REQUIRE(secondSound.isValid());
        REQUIRE(firstSound != secondSound);
        // VK-1837: nor their material.
        const asset::AssetRef firstMaterial = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const asset::AssetRef secondMaterial = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        REQUIRE(firstMaterial.isValid());
        REQUIRE(secondMaterial.isValid());
        REQUIRE(firstMaterial != secondMaterial);

        const entt::entity pooled = spawnAndPool(run, log, mesh, firstSound, firstMaterial);
        CHECK(log.bodiesRemoved == 1);
        CHECK(fragmentOf(pooled).collisionAudioRef == firstSound);
        CHECK(materialCommandsFor(log, pooled) == 1);
        CHECK(lastMaterialOf(log, pooled) == firstMaterial);

        // Its first life: one body for request 0 (mass 1, piece 0), removed when the fragment was pooled.
        REQUIRE(log.bodyCommands.size() == 2);
        CHECK(log.bodyCommands[0].add);
        CHECK(log.bodyCommands[0].entity == pooled);
        CHECK(log.bodyCommands[0].componentMass == doctest::Approx(1.0f));
        CHECK(log.bodyCommands[0].componentSubmesh == 0);
        CHECK_FALSE(log.bodyCommands[1].add);
        CHECK(log.bodyCommands[1].entity == pooled);

        run.step(20);
        CHECK(fragmentOf(pooled).state == components::FragmentState::Pooled);
        CHECK(log.bodiesRemoved == 1); // released exactly once
        CHECK(log.bodyCommands.size() == 2);
        CHECK(log.deletes == 0);
        CHECK(run.manager.getActiveCount() == 0);

        // Only the initializer writes fadeOutDuration, so one manager never leaves a different one behind; this stands
        // in for whatever an earlier life left, which a reuse must overwrite as a new fragment would have it.
        fragmentOf(pooled).fadeOutDuration = 7.0f;

        // The pool holds the fragment once: of two spawns, one reuses it and the other creates an entity.
        services::FragmentSpawnRequest reuseRequest = fragmentRequest(mesh, 1);
        reuseRequest.collisionAudioRef = secondSound;
        reuseRequest.sourceMaterial.defaultMaterialRef = secondMaterial;
        run.manager.requestSpawn({reuseRequest, fragmentRequest(mesh, 2)});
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

        // VK-1833: physics got exactly one more body for the reused fragment, after the remove that pooled it, built
        // from request 1 (mass 2, piece 1) in the command and in the entity's components; the new entity got its own.
        REQUIRE(log.bodyCommands.size() == 4);
        const BodyCommand& reuseAdd = log.bodyCommands[2];
        CHECK(reuseAdd.add);
        CHECK(reuseAdd.entity == pooled);
        CHECK(reuseAdd.componentMass == doctest::Approx(2.0f));
        CHECK(reuseAdd.componentSubmesh == 1);
        CHECK(reuseAdd.commandMass == doctest::Approx(2.0f));
        CHECK(reuseAdd.commandSubmesh == 1);
        const BodyCommand& createdAdd = log.bodyCommands[3];
        CHECK(createdAdd.add);
        CHECK(createdAdd.entity == created);
        CHECK(createdAdd.componentMass == doctest::Approx(3.0f));
        CHECK(createdAdd.componentSubmesh == 2);
        CHECK(log.bodiesRemoved == 1);

        // VK-1833: the reused fragment starts a new life like a new one: it plays the sound of the destructible that
        // spawned it this time, not its first one's, and fades over the configured duration.
        CHECK(fragmentOf(pooled).collisionAudioRef == secondSound);
        CHECK(fragmentOf(pooled).fadeOutDuration == doctest::Approx(1.0f));
        CHECK(fragmentOf(pooled).spawnFrame == run.frame);
        CHECK(fragmentOf(pooled).elapsed == doctest::Approx(kUpdateSeconds)); // reset, then one update
        CHECK_FALSE(fragmentOf(created).collisionAudioRef.isValid());

        // VK-1837: the reused entity got exactly one more material, the one of the request that reused it; the new
        // entity got its own request's (none).
        CHECK(materialCommandsFor(log, pooled) == 2);
        CHECK(lastMaterialOf(log, pooled) == secondMaterial);
        CHECK(materialCommandsFor(log, created) == 1);
        CHECK_FALSE(lastMaterialOf(log, created).isValid());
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

    TEST_CASE("VK-1849: a full budget with spawns waiting fades out the sleeping fragment farthest from the camera")
    {
        // The budget counts every fragment of the registry: drop what another test may have left.
        scene::EntityRegistry::getRegistry().clear<components::FragmentComponent>();
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun run(2);
        const entt::entity atOrigin = spawnAt(run, log, mesh, 0, glm::vec3(0.0f)); // the older one
        const entt::entity faraway = spawnAt(run, log, mesh, 1, glm::vec3(100.0f, 0.0f, 0.0f));

        entt::entity evicted = entt::null, kept = entt::null;
        SUBCASE("the camera is at the far fragment: the one at the world origin goes")
        {
            run.camera = glm::vec3(100.0f, 5.0f, 0.0f);
            evicted = atOrigin;
            kept = faraway;
        }
        SUBCASE("the camera is at the world origin: the far one goes")
        {
            run.camera = glm::vec3(0.0f, 5.0f, 0.0f);
            evicted = faraway;
            kept = atOrigin;
        }
        SUBCASE("no camera yet: the oldest goes")
        {
            evicted = atOrigin;
            kept = faraway;
        }

        // A full budget alone evicts nothing.
        run.step(3);
        CHECK(fragmentOf(atOrigin).state == components::FragmentState::Sleeping);
        CHECK(fragmentOf(faraway).state == components::FragmentState::Sleeping);

        // One spawn waits: one fragment starts its normal fade (half done after this update).
        queueSpawn(run, mesh, 7);
        run.step();
        CHECK(fragmentOf(evicted).state == components::FragmentState::FadingOut);
        CHECK(fragmentOf(evicted).fadeProgress == doctest::Approx(0.5f));
        CHECK(fragmentOf(kept).state == components::FragmentState::Sleeping);

        // The fading one is counted: the other is not evicted for the same spawn. Then the spawn takes the free slot.
        run.step();
        CHECK(fragmentOf(evicted).state == components::FragmentState::Pooled);
        CHECK(fragmentOf(kept).state == components::FragmentState::Sleeping);
        CHECK(run.manager.getActiveCount() == 1);
        run.step();
        CHECK(run.manager.getActiveCount() == 2);
        CHECK(fragmentOf(evicted).fragmentIndex == 7); // the pooled entity, reused
        CHECK(fragmentOf(kept).state == components::FragmentState::Sleeping);
        run.step(5);
        CHECK(fragmentOf(kept).state == components::FragmentState::Sleeping);
        CHECK(run.manager.getActiveCount() == 2);
        CHECK(log.deletes == 0); // making room fades, it never deletes at once
    }

    TEST_CASE("VK-1849: a real overflow deletes the farthest sleeping fragments at once")
    {
        scene::EntityRegistry::getRegistry().clear<components::FragmentComponent>();
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun roomy;
        std::vector<entt::entity> fragments;
        for (uint32_t i = 0; i < 4; ++i)
            fragments.push_back(spawnAt(roomy, log, mesh, i, glm::vec3(static_cast<float>(i) * 10.0f, 0.0f, 0.0f)));

        // Another manager with room for two sees the same four fragments. From x = 30 the first two are the farthest.
        DebrisRun tight(2);
        tight.camera = glm::vec3(30.0f, 0.0f, 0.0f);
        tight.step();
        CHECK(log.deletes == 2);
        CHECK(tight.manager.getActiveCount() == 2);
        const auto& registry = scene::EntityRegistry::getRegistry();
        CHECK_FALSE(registry.valid(fragments[0]));
        CHECK_FALSE(registry.valid(fragments[1]));
        CHECK(registry.valid(fragments[2]));
        CHECK(registry.valid(fragments[3]));
    }

    TEST_CASE("a script below a piece may delete other pieces when it is deleted")
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        registry.clear<components::FragmentComponent>();
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun roomy;
        for (uint32_t i = 0; i < 6; ++i)
            spawnAt(roomy, log, mesh, i, glm::vec3(60.0f - static_cast<float>(i) * 10.0f, 0.0f, 0.0f));
        const std::vector<entt::entity> fragments = log.created; // the first is the farthest from the camera

        // The first delete takes the two next victims along.
        ::events::EventDispatcher::instance().registerCommandHandler<scn::DeleteEntityCommand>(
            [&](const scn::DeleteEntityCommand& c) -> bool
            {
                if (!isValidHandle(c.entity, registry))
                    return false;
                if (++log.deletes == 1)
                    registry.destroy(fragments.begin() + 1, fragments.begin() + 3);
                registry.destroy(fromHandle(c.entity));
                return true;
            });

        SUBCASE("the budget")
        {
            DebrisRun tight(2); // four have to go
            tight.camera = glm::vec3(0.0f);
            tight.step();
            CHECK(log.deletes == 2); // the two that went with the first have made room as well
            CHECK(std::ranges::count_if(fragments, [&registry](entt::entity e) { return registry.valid(e); }) == 2);
        }
        SUBCASE("the budget, when others wait for room")
        {
            // One of them comes at once. Then two pieces are too many, and two more fade for those that wait.
            services::DebrisConfig config = debrisConfig(5);
            config.maxSpawnsPerFrame = 1;
            DebrisRun tight(config);
            tight.camera = glm::vec3(0.0f);
            for (uint32_t i = 0; i < 3; ++i)
                queueSpawn(tight, mesh, 10 + i);
            tight.step();
            CHECK(log.deletes == 1);
            REQUIRE(registry.valid(fragments[3]));
            CHECK(fragmentOf(fragments[3]).state == components::FragmentState::FadingOut);
            CHECK(fragmentOf(fragments[4]).state == components::FragmentState::Sleeping);
            CHECK(fragmentOf(fragments[5]).state == components::FragmentState::Sleeping);
        }
        SUBCASE("Stop")
        {
            roomy.manager.reset();
            CHECK(std::ranges::none_of(fragments, [&registry](entt::entity e) { return registry.valid(e); }));
        }
    }

    TEST_CASE("VK-1952: a piece that never comes to rest fades after the limit and its lifetime")
    {
        StubLog log;
        log.asleep = false;
        DebrisStubs stubs(log);
        services::DebrisConfig config = debrisConfig();
        config.maxMovingTime = 2.0f;
        DebrisRun run(config);
        services::FragmentSpawnRequest request = fragmentRequest(fragmentMesh(), 0);

        SUBCASE("a lifetime of one second")
        {
            request.lifetime = 1.0f;
            run.manager.requestSpawn({request});
            run.step(5); // 2.5 s old
            REQUIRE(log.created.size() == 1);
            CHECK(fragmentOf(log.created[0]).state == components::FragmentState::Active);
            run.step(); // 3 s
            CHECK(fragmentOf(log.created[0]).state == components::FragmentState::FadingOut);
            CHECK(fragmentOf(log.created[0]).fadeProgress == doctest::Approx(0.5f));
            run.step();
            CHECK(fragmentOf(log.created[0]).state == components::FragmentState::Pooled);
            CHECK(run.manager.getActiveCount() == 0);
        }
        SUBCASE("a piece meant to stay does")
        {
            request.lifetime = 1.0e6f;
            run.manager.requestSpawn({request});
            run.step(40);
            REQUIRE(log.created.size() == 1);
            CHECK(fragmentOf(log.created[0]).state == components::FragmentState::Active);
        }
    }

    TEST_CASE("VK-1952: a piece that comes to rest late still gets its whole lifetime")
    {
        StubLog log;
        log.asleep = false;
        DebrisStubs stubs(log);
        services::DebrisConfig config = debrisConfig();
        config.maxMovingTime = 2.0f;
        DebrisRun run(config);
        services::FragmentSpawnRequest request = fragmentRequest(fragmentMesh(), 0);
        request.lifetime = 1.0f;
        run.manager.requestSpawn({request});
        run.step(4);
        log.asleep = true;
        run.step(); // at rest, 2.5 s old
        REQUIRE(log.created.size() == 1);
        CHECK(fragmentOf(log.created[0]).state == components::FragmentState::Sleeping);
        run.step(); // 3 s old, half a second at rest
        CHECK(fragmentOf(log.created[0]).state == components::FragmentState::Sleeping);
        run.step();
        CHECK(fragmentOf(log.created[0]).state == components::FragmentState::FadingOut);
    }

    TEST_CASE("VK-1952: moving pieces make room last")
    {
        scene::EntityRegistry::getRegistry().clear<components::FragmentComponent>();
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun run(2);
        run.camera = glm::vec3(0.0f);
        const entt::entity resting = spawnAt(run, log, mesh, 0, glm::vec3(1.0f, 0.0f, 0.0f));
        log.asleep = false;
        const entt::entity moving = spawnAt(run, log, mesh, 1, glm::vec3(100.0f, 0.0f, 0.0f));

        // The resting one goes, although the moving one is far away.
        queueSpawn(run, mesh, 7);
        run.step();
        CHECK(fragmentOf(resting).state == components::FragmentState::FadingOut);
        CHECK(fragmentOf(moving).state == components::FragmentState::Active);
        run.step(2);
        CHECK(fragmentOf(resting).fragmentIndex == 7); // pooled, then reused for the spawn that waited
        CHECK(fragmentOf(resting).state == components::FragmentState::Active);

        // Now both move, and the far one goes.
        queueSpawn(run, mesh, 8);
        run.step();
        CHECK(fragmentOf(resting).state == components::FragmentState::Active);
        CHECK(fragmentOf(moving).state == components::FragmentState::FadingOut);
    }

    TEST_CASE("VK-1952: a budget full of moving pieces still lets a new break show")
    {
        scene::EntityRegistry::getRegistry().clear<components::FragmentComponent>();
        StubLog log;
        log.asleep = false;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun run(2);
        run.camera = glm::vec3(0.0f);
        const entt::entity faraway = spawnAt(run, log, mesh, 0, glm::vec3(0.0f, -500.0f, 0.0f)); // fell out of the world
        const entt::entity close = spawnAt(run, log, mesh, 1, glm::vec3(1.0f, 0.0f, 0.0f));

        queueSpawn(run, mesh, 7);
        run.step();
        CHECK(fragmentOf(faraway).state == components::FragmentState::FadingOut);
        run.step(2);
        CHECK(fragmentOf(faraway).fragmentIndex == 7);
        CHECK(fragmentOf(faraway).state == components::FragmentState::Active);
        CHECK(fragmentOf(close).fragmentIndex == 1);
        CHECK(fragmentOf(close).state == components::FragmentState::Active);
        CHECK(run.manager.getActiveCount() == 2);
        CHECK(run.manager.getPendingSpawns().empty());
    }

    TEST_CASE("VK-1954: a collision only breaks what its filter lets through")
    {
        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        std::vector<components::DamageType> applied;
        ::events::ScopedSubscription subscription(d.subscribe<dst::DamageAppliedNotification>(
            [&applied](const dst::DamageAppliedNotification& n) { applied.push_back(n.damageType); }));

        using components::DamageType;
        const std::pair<DamageType, bool> filters[] = {{DamageType::Any, true},
                                                       {DamageType::Explosive, false},
                                                       {DamageType::Ballistic, false},
                                                       {DamageType::Melee, false},
                                                       {DamageType::Collision, true}};
        for (const auto& [filter, hurts] : filters)
        {
            CAPTURE(static_cast<int>(filter));
            applied.clear();
            const PlacedEntity crate(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
            auto& destructible = crate.makeDestructible();
            destructible.currentHealth = destructible.maxHealth = 500.0f;
            destructible.damageFilter = filter;

            phys::CollisionStartNotification collision{};
            collision.entityA = toHandle(crate.handle);
            collision.normal = glm::vec3(0.0f, 1.0f, 0.0f);
            collision.penetrationDepth = 1.0f; // 100 damage
            d.publish(collision);
            CHECK(service.getHealth(toHandle(crate.handle)) == doctest::Approx(hurts ? 400.0f : 500.0f));
            REQUIRE(applied.size() == (hurts ? 1u : 0u));
            if (hurts)
                CHECK((applied[0] == DamageType::Collision));
        }
    }

    TEST_CASE("VK-1954: a full explosion queue tells its caller and logs once")
    {
        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        const uint64_t firstSequence = nextLogSequence();
        const auto warnings = [firstSequence] { return warningsSince(firstSequence, "explosions are waiting already"); };
        const size_t once = util::engineLogsEnabled ? 1u : 0u; // a Release build drops the engine's warnings

        dst::ExplosionDamageCommand explosion;
        explosion.center = glm::vec3(1.0e6f); // far from anything another test left
        explosion.radius = 1.0f;
        const auto queued = [&](int count)
        {
            int accepted = 0;
            for (int i = 0; i < count; ++i)
                accepted += d.execute(explosion) ? 1 : 0;
            return accepted;
        };

        CHECK(queued(64) == 64);
        CHECK(warnings() == 0);
        CHECK(queued(3) == 0);
        CHECK(warnings() == once);
        CHECK(destructionState().queuedExplosions == 64);

        // Room again, but it never was empty: still the same jam.
        service.update(0.016f);
        CHECK(queued(5) == 4);
        CHECK(warnings() == once);

        for (int i = 0; i < 16; ++i)
            service.update(0.016f);
        REQUIRE(destructionState().queuedExplosions == 0);
        CHECK(queued(65) == 64);
        CHECK(warnings() == 2 * once);

        d.publish(scn::SceneClearedNotification{});
        CHECK(queued(65) == 64);
        CHECK(warnings() == 3 * once);
    }

    TEST_CASE("VK-1954: no propagation is lost")
    {
        services::DamagePropagationManager manager;
        services::PropagationRequest request;
        request.depth = 2;
        for (int i = 0; i < 200; ++i)
            manager.queuePropagation(request);
        CHECK(manager.queuedPropagations() == 200);
        request.depth = 3; // the end of a chain, as before
        manager.queuePropagation(request);
        CHECK(manager.queuedPropagations() == 200);
    }

    TEST_CASE("VK-1954: explosions and propagations take turns")
    {
        services::DamagePropagationManager manager;
        services::PropagationRequest propagation;
        propagation.epicenter = glm::vec3(1.0e6f);
        propagation.radius = 1.0f;
        services::ExplosionRequest explosion;
        explosion.center = glm::vec3(1.0e6f);
        explosion.radius = 1.0f;
        const auto queue = [&](int propagations, int explosions)
        {
            manager.reset();
            for (int i = 0; i < propagations; ++i)
                manager.queuePropagation(propagation);
            for (int i = 0; i < explosions; ++i)
                CHECK(manager.queueExplosion(explosion));
        };

        // Four per update.
        queue(8, 2);
        manager.update();
        CHECK(manager.queuedPropagations() == 6);
        CHECK(manager.queuedExplosions() == 0);
        queue(8, 1); // the turn nobody needs goes to the other
        manager.update();
        CHECK(manager.queuedPropagations() == 5);
        CHECK(manager.queuedExplosions() == 0);
        queue(1, 8);
        manager.update();
        CHECK(manager.queuedPropagations() == 0);
        CHECK(manager.queuedExplosions() == 5);
        queue(1, 1);
        manager.update();
        CHECK(manager.queuedPropagations() == 0);
        CHECK(manager.queuedExplosions() == 0);
    }

    TEST_CASE("VK-1954: numbers that name no damage type are Any")
    {
        using components::DamageType;
        const std::pair<int64_t, DamageType> numbers[] = {{-1, DamageType::Any},
                                                          {0, DamageType::Any},
                                                          {1, DamageType::Explosive},
                                                          {4, DamageType::Collision},
                                                          {5, DamageType::Any},
                                                          {300, DamageType::Any},  // 44 as a byte
                                                          {257, DamageType::Any}}; // 1 as a byte
        for (const auto& [number, type] : numbers)
        {
            CAPTURE(number);
            CHECK((components::damageTypeFrom(number) == type));
        }
    }

    TEST_CASE("VK-1849: the service measures from the last published camera position, also after a scene clear")
    {
        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();
        ::events::render::CameraPositionUpdatedNotification camera;
        {
            services::DestructionServiceImpl service;
            service.registerEventHandlers();

            scene::Entity entity("vk1849_fragment");
            const entt::entity fragment = entity.getHandle();
            log.created.push_back(fragment); // destroyed with the stubs
            entity.getComponent<components::TransformComponent>().position = glm::vec3(3.0f, 0.0f, 4.0f);
            components::FragmentComponent component;
            component.lifetime = 1.0e6f;
            entity.addComponent<components::FragmentComponent>(component);

            service.update(0.016f);
            CHECK(fragmentOf(fragment).distanceToCamera == doctest::Approx(0.0f)); // no camera yet
            camera.position = glm::vec3(3.0f, 12.0f, 4.0f);
            d.publish(camera);
            service.update(0.016f);
            CHECK(fragmentOf(fragment).distanceToCamera == doctest::Approx(12.0f));
            d.publish(scn::SceneClearedNotification{});
            service.update(0.016f);
            CHECK(fragmentOf(fragment).distanceToCamera == doctest::Approx(12.0f));
        }
        CHECK_NOTHROW(d.publish(camera)); // unsubscribed with the service
    }

    TEST_CASE("VK-1842: fragments spawn at the packed .vfmeta's centres; a missing .vfmeta is an error, logged once")
    {
        nlohmann::json fragments = nlohmann::json::array();
        fragments.push_back(nlohmann::json::object({{"centerOfMass", nlohmann::json::array({1.0f, 0.0f, 0.0f})}}));
        fragments.push_back(nlohmann::json::object({{"centerOfMass", nlohmann::json::array({0.0f, 2.0f, 0.0f})}}));
        nlohmann::json meta;
        meta["guid"] = asset::AssetGUID::generate().toString();
        meta["type"] = "Mesh";
        meta["fractureData"] = nlohmann::json::object({{"fragmentCount", 2}, {"fragments", fragments}});

        // The .vfpak holds the only copy, as in a shipped game.
        packed_game::PackedGameFolder game(L"VertexForge_VK1842_Destruction",
                                           {{"Assets/Meshes/vk1842_rock.vfMesh.vfmeta", meta.dump()}});
        REQUIRE(resource::VirtualFileSystem::instance().isArchiveMode());

        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;

        // A destructible at `position` that breaks into at most two pieces of `meshPath`.
        const auto destructibleAt = [](const std::string& meshPath, const glm::vec3& position)
        {
            scene::Entity entity("vk1842_destructible");
            entity.getComponent<components::TransformComponent>().position = position;
            components::DestructibleComponent destructible;
            destructible.fractureAssetRef = asset::AssetRef::fromGUIDAndPath(asset::AssetGUID::generate(), meshPath);
            destructible.maxFragments = 2;
            entity.addComponent<components::DestructibleComponent>(destructible);
            return toHandle(entity.getHandle());
        };
        const glm::vec3 up(0.0f, 1.0f, 0.0f);

        // Each fragment spawns at the source plus its centre.
        const glm::vec3 source(10.0f, 0.0f, 0.0f);
        service.triggerDestruction(destructibleAt("Assets/Meshes/vk1842_rock.vfMesh", source), source, up, 1.0f);
        service.update(0.016f);
        REQUIRE(log.created.size() == 2);
        REQUIRE(log.positions.size() == 2);
        CHECK(log.positions[0].x == doctest::Approx(11.0f)); // centre (1, 0, 0)
        CHECK(log.positions[0].y == doctest::Approx(0.0f));
        CHECK(log.positions[1].x == doctest::Approx(10.0f)); // centre (0, 2, 0)
        CHECK(log.positions[1].y == doctest::Approx(2.0f));

        // Two destructibles that share a fracture mesh without a .vfmeta: one error for the mesh, not one per break.
        uint64_t firstSequence = 0;
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            firstSequence = util::logSequenceCounter.load();
        }
        for (int i = 0; i < 2; ++i)
        {
            const glm::vec3 elsewhere(-10.0f, 0.0f, static_cast<float>(i));
            service.triggerDestruction(destructibleAt("Assets/Meshes/vk1842_missing.vfMesh", elsewhere), elsewhere, up,
                                       1.0f);
        }
        size_t errors = 0;
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            for (const util::LogEntry& entry : util::imguiConsoleBuffer)
            {
                if (entry.sequenceNumber >= firstSequence && entry.level == util::LogLevel::Error &&
                    entry.message.find("vk1842_missing.vfMesh") != std::string::npos)
                {
                    ++errors;
                }
            }
        }
        CHECK(errors == 1);
    }

    TEST_CASE("VK-1873: a fading fragment shrinks from its spawn scale, also when it is reused")
    {
        StubLog log;
        DebrisStubs stubs(log);
        const asset::AssetRef mesh = fragmentMesh();
        DebrisRun run;

        services::FragmentSpawnRequest request = fragmentRequest(mesh, 0);
        request.scale = glm::vec3(3.0f, 0.2f, 1.0f);
        run.manager.requestSpawn({request});
        run.step(2); // spawned, then half faded
        REQUIRE(log.scales.size() == 2);
        checkVec3(log.scales[0], glm::vec3(3.0f, 0.2f, 1.0f));
        checkVec3(log.scales[1], glm::vec3(1.5f, 0.1f, 0.5f));
        run.step(); // pooled, no transform
        REQUIRE(log.scales.size() == 2);

        request.scale = glm::vec3(-2.0f, 4.0f, 1.0f); // mirrored
        run.manager.requestSpawn({request});
        run.step(2);
        REQUIRE(log.created.size() == 1); // the pooled entity, reused
        REQUIRE(log.scales.size() == 4);
        checkVec3(log.scales[2], glm::vec3(-2.0f, 4.0f, 1.0f));
        checkVec3(log.scales[3], glm::vec3(-1.0f, 2.0f, 0.5f));
    }

    TEST_CASE("VK-1874: a parented destructible's fragments spawn at its world position, rotation and scale")
    {
        nlohmann::json fragments = nlohmann::json::array();
        fragments.push_back(nlohmann::json::object({{"centerOfMass", nlohmann::json::array({1.0f, 0.0f, 0.0f})}}));
        fragments.push_back(nlohmann::json::object({{"centerOfMass", nlohmann::json::array({0.0f, 2.0f, 0.0f})}}));
        nlohmann::json meta;
        meta["guid"] = asset::AssetGUID::generate().toString();
        meta["type"] = "Mesh";
        meta["fractureData"] = nlohmann::json::object({{"fragmentCount", 2}, {"fragments", fragments}});
        packed_game::PackedGameFolder game(L"VertexForge_VK1874_Destruction",
                                           {{"Assets/Meshes/vk1874_rock.vfMesh.vfmeta", meta.dump()}});

        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;

        glm::vec3 parentRotation(0.0f, 0.0f, 90.0f);
        glm::vec3 parentScale(2.0f);
        glm::vec3 localRotation(0.0f);
        glm::vec3 localScale(1.0f, 0.5f, 1.0f);
        glm::vec3 first, second, rotation, scale;
        SUBCASE("moved, rotated and scaled parent")
        {
            // Local (0,5,0) + centre * (1,0.5,1) = (1,5,0) and (0,6,0); doubled (2,10,0) and (0,12,0); a quarter turn
            // about Z maps (x,y) to (-y,x): (-10,2,0) and (-12,0,0); the parent adds (30,0,0).
            first = glm::vec3(20.0f, 2.0f, 0.0f);
            second = glm::vec3(18.0f, 0.0f, 0.0f);
            rotation = parentRotation;
            scale = glm::vec3(2.0f, 1.0f, 2.0f);
        }
        SUBCASE("a tiny scale still has a rotation")
        {
            parentScale = glm::vec3(0.001f); // (1,5,0) -> (-0.005, 0.001), (0,6,0) -> (-0.006, 0)
            first = glm::vec3(29.995f, 0.001f, 0.0f);
            second = glm::vec3(29.994f, 0.0f, 0.0f);
            rotation = parentRotation;
            scale = glm::vec3(0.001f, 0.0005f, 0.001f);
        }
        SUBCASE("a collapsed axis has none: the local rotation and scale stay")
        {
            parentRotation = glm::vec3(0.0f);
            parentScale = glm::vec3(1.0f, 1.0f, 0.0f);
            localRotation = glm::vec3(0.0f, 0.0f, 90.0f);
            localScale = glm::vec3(1.0f);
            first = glm::vec3(30.0f, 6.0f, 0.0f); // the turn maps the centres to (0,1,0) and (-2,0,0)
            second = glm::vec3(28.0f, 5.0f, 0.0f);
            rotation = localRotation;
            scale = localScale;
        }

        const PlacedEntity parent(glm::vec3(30.0f, 0.0f, 0.0f), parentRotation, parentScale);
        const PlacedEntity rock(glm::vec3(0.0f, 5.0f, 0.0f), localRotation, localScale, parent.handle);
        auto& destructible = rock.makeDestructible();
        destructible.fractureAssetRef =
            asset::AssetRef::fromGUIDAndPath(asset::AssetGUID::generate(), "Assets/Meshes/vk1874_rock.vfMesh");

        service.triggerDestruction(toHandle(rock.handle), glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f), 1.0f);
        service.update(0.016f);
        REQUIRE(log.positions.size() == 2);
        const glm::vec3 expected[] = {first, second};
        for (size_t i = 0; i < 2; ++i)
        {
            // Absolute: most of the expected components are zero.
            CHECK(glm::distance(log.positions[i], expected[i]) < 0.0002f);
            CHECK(glm::distance(log.rotations[i], rotation) < 0.01f);
            checkVec3(log.scales[i] / scale, glm::vec3(1.0f));
        }
    }

    TEST_CASE("VK-1874: propagation and explosions measure parented entities in world space")
    {
        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        auto& registry = scene::EntityRegistry::getRegistry();
        const glm::vec3 noRotation(0.0f);
        const glm::vec3 one(1.0f);

        // Far from anything another test left. The child is at (5000, 0, 5) in the world, (0, 0, 5) locally.
        const PlacedEntity parent(glm::vec3(5000.0f, 0.0f, 0.0f), noRotation, one);
        const PlacedEntity child(glm::vec3(0.0f, 0.0f, 5.0f), noRotation, one, parent.handle);
        child.makeDestructible();

        SUBCASE("an explosion reaches the child where it is")
        {
            registry.emplace<components::RigidBodyComponent>(child.handle);
            dst::ExplosionDamageCommand explosion;
            explosion.center = glm::vec3(5000.0f, 0.0f, 0.0f);
            explosion.radius = 10.0f;
            explosion.damage = 40.0f;
            explosion.force = 20.0f;
            explosion.upwardBias = 0.5f;
            ::events::EventDispatcher::instance().execute(explosion);
            service.update(0.016f);

            // Distance 5 of 10: half of everything.
            CHECK(service.getHealth(toHandle(child.handle)) == doctest::Approx(80.0f));
            REQUIRE(log.impulses.size() == 1);
            CHECK(log.impulses[0].first == child.handle);
            CHECK(glm::distance(log.impulses[0].second, glm::vec3(0.0f, 5.0f, 10.0f)) < 0.001f);
        }
        SUBCASE("a destroyed child propagates from its world position")
        {
            const PlacedEntity source(glm::vec3(0.0f), noRotation, one, parent.handle); // world (5000, 0, 0)
            auto& destructible = source.makeDestructible();
            destructible.fractureAssetRef = fragmentMesh();
            destructible.propagationRadius = 10.0f;
            destructible.propagationDamage = 50.0f;

            service.triggerDestruction(toHandle(source.handle), glm::vec3(5000.0f, 0.0f, 0.0f),
                                       glm::vec3(0.0f, 1.0f, 0.0f), 1.0f);
            service.update(0.016f);
            CHECK(service.getHealth(toHandle(child.handle)) == doctest::Approx(75.0f)); // 100 - 50 / 2
        }
    }

    TEST_CASE("VK-1844: the state query reports the queued pieces, then the spawned ones with their source")
    {
        scene::EntityRegistry::getRegistry().clear<components::FragmentComponent>();
        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;
        service.registerEventHandlers();

        const asset::AssetRef mesh = fragmentMesh();
        const asset::AssetRef material = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const PlacedEntity crate(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        auto& destructible = makeBreakable(crate, "Crate", mesh, 7);
        destructible.maxHealth = 80.0f;
        destructible.currentHealth = 60.0f;
        destructible.destructionThreshold = 10.0f;
        scene::EntityRegistry::getRegistry().emplace<components::MaterialComponent>(crate.handle).defaultMaterialRef =
            material;
        const services::EntityHandle source = toHandle(crate.handle);

        const auto isCrate = [source](const services::DestructibleState& d) { return d.entity == source; };
        services::DestructionStateData state = destructionState();
        const auto listed = std::find_if(state.destructibles.begin(), state.destructibles.end(), isCrate);
        REQUIRE(listed != state.destructibles.end());
        CHECK(listed->name == "Crate");
        CHECK(listed->currentHealth == doctest::Approx(60.0f));
        CHECK(listed->maxHealth == doctest::Approx(80.0f));
        CHECK(listed->destructionThreshold == doctest::Approx(10.0f));
        CHECK_FALSE(listed->isDestroyed);
        CHECK(listed->fractureAssetRef == mesh);
        CHECK(listed->maxFragments == 7);
        CHECK(state.frame == 0);
        CHECK_FALSE(state.cameraPosition.has_value());
        CHECK(state.budgets.maxActiveFragments == 500);
        CHECK(state.budgets.maxSpawnsPerFrame == 5);
        CHECK(state.budgets.maxQueuedSpawns == 200);
        CHECK(state.budgets.maxPooledFragments == 100);
        CHECK(state.budgets.maxFragmentsPerEntity == 100);
        CHECK(state.budgets.maxQueuedExplosions == 64);
        CHECK(state.budgets.fadeOutSeconds == doctest::Approx(1.5f));

        // Broken: the entity is gone, its seven pieces wait.
        breakEntity(crate.handle);
        CHECK_FALSE(scene::EntityRegistry::getRegistry().valid(crate.handle));
        state = destructionState();
        CHECK(std::find_if(state.destructibles.begin(), state.destructibles.end(), isCrate) == state.destructibles.end());
        CHECK(state.fragments.empty());
        CHECK(state.spawnQueueLength == 7);
        CHECK(state.droppedSpawns == 0);
        REQUIRE(state.queuedSources.size() == 1);
        CHECK(state.queuedSources[0].sourceEntityId == source.id);
        CHECK(state.queuedSources[0].sourceName == "Crate");
        CHECK(state.queuedSources[0].queued == 7);

        // Five spawn per update.
        service.update(0.016f);
        state = destructionState();
        CHECK(state.frame == 1);
        CHECK(state.fragments.size() == 5);
        CHECK(state.spawnQueueLength == 2);
        REQUIRE(state.queuedSources.size() == 1);
        CHECK(state.queuedSources[0].queued == 2);

        service.update(0.016f);
        state = destructionState();
        CHECK(state.spawnQueueLength == 0);
        CHECK(state.queuedSources.empty());
        REQUIRE(state.fragments.size() == 7);
        std::sort(state.fragments.begin(), state.fragments.end(),
                  [](const services::FragmentStateInfo& a, const services::FragmentStateInfo& b)
                  { return a.fragmentIndex < b.fragmentIndex; });
        for (uint32_t i = 0; i < 7; ++i)
        {
            CAPTURE(i);
            const services::FragmentStateInfo& fragment = state.fragments[i];
            CHECK(fragment.fragmentIndex == i);
            CHECK(fragment.sourceEntityId == source.id);
            CHECK(fragment.sourceName == "Crate");
            CHECK(fragment.state == components::FragmentState::Sleeping); // the stub's bodies sleep at once
            CHECK(fragment.meshRef == mesh);
            CHECK(fragment.submeshIndex == static_cast<int32_t>(i));
            CHECK(fragment.materialRef == material);
            CHECK(fragment.spawnFrame == (i < 5 ? 1u : 2u));
            CHECK(fragment.lifetime == doctest::Approx(10.0f)); // the component's default
        }

        // The light form an action reads before and after itself.
        dst::GetDestructionStateQuery light;
        light.includeDestructibles = false;
        light.includeFragments = false;
        state = ::events::EventDispatcher::instance().query(light);
        CHECK(state.destructibles.empty());
        CHECK(state.fragments.empty());
        CHECK(state.frame == 2);
    }

    TEST_CASE("VK-1967: the state leaves out the destructibles of an open prefab")
    {
        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;
        service.registerEventHandlers();

        const PlacedEntity prefab(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        scene::EntityRegistry::getRegistry().emplace<components::PreviewSandboxTagComponent>(prefab.handle);
        const PlacedEntity part(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f), prefab.handle);
        const PlacedEntity crate(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        part.makeDestructible();
        crate.makeDestructible();

        const auto listed = [destructibles = destructionState().destructibles](const PlacedEntity& placed)
        {
            return std::any_of(destructibles.begin(), destructibles.end(),
                               [&placed](const auto& entry) { return entry.entity == toHandle(placed.handle); });
        };
        CHECK(listed(crate));
        CHECK_FALSE(listed(part));
    }

    TEST_CASE("VK-1844: a reused piece reports the entity, name and material of its new source")
    {
        scene::EntityRegistry::getRegistry().clear<components::FragmentComponent>();
        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        auto& registry = scene::EntityRegistry::getRegistry();

        const asset::AssetRef mesh = fragmentMesh();
        const asset::AssetRef firstMaterial = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const asset::AssetRef secondMaterial = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const PlacedEntity first(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        const PlacedEntity second(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        makeBreakable(first, "First", mesh, 1).fragmentLifetime = 0.0f;
        makeBreakable(second, "Second", mesh, 1);
        registry.emplace<components::MaterialComponent>(first.handle).defaultMaterialRef = firstMaterial;
        registry.emplace<components::MaterialComponent>(second.handle).defaultMaterialRef = secondMaterial;

        // Spawned, then a fade of 1.5 s: 0.67 after the second update, over after the third.
        breakEntity(first.handle);
        for (int i = 0; i < 3; ++i)
            service.update(1.0f);
        services::DestructionStateData state = destructionState();
        REQUIRE(state.fragments.size() == 1);
        const services::EntityHandle piece = state.fragments[0].entity;
        CHECK(state.fragments[0].state == components::FragmentState::Pooled);
        CHECK(state.fragments[0].sourceName == "First");
        CHECK(state.fragments[0].materialRef == firstMaterial);
        CHECK(state.pooled == 1);

        breakEntity(second.handle);
        service.update(1.0f);
        state = destructionState();
        REQUIRE(state.fragments.size() == 1);
        CHECK(state.fragments[0].entity == piece);
        CHECK(state.fragments[0].state == components::FragmentState::Sleeping);
        CHECK(state.fragments[0].sourceEntityId == toHandle(second.handle).id);
        CHECK(state.fragments[0].sourceName == "Second");
        CHECK(state.fragments[0].materialRef == secondMaterial);
        CHECK(state.pooled == 0);
    }

    TEST_CASE("VK-1844: pieces lost to a full spawn queue are counted and logged until Stop or a scene clear")
    {
        scene::EntityRegistry::getRegistry().clear<components::FragmentComponent>();
        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();
        services::DestructionServiceImpl service;
        service.registerEventHandlers();

        const asset::AssetRef mesh = fragmentMesh();
        const PlacedEntity a(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        const PlacedEntity b(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        const PlacedEntity c(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        uint64_t firstSequence = 0;
        {
            std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
            firstSequence = util::logSequenceCounter.load();
        }
        for (const PlacedEntity* entity : {&a, &b, &c})
        {
            makeBreakable(*entity, "Wall", mesh, 100);
            breakEntity(entity->handle);
        }
        services::DestructionStateData state = destructionState();
        CHECK(state.spawnQueueLength == 200);
        CHECK(state.droppedSpawns == 100);
        CHECK(state.queuedSources.size() == 2);
        CHECK(service.getSourceNameCount() == 3);
        // One per break, not one per piece. A Release build keeps the engine's warnings out of the log.
        CHECK(warningsSince(firstSequence, "the spawn queue is full") == (util::engineLogsEnabled ? 1u : 0u));

        SUBCASE("Stop")
        {
            ::events::editor::EditorModeChangedNotification notification;
            notification.previousMode = services::EditorMode::Play;
            notification.currentMode = services::EditorMode::Edit;
            d.publish(notification);
        }
        SUBCASE("a scene clear")
        {
            d.publish(scn::SceneClearedNotification{});
        }
        state = destructionState();
        CHECK(state.spawnQueueLength == 0);
        CHECK(state.droppedSpawns == 0);
        CHECK(state.queuedSources.empty());
        CHECK(state.frame == 0);
        CHECK(service.getSourceNameCount() == 0);
    }

    TEST_CASE("VK-1958: a break spawns every piece of the fracture mesh, or as many as its limit")
    {
        const TempFolder folder(L"VertexForge_VK1958_Destruction");
        const std::filesystem::path meshPath = folder.path / "vk1958_rock.vfMesh";
        const auto writeMeta = [&meshPath](const std::vector<glm::vec3>& centres)
        {
            nlohmann::json fragments = nlohmann::json::array();
            for (const glm::vec3& centre : centres)
                fragments.push_back({{"centerOfMass", nlohmann::json::array({centre.x, centre.y, centre.z})}});
            nlohmann::json meta;
            meta["guid"] = asset::AssetGUID::generate().toString();
            meta["type"] = "Mesh";
            meta["fractureData"] = {{"fragmentCount", centres.size()}, {"fragments", fragments}};
            std::ofstream(meshPath.string() + ".vfmeta", std::ios::binary | std::ios::trunc) << meta.dump();
        };
        const glm::vec3 firstCentre(1.0f, 0.0f, 0.0f);
        const glm::vec3 secondCentre(0.0f, 2.0f, 0.0f);
        writeMeta({firstCentre, secondCentre});

        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        const asset::AssetRef mesh = asset::AssetRef::fromGUIDAndPath(asset::AssetGUID::generate(), meshPath.string());
        const uint64_t firstSequence = nextLogSequence();
        // Returns how many pieces it queues.
        const auto breakRock = [&](uint32_t maxFragments)
        {
            const PlacedEntity rock(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
            makeBreakable(rock, "Rock", mesh, maxFragments).fragmentMassTotal = 3.0f;
            dst::TriggerDestructionCommand command;
            command.entity = toHandle(rock.handle);
            command.impactDirection = glm::vec3(0.0f, 1.0f, 0.0f);
            command.force = 1.0f;
            const uint32_t before = destructionState().spawnQueueLength;
            d.execute(command);
            return destructionState().spawnQueueLength - before;
        };

        CHECK(breakRock(0) == 2);
        CHECK(breakRock(1) == 1);
        CHECK(breakRock(5) == 2);

        // All five spawn in one update. The pieces of a break share its 3 kg, and two of them fly opposite ways.
        service.update(0.016f);
        std::vector<BodyCommand> bodies;
        for (const BodyCommand& command : log.bodyCommands)
        {
            if (command.add)
                bodies.push_back(command);
        }
        REQUIRE(bodies.size() == 5);
        REQUIRE(log.positions.size() == 5);
        REQUIRE(log.impulses.size() == 5);
        for (size_t i = 0; i < 5; ++i)
        {
            CAPTURE(i);
            const bool isFirst = i != 1 && i != 4; // pieces 0 1, 0, 0 1
            CHECK(bodies[i].commandSubmesh == (isFirst ? 0 : 1));
            CHECK(bodies[i].commandMass == doctest::Approx(i == 2 ? 3.0f : 1.5f));
            checkVec3(log.positions[i], isFirst ? firstCentre : secondCentre);
            checkVec3(log.impulses[i].second, glm::vec3(isFirst ? 0.3f : -0.3f, 1.2f, 0.0f));
        }

        // A Reimport gives the mesh a third piece. What was read stays until a mesh is reloaded.
        writeMeta({firstCentre, secondCentre, glm::vec3(0.0f, 0.0f, 3.0f)});
        CHECK(breakRock(0) == 2);
        ::events::lifecycle::AssetReloadedNotification reloaded;
        reloaded.path = meshPath.string();
        reloaded.type = resource::AssetType::Texture;
        d.publish(reloaded);
        CHECK(breakRock(0) == 2);
        reloaded.type = resource::AssetType::Mesh;
        d.publish(reloaded);
        CHECK(breakRock(0) == 3);
        CHECK(breakRock(2) == 2);
        CHECK(warningsSince(firstSequence, "vk1958_rock") == 0);
    }

    TEST_CASE("VK-1844: damage reads the Destructible again after its notification")
    {
        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        const PlacedEntity target(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        makeBreakable(target, "Target", fragmentMesh(), 1);
        // The last of the pool, so removing the target's Destructible moves this one, without health, into its place.
        const PlacedEntity other(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        other.makeDestructible().currentHealth = 0.0f;

        int breaks = 0;
        ::events::ScopedSubscription breakSubscription(d.subscribe<dst::DestructionTriggeredNotification>(
            [&breaks](const dst::DestructionTriggeredNotification&) { ++breaks; }));
        std::vector<float> remaining;
        const auto damageTarget = [&](float amount, const auto& react)
        {
            ::events::ScopedSubscription subscription(d.subscribe<dst::DamageAppliedNotification>(
                [&](const dst::DamageAppliedNotification& n)
                {
                    remaining.push_back(n.remainingHealth);
                    react();
                }));
            dst::ApplyDamageCommand damage;
            damage.entity = toHandle(target.handle);
            damage.amount = amount;
            d.execute(damage);
        };

        SUBCASE("a subscriber removes it")
        {
            damageTarget(100.0f, [&] { registry.remove<components::DestructibleComponent>(target.handle); });
            CHECK(registry.valid(target.handle));
            CHECK(breaks == 0);
        }
        SUBCASE("a subscriber deletes the entity")
        {
            damageTarget(100.0f, [&] { registry.destroy(target.handle); });
            CHECK(breaks == 0);
        }
        SUBCASE("a subscriber replaces it by a sound one")
        {
            damageTarget(100.0f,
                         [&]
                         {
                             registry.remove<components::DestructibleComponent>(target.handle);
                             target.makeDestructible();
                         });
            CHECK(registry.valid(target.handle));
            CHECK(service.getHealth(toHandle(target.handle)) == doctest::Approx(100.0f));
            CHECK(breaks == 0); // the old reference read the other entity's health, 0
        }
        SUBCASE("nobody touches it")
        {
            damageTarget(100.0f, [] {});
            CHECK_FALSE(registry.valid(target.handle));
            CHECK(breaks == 1);
        }
        REQUIRE(remaining.size() == 1);
        CHECK(remaining[0] == doctest::Approx(0.0f));
        CHECK(destructionState().spawnQueueLength == static_cast<uint32_t>(breaks));
        CHECK(registry.valid(other.handle));
    }

    TEST_CASE("VK-1844: the names of broken entities are forgotten once no piece refers to them")
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        registry.clear<components::FragmentComponent>();
        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        const asset::AssetRef mesh = fragmentMesh();

        size_t most = 0;
        for (int i = 0; i < 300; ++i)
        {
            const PlacedEntity entity(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
            makeBreakable(entity, i == 0 ? "Kept" : "Gone", mesh, 1);
            breakEntity(entity.handle);
            most = std::max(most, service.getSourceNameCount());
            service.update(0.016f);
            REQUIRE(log.created.size() == static_cast<size_t>(i) + 1);
            if (i > 0)
                registry.destroy(log.created.back());
        }
        CHECK(most == 256);
        // The 257th break drops the 255 names without a piece and keeps the first; 1 + 44 follow (257 to 300).
        CHECK(service.getSourceNameCount() == 45);
        const services::DestructionStateData state = destructionState();
        REQUIRE(state.fragments.size() == 1);
        CHECK(state.fragments[0].sourceName == "Kept");
    }

    TEST_CASE("VK-1844: an entity without a fracture mesh breaks without pieces")
    {
        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        const glm::vec3 origin(7000.0f, 0.0f, 0.0f); // far from anything another test left
        const PlacedEntity barrel(origin, glm::vec3(0.0f), glm::vec3(1.0f));
        auto& destructible = makeBreakable(barrel, "Barrel", asset::AssetRef{}, 6);
        destructible.propagationRadius = 10.0f;
        destructible.propagationDamage = 40.0f;
        const PlacedEntity neighbour(origin + glm::vec3(5.0f, 0.0f, 0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        neighbour.makeDestructible();

        std::vector<services::EntityHandle> broken;
        ::events::ScopedSubscription subscription(d.subscribe<dst::DestructionTriggeredNotification>(
            [&broken](const dst::DestructionTriggeredNotification& n) { broken.push_back(n.entity); }));

        dst::ApplyDamageCommand damage;
        damage.entity = toHandle(barrel.handle);
        damage.amount = 100.0f;
        d.execute(damage);
        CHECK_FALSE(scene::EntityRegistry::getRegistry().valid(barrel.handle));
        REQUIRE(broken.size() == 1);
        CHECK(broken[0] == toHandle(barrel.handle));
        CHECK(destructionState().spawnQueueLength == 0);

        service.update(0.016f);
        CHECK(log.created.empty());
        CHECK(service.getHealth(toHandle(neighbour.handle)) == doctest::Approx(80.0f)); // half of 40 at half the radius
    }

    TEST_CASE("VK-1844: an explosion acts fully on what stands exactly at its centre")
    {
        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        const glm::vec3 centre(8000.0f, 0.0f, 0.0f);
        const PlacedEntity target(centre, glm::vec3(0.0f), glm::vec3(1.0f));
        target.makeDestructible();
        scene::EntityRegistry::getRegistry().emplace<components::RigidBodyComponent>(target.handle);

        dst::ExplosionDamageCommand explosion;
        explosion.center = centre;
        explosion.radius = 5.0f;
        explosion.damage = 40.0f;
        explosion.force = 20.0f;
        explosion.upwardBias = 0.5f;
        ::events::EventDispatcher::instance().execute(explosion);
        CHECK(destructionState().queuedExplosions == 1);
        service.update(0.016f);
        CHECK(destructionState().queuedExplosions == 0);

        CHECK(service.getHealth(toHandle(target.handle)) == doctest::Approx(60.0f));
        REQUIRE(log.impulses.size() == 1);
        checkVec3(log.impulses[0].second, glm::vec3(0.0f, 30.0f, 0.0f)); // up: 20, and 20 * 0.5
    }

    TEST_CASE("VK-1844: an explosion that deletes entities as it goes still reaches the others")
    {
        StubLog log;
        DebrisStubs stubs(log);
        auto& d = ::events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        const glm::vec3 centre(9000.0f, 0.0f, 0.0f);
        const PlacedEntity a(centre, glm::vec3(0.0f), glm::vec3(1.0f));
        const PlacedEntity b(centre + glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        const PlacedEntity c(centre + glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        const PlacedEntity e(centre + glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        const std::vector<entt::entity> all{a.handle, b.handle, c.handle, e.handle};
        for (const PlacedEntity* entity : {&a, &b, &c, &e})
            entity->makeDestructible();

        // The first break takes another entity with it, as the delete of a parent takes its children.
        int breaks = 0;
        ::events::ScopedSubscription subscription(d.subscribe<dst::DestructionTriggeredNotification>(
            [&](const dst::DestructionTriggeredNotification&)
            {
                if (++breaks > 1)
                    return;
                for (const entt::entity entity : all)
                {
                    if (registry.valid(entity))
                    {
                        registry.destroy(entity);
                        break;
                    }
                }
            }));

        dst::ExplosionDamageCommand explosion;
        explosion.center = centre;
        explosion.radius = 10.0f;
        explosion.damage = 1000.0f;
        d.execute(explosion);
        service.update(0.016f);
        CHECK(breaks == 3);
        for (const entt::entity entity : all)
            CHECK_FALSE(registry.valid(entity));
    }

    TEST_CASE("VK-1844: the pieces of an entity with submesh materials only draw with one of them")
    {
        StubLog log;
        DebrisStubs stubs(log);
        services::DestructionServiceImpl service;
        service.registerEventHandlers();
        const asset::AssetRef planks = asset::AssetRef::fromGUID(asset::AssetGUID::generate());
        const PlacedEntity crate(glm::vec3(0.0f), glm::vec3(0.0f), glm::vec3(1.0f));
        makeBreakable(crate, "Crate", fragmentMesh(), 1);
        auto& material = scene::EntityRegistry::getRegistry().emplace<components::MaterialComponent>(crate.handle);
        material.subMeshMaterials["a_empty"] = asset::AssetRef{};
        material.subMeshMaterials["planks"] = planks;

        breakEntity(crate.handle);
        service.update(0.016f);
        REQUIRE(log.created.size() == 1);
        CHECK(lastMaterialOf(log, log.created[0]) == planks);
    }
}
