#include <doctest.h>

#include <animation/AnimationDataCache.hpp>
#include <animation/AnimationLayerStack.hpp>
#include <animation/RuntimeAnimatorSystem.hpp>
#include <animator/AnimatorAsset.hpp>
#include <animator/AnimatorTypes.hpp>
#include <asset/AssetRef.hpp>
#include <asset/AssetGUID.hpp>
#include <components/Components.hpp>
#include <components/PhysicsAnimationComponent.hpp>
#include <config/Config.hpp>
#include <resource/EndianUtils.hpp>
#include <resource/Types.hpp>
#include <scene/EntityRegistry.hpp>

#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

// VK-1870: reimporting a .vfAnim changed nothing for the animators that already played it: AnimationDataCache kept the
// old clip until shutdown, and layer stacks and their evaluators point straight into it. AnimatorSystemController now
// forwards AssetReloadedNotification (VK-1867), and RuntimeAnimatorSystem destroys the stacks, drops the clip or
// skeleton, and builds the animators again where they were. These cases run the real system on files.

namespace
{
    namespace fs = std::filesystem;
    namespace endian = resource::endian;

    void writeString(std::ostream& out, const std::string& text)
    {
        endian::writeLE<uint32_t>(out, static_cast<uint32_t>(text.size()));
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    void writeHeader(std::ostream& out, resource::FileType type)
    {
        endian::writeLE<uint8_t>(out, static_cast<uint8_t>(type));
        endian::writeLE<uint32_t>(out, AssetFormatVersion::major);
        endian::writeLE<uint32_t>(out, AssetFormatVersion::minor);
        endian::writeLE<uint32_t>(out, AssetFormatVersion::patch);
    }

    // AnimationResource::loadAnimation's layout: "Root" moves linearly along +X from 0 to endX over `seconds`.
    void writeClip(const std::string& path, float seconds, float endX)
    {
        constexpr float ticksPerSecond = 24.0f;
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        REQUIRE(f.is_open());
        writeHeader(f, resource::FileType::ANIMATION);
        writeString(f, "clip");
        endian::writeLE<float>(f, seconds * ticksPerSecond);
        endian::writeLE<float>(f, ticksPerSecond);

        endian::writeLE<uint32_t>(f, 1u); // channels
        writeString(f, "Root");
        endian::writeLE<uint32_t>(f, 2u); // position keys: time, xyz
        for (const float at : {0.0f, 1.0f})
        {
            endian::writeLE<float>(f, at * seconds * ticksPerSecond);
            endian::writeLE<float>(f, at * endX);
            endian::writeLE<float>(f, 0.0f);
            endian::writeLE<float>(f, 0.0f);
        }
        endian::writeLE<uint32_t>(f, 0u); // rotation keys
        endian::writeLE<uint32_t>(f, 0u); // scaling keys
        endian::writeLE<uint32_t>(f, 0u); // events
    }

    // test_static_mesh_socket.cpp's writeSkinnedMesh: no submesh, one bone "Root" with identity matrices, and a SOK2
    // block with `socketCount` sockets on that bone.
    void writeMesh(const std::string& path, uint32_t socketCount)
    {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        REQUIRE(f.is_open());
        writeHeader(f, resource::FileType::MESH);
        endian::writeLE<uint32_t>(f, 0u); // submeshes
        endian::writeLE<uint32_t>(f, 0u); // compression flags

        endian::writeLE<uint8_t>(f, 1u);  // has skinning
        endian::writeLE<uint32_t>(f, 1u); // bones
        writeString(f, "Root");
        endian::writeLE<int32_t>(f, -1);
        for (int matrix = 0; matrix < 4; ++matrix) // offset, pre-transform, inverse bind pose, global inverse
        {
            for (int column = 0; column < 4; ++column)
                for (int row = 0; row < 4; ++row)
                    endian::writeLE<float>(f, column == row ? 1.0f : 0.0f);
        }

        endian::writeLE<uint32_t>(f, 0x534F4B32u); // 'SOK2'
        endian::writeLE<uint32_t>(f, 2u);
        endian::writeLE<uint32_t>(f, socketCount);
        for (uint32_t i = 0; i < socketCount; ++i)
        {
            writeString(f, "Socket_" + std::to_string(i));
            writeString(f, "Root");
            for (const float value : {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f}) // position xyz, rotation wxyz
                endian::writeLE<float>(f, value);
        }
    }

    // A folder with a mesh, a 1 s clip (Root to x = 2) and an animator that loops it, and an entity that plays it.
    class PlayingEntity
    {
    public:
        fs::path dir;
        std::string mesh;
        std::string clip;
        entt::entity entity = entt::null;

        explicit PlayingEntity(const char* folder)
        {
            // The system's caches outlive a case and are keyed by path, and every SUBCASE runs the case again.
            static int instance = 0;
            dir = fs::temp_directory_path() / (std::string(folder) + "_" + std::to_string(instance++));
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
            mesh = (dir / "hero.vfMesh").generic_string();
            clip = (dir / "hero_walk.vfAnim").generic_string();
            const std::string animatorPath = (dir / "hero.vfAnimator").generic_string();
            writeMesh(mesh, 0);
            writeClip(clip, 1.0f, 2.0f);

            animator::AnimatorState walk;
            walk.id = 1;
            walk.name = "Walk";
            walk.animationRef = asset::AssetRef::fromPath(clip);
            walk.loop = true;
            animator::AnimatorData data;
            data.name = "hero";
            data.graph.parameters.push_back({"speed", animator::AnimatorParameterType::Float, 0.0f});
            data.graph.states.push_back(std::move(walk));
            data.graph.defaultStateId = 1;
            data.graph.nextStateId = 2;
            REQUIRE(animator::AnimatorAsset::save(animatorPath, data));

            scene::EntityRegistry::init(); // idempotent
            auto& registry = scene::EntityRegistry::getRegistry();
            entity = registry.create();
            auto& meshComp = registry.emplace<components::MeshComponent>(entity);
            meshComp.meshRef = asset::AssetRef::fromPath(mesh);
            meshComp.animatorRef = asset::AssetRef::fromPath(animatorPath);
            system().syncWithRegistry();
        }

        ~PlayingEntity()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            if (registry.valid(entity))
                registry.destroy(entity);
            system().syncWithRegistry(); // the process-wide system forgets the entity
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        PlayingEntity(const PlayingEntity&) = delete;
        PlayingEntity& operator=(const PlayingEntity&) = delete;

        static animation::RuntimeAnimatorSystem& system() { return animation::RuntimeAnimatorSystem::instance(); }

        animation::AnimationLayerStack* stack() const { return system().getLayerStack(entity); }

        float stateTime() const
        {
            const auto* machine = system().getAnimator(entity);
            REQUIRE(machine != nullptr);
            return machine->getMachineState().stateTime;
        }

        // Where the drawn palette puts the root bone.
        float drawnX() const
        {
            const auto* palette = system().findDrawnPalette(entity);
            REQUIRE(palette != nullptr);
            REQUIRE(palette->size() == 1u);
            return (*palette)[0][3].x;
        }
    };
}

TEST_SUITE("AnimationClipReload")
{
    TEST_CASE("VK-1870: a dropped clip stays alive with the caller, and only the asset's own entries go")
    {
        const fs::path dir = fs::temp_directory_path() / "VertexForge_VK1870_Cache";
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
        const std::string walk = (dir / "walk.vfAnim").generic_string();
        const std::string run = (dir / "run.vfAnim").generic_string();
        writeClip(walk, 1.0f, 2.0f);
        writeClip(run, 1.0f, 4.0f);
        const auto walkRef = asset::AssetRef::fromPath(walk);
        REQUIRE(walkRef.isValid());

        animation::AnimationDataCache cache;
        const resource::AnimationData* cachedWalk = cache.loadAnimation(walk);
        const resource::AnimationData* cachedRun = cache.loadAnimation(run);
        REQUIRE(cachedWalk != nullptr);
        REQUIRE(cachedRun != nullptr);

        const auto dropped = cache.invalidateAnimation(walkRef.getGUID());
        REQUIRE(dropped.size() == 1u);
        CHECK((dropped[0].get() == cachedWalk));
        CHECK(dropped[0]->channels.size() == 1u);
        CHECK((cache.loadAnimation(run) == cachedRun));

        CHECK(cache.invalidateAnimation(walkRef.getGUID()).empty()); // nothing is stale any more
        CHECK(cache.invalidateAnimation(asset::AssetGUID{}).empty());
        fs::remove_all(dir, ec);
    }

    TEST_CASE("VK-1870: a playing animator continues on the new clip, where it was")
    {
        PlayingEntity hero("VertexForge_VK1870_Playing");
        auto& system = PlayingEntity::system();
        REQUIRE(hero.stack() != nullptr);
        hero.stack()->setFloat("speed", 3.0f);

        SUBCASE("a longer clip keeps the time")
        {
            system.updateAll(0.25f);
            CHECK(hero.drawnX() == doctest::Approx(0.5f));

            writeClip(hero.clip, 2.0f, 8.0f);
            system.requestClipReload(hero.clip);
            system.syncWithRegistry();

            REQUIRE(hero.stack() != nullptr);
            CHECK(hero.stateTime() == doctest::Approx(0.25f));
            CHECK(hero.drawnX() == doctest::Approx(1.0f)); // posed at once: 0.25 s of 2 s, on the way to 8
            system.updateAll(0.25f);
            CHECK(hero.drawnX() == doctest::Approx(2.0f));
        }
        SUBCASE("a time past the end of a shorter clip is folded into it")
        {
            system.updateAll(0.75f);
            CHECK(hero.drawnX() == doctest::Approx(1.5f));

            writeClip(hero.clip, 0.5f, 6.0f);
            system.requestClipReload(hero.clip);
            system.syncWithRegistry();

            REQUIRE(hero.stack() != nullptr);
            CHECK(hero.stateTime() == doctest::Approx(0.25f));
            CHECK(hero.drawnX() == doctest::Approx(3.0f));
        }

        CHECK(hero.stack()->getFloat("speed") == doctest::Approx(3.0f));
        CHECK_FALSE(system.hasPendingSnapshotRestore(hero.entity));
    }

    TEST_CASE("VK-1870: a paused animator, its root-motion flag and its physics state survive the rebuild")
    {
        PlayingEntity hero("VertexForge_VK1870_Paused");
        auto& system = PlayingEntity::system();
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& physics = registry.emplace<components::PhysicsAnimationComponent>(hero.entity);
        physics.currentMode = types::PhysicsAnimationMode::Kinematic;
        physics.overrideBoneMatrices.assign(1, glm::mat4(2.0f));

        system.updateAll(0.5f);
        REQUIRE(system.getAnimator(hero.entity) != nullptr);
        system.getAnimator(hero.entity)->pause();
        SUBCASE("without root motion the pose is right although a paused animator is never evaluated")
        {
            writeClip(hero.clip, 1.0f, 6.0f);
            system.requestClipReload(hero.clip);
            system.syncWithRegistry();
            CHECK(hero.drawnX() == doctest::Approx(3.0f));
            system.updateAll(0.25f);
            CHECK(hero.drawnX() == doctest::Approx(3.0f));
        }
        SUBCASE("a flag set on the live animator wins over the component's")
        {
            system.getAnimator(hero.entity)->setRootMotionEnabled(true);
            writeClip(hero.clip, 1.0f, 6.0f);
            system.requestClipReload(hero.clip);
            system.syncWithRegistry();
            REQUIRE(system.getAnimator(hero.entity) != nullptr);
            CHECK(system.getAnimator(hero.entity)->isRootMotionEnabled());
            CHECK(hero.drawnX() == doctest::Approx(0.0f)); // root motion pins the root bone to its bind pose
        }

        REQUIRE(system.getAnimator(hero.entity) != nullptr);
        CHECK_FALSE(system.getAnimator(hero.entity)->isPlaying());
        CHECK(hero.stateTime() == doctest::Approx(0.5f));
        const auto& kept = registry.get<components::PhysicsAnimationComponent>(hero.entity);
        CHECK((kept.currentMode == types::PhysicsAnimationMode::Kinematic));
        CHECK(kept.overrideBoneMatrices.size() == 1u);
        const auto& animComp = registry.get<components::AnimatorComponent>(hero.entity);
        CHECK(animComp.isInitialized);
        CHECK((animComp.stateMachine == system.getAnimator(hero.entity))); // not the destroyed machine
    }

    TEST_CASE("VK-1870: a mesh reload re-reads the skeleton and keeps the playback state, also together with a clip")
    {
        PlayingEntity hero("VertexForge_VK1870_Mesh");
        auto& system = PlayingEntity::system();
        const std::string meshKey = asset::AssetRef::fromPath(hero.mesh).resolve();
        REQUIRE(system.loadSkeleton(meshKey) != nullptr);
        CHECK(system.loadSkeleton(meshKey)->sockets.empty());

        system.updateAll(0.25f);
        writeMesh(hero.mesh, 1);
        writeClip(hero.clip, 1.0f, 4.0f);
        system.requestMeshReload(hero.mesh);
        system.requestClipReload(hero.clip);
        system.syncWithRegistry();

        REQUIRE(system.loadSkeleton(meshKey) != nullptr);
        CHECK(system.loadSkeleton(meshKey)->sockets.size() == 1u);
        CHECK(hero.stateTime() == doctest::Approx(0.25f));
        CHECK(hero.drawnX() == doctest::Approx(1.0f));
    }

    TEST_CASE("a mesh reload looks the bones of an IK chain up again")
    {
        PlayingEntity hero("VertexForge_IkBonesAfterReload");
        auto& system = PlayingEntity::system();
        auto& ik = scene::EntityRegistry::getRegistry().emplace<components::IKTargetComponent>(hero.entity);
        ik.chains.resize(1);
        ik.chains[0].tipBoneName = "Root";
        ik.chains[0].chainBoneNames = {"Root"};
        ik.runtimeStates.resize(1);
        ik.runtimeStates[0].resolvedTipIndex = 7; // where the bone was in the old skeleton
        ik.runtimeStates[0].resolvedBoneIndices = {6, 7};
        ik.runtimeStates[0].targetPosition = {1.0f, 2.0f, 3.0f};
        ik.runtimeStates[0].isActive = true;

        system.requestMeshReload(hero.mesh);
        system.syncWithRegistry();
        system.updateAll(0.1f);

        const auto& state =
            scene::EntityRegistry::getRegistry().get<components::IKTargetComponent>(hero.entity).runtimeStates.at(0);
        CHECK(state.resolvedTipIndex == 0);
        CHECK(state.resolvedBoneIndices == std::vector<int32_t>{0});
        CHECK(state.isActive); // its target stays
        CHECK(state.targetPosition.y == doctest::Approx(2.0f));
    }

    TEST_CASE("VK-1870: a mesh or clip nothing has loaded rebuilds no animator")
    {
        PlayingEntity hero("VertexForge_VK1870_Unused");
        auto& system = PlayingEntity::system();
        system.updateAll(0.25f);

        // A rebuild poses the animator, so this mark would be gone.
        REQUIRE(hero.stack() != nullptr);
        REQUIRE(hero.stack()->getMutableBoneMatrices().size() == 1u);
        hero.stack()->getMutableBoneMatrices()[0][3].x = 9.0f;

        const std::string otherMesh = (hero.dir / "crate.vfMesh").generic_string();
        const std::string otherClip = (hero.dir / "crate_spin.vfAnim").generic_string();
        writeMesh(otherMesh, 0);
        writeClip(otherClip, 1.0f, 2.0f);
        system.requestMeshReload(otherMesh);
        system.requestClipReload(otherClip);
        system.syncWithRegistry();
        CHECK(hero.drawnX() == doctest::Approx(9.0f));

        system.requestMeshReload(hero.mesh);
        system.syncWithRegistry();
        CHECK(hero.drawnX() == doctest::Approx(0.5f));
    }

    TEST_CASE("VK-1870: the EXE side forwards a reimported mesh or clip to the animator system")
    {
        const std::string controller =
            animation_fixtures::compactSource("VFEngine/graphics/controllers/AnimatorSystemController.cpp");
        CHECK(controller.find("subscribe<events::lifecycle::AssetReloadedNotification>(") != std::string::npos);
        CHECK(controller.find("if(notification.type==resource::AssetType::Mesh)"
                              "animation::RuntimeAnimatorSystem::instance().requestMeshReload(notification.path);"
                              "elseif(notification.type==resource::AssetType::Animation)"
                              "animation::RuntimeAnimatorSystem::instance().requestClipReload(notification.path);")
              != std::string::npos);
    }
}
