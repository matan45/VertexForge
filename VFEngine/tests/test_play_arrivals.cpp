#include <doctest.h>

#include "test_fake_physics_provider.hpp"
#include "test_scene_ownership_fixture.hpp"

#include "asset/AssetRef.hpp"
#include "components/ControllerComponents.hpp"
#include "components/PhysicsAnimationComponent.hpp"
#include "events/animation/AnimationSnapshotEvents.hpp"
#include "events/scripting/ScriptingEvents.hpp"
#include "events/vfx/VFXSequenceRuntimeEvents.hpp"
#include "events/scene/SceneManagementEvents.hpp"
#include "impl/ai/BehaviorTreePlayModeHandler.hpp"
#include "impl/common/PlayArrivals.hpp"
#include "impl/lifecycle/AssetLifecycleServiceImpl.hpp"
#include "impl/physics/PhysicsPlayModeHandler.hpp"
#include "impl/physics/PhysicsServiceImpl.hpp"
#include "impl/vfx/VFXSequencePlayModeHandler.hpp"
#include "providers/ai/IBehaviorTreeProvider.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "resource/EndianUtils.hpp"
#include "resource/MeshStreamHandle.hpp"
#include "types/ProceduralMeshWriter.hpp"

#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// VK-1950: Play unloads the entities of the saved sectors, and they stream in again as new ones. What a system starts
// for an entity when Play starts (a behavior tree, a vehicle, a ragdoll, a character controller, an autoplay sequence)
// it has to start for them too, once, and end when they go. The real handlers and world service, with fake providers.

using namespace world_test;
using world::SectorState;

namespace
{
    namespace bt = behaviortree;
    const glm::vec3 farAway(-5000.0f, 0.0f, 0.0f);

    // Every tree has one blackboard key, "target", for an entity.
    struct FakeTreeProvider : services::IBehaviorTreeProvider
    {
        std::unordered_map<uint64_t, std::string> attached;
        std::unordered_map<uint64_t, int> made;
        std::unordered_map<uint64_t, bt::BlackboardValue> targets;
        std::shared_ptr<bt::BehaviorTreeData> tree = std::make_shared<bt::BehaviorTreeData>();

        FakeTreeProvider()
        {
            tree->graph.blackboardKeys = {
                {"target", bt::BlackboardValueType::Entity, services::EntityHandle::invalid()}};
        }

        services::EntityHandle targetOf(services::EntityHandle entity) const
        {
            return std::get<services::EntityHandle>(targets.at(entity.id));
        }

        bool attachTree(services::EntityHandle entity, const std::string& treePath) override
        {
            attached[entity.id] = treePath;
            targets[entity.id] = services::EntityHandle::invalid();
            ++made[entity.id];
            return true;
        }
        void detachTree(services::EntityHandle entity) override { attached.erase(entity.id); }
        void setEnabled(services::EntityHandle, bool) override {}
        bool hasTree(services::EntityHandle entity) const override { return attached.contains(entity.id); }
        std::string getTreePath(services::EntityHandle entity) const override
        {
            return hasTree(entity) ? attached.at(entity.id) : std::string{};
        }
        std::vector<services::EntityHandle> getAttachedEntities() const override
        {
            std::vector<services::EntityHandle> entities;
            for (const auto& [id, path] : attached)
                entities.push_back(services::EntityHandle{id});
            return entities;
        }
        bool isEnabled(services::EntityHandle entity) const override { return hasTree(entity); }
        std::string getStatus(services::EntityHandle) const override { return {}; }
        void updateAll(float) override {}
        void stopAll() override {}
        void reloadAsset(const std::string&) override {}
        void setBlackboardValue(services::EntityHandle entity, const std::string&,
                                const bt::BlackboardValue& value) override
        {
            targets[entity.id] = value;
        }
        bt::BlackboardValue getBlackboardValue(services::EntityHandle entity, const std::string&) override
        {
            return targets.at(entity.id);
        }
        bt::BTRuntimeState getRuntimeState(services::EntityHandle entity) const override
        {
            bt::BTRuntimeState state;
            state.attached = hasTree(entity);
            state.tree = tree;
            return state;
        }
        bool hasBlackboardKey(services::EntityHandle, const std::string&) const override { return false; }
        void setDynamicSubtree(services::EntityHandle, const std::string&, const std::string&) override {}
        void setDebugTarget(services::EntityHandle) override {}
        bt::BTRuntimeSnapshot getRuntimeSnapshot(services::EntityHandle) const override { return {}; }
        void setDebugPaused(bool) override {}
        void stepDebug() override {}
        void setBreakpoints(services::EntityHandle, const std::vector<uint32_t>&) override {}
    };

    // The systems that start something for an entity, as the Editor and the Runtime own them.
    struct PlaySystems
    {
        FakeTreeProvider treeProvider;
        physics_test::FakePhysicsProvider physics;
        services::PhysicsServiceImpl physicsService{&physics};
        services::PhysicsPlayModeHandler bodies{&physics};
        services::BehaviorTreePlayModeHandler trees{&treeProvider};
        services::VFXSequencePlayModeHandler sequences;
        std::unordered_map<services::VFXComboInstanceId, uint64_t> combos; // playing, with their entity
        std::unordered_map<uint64_t, int> combosMade;
        services::VFXComboInstanceId nextCombo = 1;

        void subscribe()
        {
            bodies.subscribeToEvents();
            trees.subscribeToEvents();
            sequences.subscribeToEvents();
        }

        void registerHandlers()
        {
            namespace vs = services::events::vfxsequence;
            physicsService.registerEventHandlers();
            auto& d = events::EventDispatcher::instance();
            d.registerCommandHandler<vs::CreateVFXComboInstanceCommand>(
                [this](const vs::CreateVFXComboInstanceCommand& command)
                {
                    combos[nextCombo] = command.entityId;
                    ++combosMade[command.entityId];
                    return nextCombo++;
                });
            d.registerCommandHandler<vs::DestroyVFXComboInstanceCommand>(
                [this](const vs::DestroyVFXComboInstanceCommand& command) { combos.erase(command.comboId); });
            test_scene_stubs::stubCommand<vs::PlayVFXComboInstanceCommand>();
            test_scene_stubs::stubCommand<vs::UpdateVFXSequenceRuntimeCommand>();
            namespace snapshot = events::animation::snapshot;
            d.registerQueryHandler<snapshot::CaptureAnimationSnapshotQuery>(
                [](const snapshot::CaptureAnimationSnapshotQuery&) { return std::nullopt; });
        }

        void frame()
        {
            trees.update(); // in the stage of the world service
            bodies.kickUpdate(0.016f);
            sequences.update(0.016f);
        }

        void checkNothingRuns() const
        {
            CHECK(treeProvider.attached.empty());
            CHECK(physics.vehicles.live.empty());
            CHECK(physics.ragdolls.live.empty());
            CHECK(physics.characters.live.empty());
            CHECK(combos.empty());
        }
    };

    // A mesh file with a skeleton of one bone: a static one whose last block is replaced.
    void writeSkinnedMesh(const std::string& path)
    {
        types::ProceduralSubmesh submesh;
        submesh.name = "body";
        for (auto& lod : submesh.lods)
        {
            lod.vertices.resize(3);
            lod.vertices[1].position = glm::vec3(1.0f, 0.0f, 0.0f);
            lod.vertices[2].position = glm::vec3(0.0f, 1.0f, 0.0f);
            lod.indices = {0, 1, 2};
        }
        REQUIRE(types::ProceduralMeshWriter::write(path, {submesh}).success);

        std::streamoff skeletonStart = 0;
        {
            const auto stream = resource::MeshStreamResource::openStream(path);
            REQUIRE(stream != nullptr);
            skeletonStart = stream->getHeader().skeletonDataOffset;
        }
        fs::resize_file(path, static_cast<std::uintmax_t>(skeletonStart));

        std::ofstream file(path, std::ios::binary | std::ios::app);
        const std::string bone = "Hip";
        resource::endian::writeLE<uint8_t>(file, 1); // it is skinned
        resource::endian::writeLE<uint32_t>(file, 1);
        resource::endian::writeLE<uint32_t>(file, static_cast<uint32_t>(bone.size()));
        file.write(bone.data(), static_cast<std::streamsize>(bone.size()));
        resource::endian::writeLE<int32_t>(file, -1);
        const glm::mat4 identity(1.0f);
        for (int matrix = 0; matrix < 4; ++matrix) // offset, before the bone, inverse bind pose, inverse root
        {
            for (int i = 0; i < 16; ++i)
                resource::endian::writeLE<float>(file, glm::value_ptr(identity)[i]);
        }
    }

    // A vehicle with a tree and a ragdoll. Below it a driver with a tree and a character controller, and below the
    // driver a sequence that plays by itself.
    struct Unit
    {
        uint64_t root = 0;
        uint64_t driver = 0;
        uint64_t effect = 0;
    };

    struct ArrivalFixture : OwnershipFixture
    {
        PlaySystems& systems;

        ArrivalFixture(const char* directory, PlaySystems& systems, bool beforeWorldService = true)
            : OwnershipFixture(prepared(directory, systems, beforeWorldService)), systems(systems)
        {
            if (!beforeWorldService)
                systems.subscribe();
            systems.registerHandlers();
            writeSkinnedMesh(file("Unit.vfMesh"));
        }

        static const char* prepared(const char* directory, PlaySystems& systems, bool beforeWorldService)
        {
            if (beforeWorldService)
                subscribeBeforeServices = [&systems] { systems.subscribe(); };
            return directory;
        }

        std::string file(const char* name) const { return (project / name).string(); }
        asset::AssetRef ref(const char* name) const { return asset::AssetRef::fromPath(file(name)); }

        void addTree(services::EntityHandle entity)
        {
            auto& tree = registry().emplace<components::BehaviorTreeComponent>(raw(entity));
            tree.behaviorTreeRef = ref("Unit.vfBehaviorTree");
        }

        Unit createUnit(const glm::vec3& position)
        {
            const auto root = createEntity("Unit", position);
            const auto driver = createEntity("Driver", glm::vec3(0.0f, 1.0f, 0.0f), root);
            const auto effect = createEntity("Effect", glm::vec3(0.0f), driver);
            addTree(root);
            registry().emplace<components::RigidBodyComponent>(raw(root));
            registry().emplace<components::ColliderComponent>(raw(root));
            registry().emplace<components::VehicleComponent>(raw(root));
            registry().emplace<components::PhysicsAnimationComponent>(raw(root));
            auto& mesh = registry().emplace<components::MeshComponent>(raw(root));
            mesh.meshRef = ref("Unit.vfMesh");
            mesh.animatorRef = ref("Unit.vfAnimator");

            addTree(driver);
            registry().emplace<components::ControllerComponent>(raw(driver));
            registry().emplace<components::ColliderComponent>(raw(driver));

            auto& sequence = registry().emplace<components::VFXSequenceComponent>(raw(effect));
            sequence.sequenceRef = ref("Unit.vfVFXSequence");
            sequence.autoPlay = true;
            return {uuidOf(root), uuidOf(driver), uuidOf(effect)};
        }

        static services::EntityHandle firstChild(services::EntityHandle entity)
        {
            return services::internal::toHandle(scene::Entity(raw(entity)).getChildren().at(0).getHandle());
        }

        static Unit unitOf(services::EntityHandle root)
        {
            const auto driver = firstChild(root);
            return {uuidOf(root), uuidOf(driver), uuidOf(firstChild(driver))};
        }

        // More than a frame spawns. Each has a tree that targets another one of them.
        std::vector<uint64_t> createGuards()
        {
            constexpr size_t count = 20;
            REQUIRE(static_cast<size_t>(world::SectorStreamingConfig{}.maxEntitiesPerFrame) < count);
            std::vector<uint64_t> guards;
            for (size_t i = 0; i < count; ++i)
            {
                const auto entity = createEntity("Guard", homePosition);
                addTree(entity);
                guards.push_back(uuidOf(entity));
            }
            for (size_t i = 0; i < count; ++i)
                setTarget(guards[i], guards[count - 1 - i]);
            return guards;
        }

        void setTarget(uint64_t owner, uint64_t target) const
        {
            registry().get<components::BehaviorTreeComponent>(raw(live(owner))).initialValues = {
                {"target", bt::BlackboardEntityRef{target, {}}}};
        }

        static size_t countAlive(const std::vector<uint64_t>& uuids)
        {
            return static_cast<size_t>(std::ranges::count_if(uuids, [](uint64_t uuid) { return alive(uuid); }));
        }

        static void announcePrefab(services::EntityHandle root)
        {
            events::scene::PrefabInstantiatedNotification prefab;
            prefab.rootEntity = root;
            events::EventDispatcher::instance().publish(prefab);
        }

        void frames(int count)
        {
            for (int i = 0; i < count; ++i)
            {
                worldService.update();
                systems.frame();
            }
        }

        // Also waits for the notifications that follow the last entity.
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

        // Each part of the unit runs, on the entities that are alive now, and was started once.
        void checkRuns(const Unit& unit, size_t units = 1) const
        {
            const auto root = live(unit.root);
            const auto driver = live(unit.driver);
            const auto effect = live(unit.effect);
            CHECK(systems.treeProvider.attached.size() == 2 * units);
            CHECK(systems.treeProvider.hasTree(root));
            CHECK(systems.treeProvider.made[root.id] == 1);
            CHECK(systems.treeProvider.hasTree(driver));
            CHECK(systems.treeProvider.made[driver.id] == 1);
            CHECK(systems.physics.hasVehicle(root));
            CHECK(systems.physics.vehicles.timesMade(root) == 1);
            CHECK(systems.physics.hasPhysicsAnimation(root));
            CHECK(systems.physics.ragdolls.timesMade(root) == 1);
            CHECK(systems.physics.hasCharacterController(driver));
            CHECK(systems.physics.characters.timesMade(driver) == 1);
            CHECK(systems.combos.size() == units);
            CHECK(systems.combosMade[effect.id] == 1);
        }

        void checkNotStarted(const Unit& unit) const
        {
            systems.checkNothingRuns();
            CHECK_FALSE(systems.treeProvider.made.contains(live(unit.root).id));
            CHECK(systems.physics.vehicles.timesMade(live(unit.root)) == 0);
            CHECK(systems.physics.ragdolls.timesMade(live(unit.root)) == 0);
            CHECK(systems.physics.characters.timesMade(live(unit.driver)) == 0);
            CHECK_FALSE(systems.combosMade.contains(live(unit.effect).id));
        }

        void setActive(uint64_t uuid, bool active) const
        {
            registry().get<components::NameComponent>(raw(live(uuid))).isActive = active;
        }
    };

    int filterCalls = 0;

    bool hasSequence(const entt::registry& registry, entt::entity entity)
    {
        ++filterCalls;
        return registry.all_of<components::VFXSequenceComponent>(entity);
    }
}

TEST_SUITE("PlayArrivals")
{
    TEST_CASE("VK-1950: a streamed unit starts like one of the scene, and ends when its sector goes")
    {
        bool beforeWorldService = true;
        SUBCASE("the systems hear of Play before the world service, as in the Editor") {}
        SUBCASE("after it") { beforeWorldService = false; }

        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_Arrivals", systems, beforeWorldService);
        f.createWorld();
        const Unit unit = f.createUnit(homePosition);
        REQUIRE(f.save());

        f.lookFrom(homePosition);
        f.play();
        REQUIRE_FALSE(f.alive(unit.root)); // Play reads it from its file
        systems.checkNothingRuns();

        f.framesUntil([&] { return f.alive(unit.root); });
        f.checkRuns(unit);
        CHECK(systems.treeProvider.made.size() == 2); // none for the entities that Play took out
        CHECK(systems.physics.ragdolls.made.size() == 1);
        CHECK(systems.combosMade.size() == 1);

        f.lookFrom(farAway);
        f.framesUntil([&] { return !f.alive(unit.root); });
        systems.checkNothingRuns();
        CHECK(systems.physics.bodies.live.empty());

        f.lookFrom(homePosition);
        f.framesUntil([&] { return f.alive(unit.root); });
        f.checkRuns(unit);

        f.stop();
        systems.checkNothingRuns();
        f.frames(3);
        systems.checkNothingRuns(); // nothing starts in Edit mode
    }

    TEST_CASE("VK-1950: in the Runtime Play is announced first, and the world arrives after it")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsRuntime", systems, false);
        f.createWorld();
        const Unit unit = f.createUnit(homePosition);
        REQUIRE(f.save());
        REQUIRE(f.persistence.newScene());
        REQUIRE_FALSE(f.alive(unit.root));

        f.setMode(services::EditorMode::Edit, services::EditorMode::Play);
        f.lookFrom(homePosition);
        f.open(f.scenePath());
        f.framesUntil([&] { return f.alive(unit.root); });
        f.checkRuns(unit);
    }

    TEST_CASE("VK-1950: a unit that outlives its sector does not start again when the sector is back")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsDynamic", systems);
        f.createWorld();
        const Unit unit = f.createUnit(homePosition);
        f.setDynamic(f.live(unit.root));
        REQUIRE(f.save());

        f.lookFrom(homePosition);
        f.play();
        f.framesUntil([&] { return f.alive(unit.root); });
        const auto root = f.live(unit.root);
        f.checkRuns(unit);

        f.lookFrom(farAway);
        f.framesUntil([&] { return f.stateOf(home) == SectorState::Unloaded; });
        f.checkRuns(unit);
        f.lookFrom(homePosition);
        f.framesUntil([&] { return f.isLoaded(home); });
        REQUIRE(f.live(unit.root) == root);
        f.checkRuns(unit);
    }

    TEST_CASE("VK-1950: a unit that was alive when Play started does not start again")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsResident", systems);
        f.createWorld();
        REQUIRE(f.save());
        const Unit unit = f.createUnit(homePosition); // not saved, so its sector stays through Play
        f.frames(2);
        const auto before = f.live(unit.root);

        int sectorLoads = 0;
        events::ScopedSubscription loads(events::EventDispatcher::instance().subscribe<we::SectorLoadedNotification>(
            [&](const we::SectorLoadedNotification&) { ++sectorLoads; }));
        f.lookFrom(homePosition);
        f.play();
        f.frames(5);
        REQUIRE(f.live(unit.root) == before);
        CHECK(sectorLoads > 0); // Play announces the sector all the same
        f.checkRuns(unit);
    }

    TEST_CASE("VK-1968: a switched-off unit starts when it is switched on, and only once")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsOff", systems);
        f.createWorld();
        const Unit unit = f.createUnit(homePosition);
        f.setActive(unit.root, false);
        REQUIRE(f.save());

        f.lookFrom(homePosition);
        f.play();
        f.framesUntil([&] { return f.alive(unit.root); });
        f.checkNotStarted(unit);

        // Below the root everything is on: its parent holds it back.
        f.setActive(unit.root, true);
        f.frames(2);
        f.checkRuns(unit);

        f.setActive(unit.root, false);
        f.frames(2);
        f.setActive(unit.root, true);
        f.frames(2);
        f.checkRuns(unit);
    }

    TEST_CASE("VK-1967: an open prefab does not start")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsSandbox", systems);
        const Unit open = f.createUnit(homePosition);
        f.registry().emplace<components::PreviewSandboxTagComponent>(f.raw(f.live(open.root)));
        f.play();
        f.frames(2);
        f.checkNotStarted(open);

        const Unit opened = f.createUnit(originPosition);
        f.announcePrefab(f.live(opened.root));
        f.registry().emplace<components::PreviewSandboxTagComponent>(f.raw(f.live(opened.root))); // tagged after it
        f.frames(2);
        f.checkNotStarted(opened);
    }

    TEST_CASE("VK-1950: what is spawned in Play starts once, and keeps the tree its script gave it")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsSpawned", systems);
        f.play();
        const Unit unit = f.createUnit(homePosition);
        const auto root = f.live(unit.root);
        systems.physics.addRigidBody(root, {}, {}); // a prefab's body is its script's business
        f.announcePrefab(root);
        systems.checkNothingRuns();

        SUBCASE("once")
        {
            f.frames(1);
            f.checkRuns(unit);
            f.announcePrefab(root);
            f.frames(2);
            f.checkRuns(unit);
        }
        SUBCASE("the script was first")
        {
            systems.treeProvider.attachTree(root, "script.vfBehaviorTree");
            systems.physics.createVehicle(root, {});
            f.frames(2);
            CHECK(systems.treeProvider.getTreePath(root) == "script.vfBehaviorTree");
            f.checkRuns(unit);
            f.stop();
            systems.checkNothingRuns();
        }
    }

    TEST_CASE("VK-1950: a copy, a paste and a restored unit start once, and the original does not start again")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsCopied", systems);
        const Unit original = f.createUnit(homePosition);
        f.play();
        f.frames(1);
        events::scene::CopyEntityToJsonQuery query;
        query.entity = f.live(original.root);
        const std::string json = f.dispatcher().query(query);

        services::EntityHandle copy;
        size_t units = 2;
        SUBCASE("copy")
        {
            events::scene::DuplicateEntityCommand duplicate;
            duplicate.entity = f.live(original.root);
            copy = f.dispatcher().execute(duplicate);
        }
        SUBCASE("paste") { copy = f.instantiate(json); }
        SUBCASE("undo of a delete")
        {
            REQUIRE(f.deleteEntity(f.live(original.root)));
            f.frames(1);
            systems.checkNothingRuns();
            events::scene::InstantiateEntityFromJsonCommand restore;
            restore.jsonText = json;
            restore.restoresDeleted = true;
            copy = f.dispatcher().execute(restore).value();
            units = 1;
        }
        systems.physics.addRigidBody(copy, {}, {}); // its body is its script's business
        f.frames(3);
        f.checkRuns(f.unitOf(copy), units);
        f.checkRuns(original, units);

        f.stop();
        systems.checkNothingRuns();
    }

    TEST_CASE("VK-1950: the units of an additive scene start with it and end with it")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsAdditive", systems);
        f.createUnit(homePosition);
        REQUIRE(f.persistence.saveScene(f.scenePath("Part.vfScene")));
        REQUIRE(f.persistence.newScene());

        f.play();
        f.frames(1);
        events::scene::LoadSceneAdditiveCommand load;
        load.scenePath = f.scenePath("Part.vfScene");
        load.sceneName = "Part";
        events::scene::UnloadAdditiveSceneCommand unload;
        unload.sceneName = "Part";
        for (int i = 0; i < 2; ++i)
        {
            REQUIRE(f.dispatcher().execute(load));
            f.persistence.update();
            const auto containers = f.registry().view<components::AdditiveSceneComponent>();
            REQUIRE(containers.size() == 1);
            const Unit unit = f.unitOf(f.firstChild(services::internal::toHandle(containers.front())));
            f.frames(3);
            f.checkRuns(unit);
            CHECK(systems.physics.bodies.timesMade(f.live(unit.root)) == 1);

            REQUIRE(f.dispatcher().execute(unload));
            REQUIRE_FALSE(f.alive(unit.root));
            f.frames(1);
            systems.checkNothingRuns();
            CHECK(systems.physics.bodies.live.empty());
        }
    }

    // A node of a tree may delete the entity of its own tree: the tree is ticking then.
    TEST_CASE("VK-1950: the tree of a deleted entity goes in the next update, not in the delete")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsDeleted", systems);
        const Unit unit = f.createUnit(homePosition);
        f.play();
        f.frames(1);
        f.checkRuns(unit);
        const auto root = f.live(unit.root);

        REQUIRE(f.deleteEntity(root));
        CHECK(systems.treeProvider.hasTree(root));
        CHECK(systems.physics.vehicles.live.empty());
        CHECK(systems.physics.characters.live.empty());
        f.frames(1);
        systems.checkNothingRuns();
    }

    TEST_CASE("VK-1950: a scene that is loaded in Play replaces what the last one started")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsScene", systems);
        const Unit second = f.createUnit(originPosition);
        const uint64_t floor = f.uuidOf(f.createEntity("Floor", glm::vec3(0.0f)));
        f.registry().emplace<components::ColliderComponent>(f.raw(f.live(floor)));
        REQUIRE(f.persistence.saveScene(f.scenePath("Second.vfScene")));
        REQUIRE(f.persistence.newScene());
        const Unit first = f.createUnit(homePosition);

        f.play();
        f.frames(1);
        f.checkRuns(first);
        const auto firstRoot = f.live(first.root);

        f.open(f.scenePath("Second.vfScene"));
        REQUIRE_FALSE(f.alive(first.root));
        f.frames(2);
        CHECK_FALSE(systems.physics.hasRigidBody(firstRoot));
        CHECK(systems.physics.hasRigidBody(f.live(floor)));
        CHECK(systems.physics.bodies.timesMade(f.live(floor)) == 1);
        f.checkRuns(second);

        f.stop();
        systems.checkNothingRuns();
        CHECK(systems.physics.bodies.live.empty());
    }

    TEST_CASE("VK-1950: a unit whose sector goes before it has started does not start")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsTooLate", systems);
        f.createWorld();
        const Unit unit = f.createUnit(homePosition);
        bool switchedOff = false;
        SUBCASE("in the frame it came") {}
        SUBCASE("while it waited to be switched on") { switchedOff = true; }
        f.setActive(unit.root, !switchedOff);
        REQUIRE(f.save());

        f.lookFrom(homePosition);
        f.play();
        REQUIRE(f.updateUntil([&] { return f.alive(unit.root) && !f.isLoading(); }));
        if (switchedOff)
            systems.frame();
        const auto root = f.live(unit.root);
        f.lookFrom(farAway);
        REQUIRE(f.updateUntil([&] { return !f.alive(unit.root); }));
        systems.frame();
        systems.checkNothingRuns();
        CHECK_FALSE(systems.treeProvider.made.contains(root.id));

        f.lookFrom(homePosition);
        f.framesUntil([&] { return f.alive(unit.root); });
        if (switchedOff)
        {
            f.checkNotStarted(unit);
            f.setActive(unit.root, true);
            f.frames(1);
        }
        f.checkRuns(unit);
    }

    TEST_CASE("VK-1950: a sector that goes ends its units within the budget of the frame")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsBudget", systems);
        f.createWorld();
        const std::vector<uint64_t> guards = f.createGuards();
        REQUIRE(f.save());

        const auto& trees = systems.treeProvider.attached;
        f.lookFrom(homePosition);
        f.play();
        f.framesUntil([&] { return trees.size() == guards.size(); });

        const size_t budget = static_cast<size_t>(world::SectorStreamingConfig{}.maxEntitiesPerFrame);
        f.lookFrom(farAway);
        size_t frames = 0;
        while (!trees.empty() && frames < 100)
        {
            const size_t before = trees.size();
            f.worldService.update();
            CHECK(before - trees.size() <= budget);
            CHECK(f.countAlive(guards) == trees.size());
            ++frames;
        }
        CHECK(trees.empty());
        CHECK(frames >= (guards.size() + budget - 1) / budget);
    }

    // The scripts of an entity start in the frame it comes, and may write to its blackboard at once.
    TEST_CASE("VK-1950: a unit has its tree before the rest of its sector is there")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsPartly", systems);
        f.createWorld();
        const std::vector<uint64_t> guards = f.createGuards();
        REQUIRE(f.save());

        const auto& trees = systems.treeProvider.attached;
        f.lookFrom(homePosition);
        f.play();
        int partly = 0;
        REQUIRE(f.updateUntil([&]
        {
            systems.trees.update();
            CHECK(trees.size() == f.countAlive(guards));
            if (!trees.empty() && trees.size() < guards.size())
                ++partly;
            return trees.size() == guards.size();
        }));
        CHECK(partly > 0);
        CHECK(systems.treeProvider.made.size() == guards.size());
        f.frames(1);

        // Each of them targets one that came before or after it.
        for (size_t i = 0; i < guards.size(); ++i)
            CHECK(systems.treeProvider.targetOf(f.live(guards[i])) == f.live(guards[guards.size() - 1 - i]));
    }

    TEST_CASE("VK-1950: a start value finds an entity of another sector when that is loaded")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsTarget", systems);
        f.createWorld();
        const uint64_t target = f.uuidOf(f.createEntity("Target", homePosition));
        const uint64_t watcher = f.uuidOf(f.createEntity("Watcher", originPosition));
        f.addTree(f.live(watcher));
        f.setTarget(watcher, target);
        f.setSpatiallyLoaded(f.live(watcher), false); // the scene file holds it
        REQUIRE(f.save());
        const auto other = f.live(watcher);

        const auto watched = [&] { return systems.treeProvider.targetOf(f.live(watcher)); };
        const auto settle = [&]
        {
            f.lookFrom(homePosition);
            f.framesUntil([&] { return f.alive(target); });
        };

        SUBCASE("it is there when Play starts")
        {
            f.lookFrom(homePosition);
            f.play();
            REQUIRE_FALSE(f.alive(target)); // Play reads it from its file
            settle();
            CHECK(watched() == f.live(target));
        }
        SUBCASE("it comes later")
        {
            f.lookFrom(farAway);
            f.play();
            f.frames(5);
            CHECK_FALSE(watched().isValid());
            settle();
            CHECK(watched() == f.live(target));
        }
        SUBCASE("the script chose another one before it came")
        {
            f.lookFrom(farAway);
            f.play();
            f.frames(5);
            systems.treeProvider.targets[other.id] = other;
            settle();
            CHECK(watched() == other);
        }
        CHECK(systems.treeProvider.made.size() == 1);
    }

    TEST_CASE("VK-1950: Stop while a sector streams in ends the units that came, and no other starts")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsStop", systems);
        f.createWorld();
        const std::vector<uint64_t> guards = f.createGuards();
        REQUIRE(f.save());

        const auto& trees = systems.treeProvider.attached;
        f.lookFrom(homePosition);
        for (int i = 0; i < 2; ++i)
        {
            f.play();
            for (int frame = 0; frame < 1000 && trees.empty(); ++frame)
            {
                f.frames(1);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            REQUIRE_FALSE(trees.empty());
            REQUIRE(trees.size() < guards.size());

            f.stop();
            systems.checkNothingRuns();
            f.frames(5);
            systems.checkNothingRuns();
        }

        f.play();
        f.framesUntil([&] { return trees.size() == guards.size(); });
    }

    TEST_CASE("VK-1950: a frame asks about what arrives in it, not about everything that is there")
    {
        OwnershipFixture f("VertexForge_VK1950_ArrivalsCost");
        services::PlayArrivals arrivals(hasSequence);
        arrivals.subscribe();
        const auto add = [&](bool active)
        {
            const auto entity = f.createEntity("Effect", glm::vec3(0.0f));
            f.registry().emplace<components::VFXSequenceComponent>(f.raw(entity));
            f.registry().get<components::NameComponent>(f.raw(entity)).isActive = active;
            return entity;
        };
        std::vector<services::EntityHandle> waiting;
        for (int i = 0; i < 50; ++i)
        {
            add(true);
            waiting.push_back(add(false));
        }

        arrivals.begin();
        CHECK(arrivals.take().size() == 50);
        filterCalls = 0;
        CHECK(arrivals.take().empty());
        CHECK(filterCalls == 0);

        const auto late = add(true);
        CHECK(arrivals.take() == std::vector{late});
        CHECK(filterCalls == 1);

        // Announced again and again, each still waits only once.
        for (int i = 0; i < 3; ++i)
        {
            for (const auto entity : waiting)
                ArrivalFixture::announcePrefab(entity);
            CHECK(arrivals.take().empty());
        }
        filterCalls = 0;
        for (const auto entity : waiting)
            f.registry().get<components::NameComponent>(f.raw(entity)).isActive = true;
        CHECK(arrivals.take().size() == waiting.size());
        CHECK(filterCalls == 50);
        CHECK(arrivals.take().empty());
    }

    TEST_CASE("VK-1950: an entity with the id of a deleted one starts")
    {
        OwnershipFixture f("VertexForge_VK1950_ArrivalsReused");
        services::PlayArrivals arrivals(hasSequence);
        arrivals.subscribe();
        arrivals.begin();
        const auto first = f.createEntity("Effect", glm::vec3(0.0f));
        f.registry().emplace<components::VFXSequenceComponent>(f.raw(first));
        REQUIRE(arrivals.take() == std::vector{first});
        REQUIRE(f.deleteEntity(first));

        entt::entity again = f.registry().create();
        for (int i = 0; i < 10000 && again != f.raw(first); ++i)
        {
            f.registry().destroy(again);
            again = f.registry().create();
        }
        REQUIRE(again == f.raw(first));
        f.registry().emplace<components::NameComponent>(again);
        f.registry().emplace<components::VFXSequenceComponent>(again);
        ArrivalFixture::announcePrefab(first);
        CHECK(arrivals.take() == std::vector{first});
        f.registry().destroy(again);
    }

    // As HierarchyService does for a delete: onDestroy runs and the instance goes, while the unit is still whole.
    TEST_CASE("VK-1950: the scripts of a sector that goes are detached")
    {
        namespace scripting = events::scripting;
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsScripts", systems);
        f.createWorld();
        const Unit unit = f.createUnit(homePosition);
        REQUIRE(f.save());
        f.lookFrom(homePosition);
        f.play();
        f.framesUntil([&] { return f.alive(unit.root); });

        // As the scripting service leaves them after onStart.
        const auto run = [&](uint64_t uuid, const char* path, uint64_t instanceId)
        {
            auto& entry = f.registry().get_or_emplace<components::ScriptComponent>(f.raw(f.live(uuid)))
                              .scripts.emplace_back();
            entry.scriptPath = path;
            entry.instanceId = instanceId;
            entry.started = instanceId != 0;
        };
        run(unit.root, "Health.mt", 1);
        run(unit.root, "Weapon.mt", 2);
        run(unit.root, "Broken.mt", 0); // has no instance
        run(unit.driver, "Driver.mt", 3);

        bool deletesItself = false;
        SUBCASE("each one that runs") {}
        SUBCASE("and one of them deletes its unit in onDestroy") { deletesItself = true; }

        std::vector<std::string> gone;
        events::EventDispatcher::instance().registerCommandHandler<scripting::DetachScriptCommand>(
            [&](const scripting::DetachScriptCommand& command)
            {
                REQUIRE(f.alive(unit.effect));
                gone.push_back(command.scriptPath);
                const entt::entity entity = f.raw(command.entity);
                auto& scripts = f.registry().get<components::ScriptComponent>(entity);
                scripts.removeByPath(command.scriptPath);
                if (scripts.scripts.empty())
                    f.registry().remove<components::ScriptComponent>(entity);
                if (deletesItself && command.scriptPath == "Driver.mt")
                    f.deleteEntity(f.live(unit.root));
                return true;
            });
        events::ScopedSubscription deletes(
            events::EventDispatcher::instance().subscribe<events::scene::EntityDeletedNotification>(
                [&](const events::scene::EntityDeletedNotification&) { gone.emplace_back("deleted"); }));

        const LoggedErrors errors;
        f.lookFrom(farAway);
        f.framesUntil([&] { return !f.alive(unit.root); });
        CHECK(gone == std::vector<std::string>{"Health.mt", "Weapon.mt", "Driver.mt", "deleted", "deleted", "deleted"});
        CHECK(errors.count("Cannot remove") == 0);
        systems.checkNothingRuns();
    }

    // Each entity releases its assets when it goes, so each one has to acquire them when it comes.
    TEST_CASE("VK-1950: a sector that goes names every entity, and the assets of the children are balanced")
    {
        PlaySystems systems;
        ArrivalFixture f("VertexForge_VK1950_ArrivalsAssets", systems);
        services::AssetLifecycleServiceImpl lifecycle;
        lifecycle.registerEventHandlers();
        const auto users = [guid = f.ref("Unit.vfVFXSequence").getGUID()]
        { return resource::AssetLifecycleManager::instance().getAssetEntry(guid).refCount; };

        f.createWorld();
        const Unit unit = f.createUnit(homePosition);
        REQUIRE(f.save());
        f.lookFrom(homePosition);
        f.play();
        f.framesUntil([&] { return f.alive(unit.root); });
        CHECK(users() == 1);

        std::vector<uint64_t> gone;
        events::ScopedSubscription deletes(
            events::EventDispatcher::instance().subscribe<events::scene::EntityDeletedNotification>(
                [&](const events::scene::EntityDeletedNotification& deleted)
                {
                    CHECK(deleted.streamedOut);
                    gone.push_back(f.uuidOf(deleted.entity));
                }));
        f.lookFrom(farAway);
        f.framesUntil([&] { return !f.alive(unit.root); });
        CHECK(gone == std::vector<uint64_t>{unit.root, unit.driver, unit.effect});
        CHECK(users() == 0);

        f.lookFrom(homePosition);
        f.framesUntil([&] { return f.alive(unit.root); });
        CHECK(users() == 1);
    }
}
