#include <doctest.h>

#include <animation/AnimationLayerStack.hpp>
#include <animation/AnimatorStateMachine.hpp>
#include <animation/RuntimeAnimatorSystem.hpp>
#include <controllers/AnimatorSystemController.hpp>
#include <events/EventDispatcher.hpp>
#include <events/animation/AnimationSnapshotEvents.hpp>
#include <data/EntityConversion.hpp>
#include <impl/world/SectorAnimationSubtree.hpp>
#include <scene/EntityRegistry.hpp>
#include <components/Components.hpp>
#include <animator/AnimatorTypes.hpp>
#include <asset/AssetRef.hpp>
#include <asset/AssetGUID.hpp>
#include <resource/Types.hpp>

#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1836: World-mode sector streaming captures an entity's animation state when its sector unloads and restores
// it when the sector loads again. RuntimeAnimatorSystem (Animation.dll) registered the snapshot handlers on the
// DLL's private EventDispatcher copy, which WorldSectorServiceImpl never queries, so every unload threw "No handler
// registered". The restore relied on DLL-side sector notifications that never fired, and a frozen LOD3 pose never
// fit a freshly built stack. AnimatorSystemController (Graphics, EXE side) now answers both events through the
// process-wide RuntimeAnimatorSystem, the restore waits for the animator build keyed by the versioned entity, and
// the sector walk covers the payload's animated descendants. The host wiring needs Vulkan, so it is pinned as
// source text.

namespace
{
    namespace fs = std::filesystem;
    namespace snapshot = events::animation::snapshot;

    // One-bone skeleton with bind and inverse bind poses (AnimationEvaluator::loadAnimation needs both).
    resource::SkeletonData makeSkeleton()
    {
        resource::SkeletonData s;
        s.bones.resize(1);
        s.bindPoses.resize(1);
        s.inverseBindPoses.resize(1);

        s.bones[0].name = "Root";
        s.bones[0].parentIndex = -1;
        s.bones[0].offsetMatrix = glm::mat4(1.0f);
        s.bones[0].preTransform = glm::mat4(1.0f);
        s.bindPoses[0] = glm::mat4(1.0f);
        s.inverseBindPoses[0] = glm::mat4(1.0f);
        s.globalInverseTransform = glm::mat4(1.0f);
        return s;
    }

    // A 1.0 s clip (24 ticks at 24 ticks/s) whose root moves 2 units along +X, so each time has its own pose.
    resource::AnimationData makeMovingClip()
    {
        resource::AnimationData clip;
        clip.name = "walk";
        clip.duration = 24.0f;
        clip.ticksPerSecond = 24.0f;

        resource::BoneAnimation root;
        root.boneName = "Root";
        root.positionKeys = {{0.0f, glm::vec3(0.0f)}, {24.0f, glm::vec3(2.0f, 0.0f, 0.0f)}};
        clip.channels.push_back(root);
        return clip;
    }

    // The load callback ignores the (unresolvable) path and returns the in-memory clip.
    animation::AnimationLoadCallback loaderFor(const resource::AnimationData& clip)
    {
        return [&clip](const std::string&) -> const resource::AnimationData* { return &clip; };
    }

    // One base layer with one looping state "Walk".
    animator::AnimatorData makeData()
    {
        animator::AnimatorGraph graph;
        animator::AnimatorState state;
        state.id = 1;
        state.name = "Walk";
        state.animationRef = asset::AssetRef::fromGUID(asset::AssetGUID::fromValue(0xB2ull));
        state.loop = true;
        graph.states.push_back(std::move(state));
        graph.defaultStateId = 1;
        graph.nextStateId = 2;

        animator::AnimatorData data;
        data.name = "walker";
        animator::AnimationLayerData base;
        base.name = "Base Layer";
        base.graph = std::move(graph);
        data.layers.push_back(std::move(base));
        return data;
    }

    bool sameMatrices(const std::vector<glm::mat4>& lhs, const std::vector<glm::mat4>& rhs)
    {
        if (lhs.size() != rhs.size())
            return false;
        for (std::size_t m = 0; m < lhs.size(); ++m)
        {
            for (int column = 0; column < 4; ++column)
            {
                for (int row = 0; row < 4; ++row)
                {
                    if (std::abs(lhs[m][column][row] - rhs[m][column][row]) > 1e-5f)
                        return false;
                }
            }
        }
        return true;
    }

    glm::mat4 translation(const glm::vec3& offset)
    {
        glm::mat4 m(1.0f);
        m[3] = glm::vec4(offset, 1.0f);
        return m;
    }

    // Registers the EXE-side snapshot handlers on this binary's dispatcher and always unregisters them.
    struct SnapshotHandlersGuard
    {
        SnapshotHandlersGuard() { controllers::AnimatorSystemController::registerSnapshotHandlers(); }
        ~SnapshotHandlersGuard() { controllers::AnimatorSystemController::unregisterSnapshotHandlers(); }
        SnapshotHandlersGuard(const SnapshotHandlersGuard&) = delete;
        SnapshotHandlersGuard& operator=(const SnapshotHandlersGuard&) = delete;
    };

    // An empty entity in the process-wide registry (RuntimeAnimatorSystem reads that one), destroyed at scope exit.
    class ScopedRegistryEntity
    {
    public:
        ScopedRegistryEntity()
        {
            scene::EntityRegistry::init(); // idempotent
            handle = scene::EntityRegistry::getRegistry().create();
        }

        ~ScopedRegistryEntity() { destroy(); }

        ScopedRegistryEntity(const ScopedRegistryEntity&) = delete;
        ScopedRegistryEntity& operator=(const ScopedRegistryEntity&) = delete;

        entt::entity get() const { return handle; }

        void destroy()
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            if (handle != entt::null && registry.valid(handle))
                registry.destroy(handle);
        }

    private:
        entt::entity handle = entt::null;
    };

    void addChild(entt::registry& registry, entt::entity parent, entt::entity child)
    {
        registry.get_or_emplace<components::ChildrenComponent>(parent).children.push_back(child);
    }

    void giveAnimator(entt::registry& registry, entt::entity entity, uint64_t guid)
    {
        registry.emplace<components::MeshComponent>(entity).animatorRef =
            asset::AssetRef::fromGUID(asset::AssetGUID::fromValue(guid));
    }

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }
}

TEST_SUITE("AnimationSnapshotBridge")
{
    TEST_CASE("animation snapshot bridge: this binary's dispatcher answers the snapshot events only while the handlers are registered")
    {
        auto& dispatcher = events::EventDispatcher::instance();
        auto& system = animation::RuntimeAnimatorSystem::instance();
        ScopedRegistryEntity entity;

        snapshot::CaptureAnimationSnapshotQuery query;
        query.entity = services::internal::toHandle(entity.get());
        snapshot::RestoreAnimationSnapshotCommand restore;
        restore.entity = query.entity;
        restore.snapshot.rootMotionEnabled = true;

        // Before VK-1836 nothing answered them here: every World-mode sector unload threw.
        CHECK_THROWS(static_cast<void>(dispatcher.query(query)));

        {
            const SnapshotHandlersGuard handlers;

            std::optional<snapshot::AnimationSnapshot> captured;
            CHECK_NOTHROW(captured = dispatcher.query(query));
            CHECK_FALSE(captured.has_value()); // the entity has no animator

            CHECK_FALSE(system.hasPendingSnapshotRestore(entity.get()));
            CHECK_NOTHROW(dispatcher.execute(restore));
            CHECK(system.hasPendingSnapshotRestore(entity.get())); // waits for the animator build

            // A destroyed entity queues nothing.
            entt::entity destroyed = entt::null;
            {
                ScopedRegistryEntity gone;
                destroyed = gone.get();
            }
            snapshot::RestoreAnimationSnapshotCommand late;
            late.entity = services::internal::toHandle(destroyed);
            CHECK_NOTHROW(dispatcher.execute(late));
            CHECK_FALSE(system.hasPendingSnapshotRestore(destroyed));
        }

        CHECK_THROWS(static_cast<void>(dispatcher.query(query)));
        CHECK_THROWS(dispatcher.execute(restore));

        // Leave the singleton as it was: the next sync drops the destroyed entity's restore.
        entity.destroy();
        system.syncWithRegistry();
        CHECK_FALSE(system.hasPendingSnapshotRestore(entity.get()));
    }

    TEST_CASE("animation snapshot bridge: a restored stack continues exactly where the captured one was")
    {
        const auto skeleton = makeSkeleton();
        const auto clip = makeMovingClip();
        const auto data = makeData();

        animation::AnimationLayerStack captured;
        captured.initialize(data, &skeleton, loaderFor(clip));
        REQUIRE(captured.isInitialized());
        for (int i = 0; i < 3; ++i)
            captured.update(0.1f);

        const snapshot::AnimationSnapshot state = animation::RuntimeAnimatorSystem::captureLayerStack(captured, false);
        REQUIRE(state.layers.size() == 1u);
        CHECK(state.layers[0].currentStateId == 1u);
        CHECK(state.layers[0].stateTime == doctest::Approx(0.3f));
        CHECK(state.frozenPose.empty());

        animation::AnimationLayerStack restored;
        restored.initialize(data, &skeleton, loaderFor(clip));
        REQUIRE(restored.isInitialized());
        animation::RuntimeAnimatorSystem::restoreLayerStack(restored, state);

        animation::AnimationLayerStack untouched;
        untouched.initialize(data, &skeleton, loaderFor(clip));
        REQUIRE(untouched.isInitialized());

        captured.update(0.1f);
        restored.update(0.1f);
        untouched.update(0.1f);

        const animation::AnimatorStateMachine* capturedMachine = captured.getBaseStateMachine();
        const animation::AnimatorStateMachine* restoredMachine = restored.getBaseStateMachine();
        REQUIRE(capturedMachine != nullptr);
        REQUIRE(restoredMachine != nullptr);
        CHECK(restoredMachine->getMachineState().currentStateId == capturedMachine->getMachineState().currentStateId);
        CHECK(restoredMachine->getMachineState().stateTime ==
              doctest::Approx(capturedMachine->getMachineState().stateTime));

        REQUIRE_FALSE(captured.getBoneMatrices().empty());
        CHECK(sameMatrices(restored.getBoneMatrices(), captured.getBoneMatrices()));
        // Without the restore the stack starts over, at another pose.
        CHECK_FALSE(sameMatrices(untouched.getBoneMatrices(), captured.getBoneMatrices()));
    }

    TEST_CASE("animation snapshot bridge: a frozen pose reaches a stack that was never evaluated")
    {
        const auto skeleton = makeSkeleton();
        const auto clip = makeMovingClip();
        const auto data = makeData();

        animation::AnimationLayerStack reference;
        reference.initialize(data, &skeleton, loaderFor(clip));
        REQUIRE(reference.isInitialized());
        REQUIRE(reference.getBoneMatrices().empty()); // initialize() builds no palette
        reference.evaluateRestPose();
        const std::vector<glm::mat4> restPose = reference.getBoneMatrices();
        REQUIRE_FALSE(restPose.empty());

        animation::AnimationLayerStack fresh;
        fresh.initialize(data, &skeleton, loaderFor(clip));
        REQUIRE(fresh.isInitialized());
        REQUIRE(fresh.getBoneMatrices().empty());

        snapshot::AnimationSnapshot state;
        SUBCASE("a frozen pose of the palette's size is applied")
        {
            // Before VK-1836 the size check compared it with an empty palette and dropped it.
            state.frozenPose.assign(restPose.size(), translation(glm::vec3(7.0f, 8.0f, 9.0f)));
            animation::RuntimeAnimatorSystem::restoreLayerStack(fresh, state);
            CHECK(sameMatrices(fresh.getBoneMatrices(), state.frozenPose));
        }
        SUBCASE("a frozen pose of another size leaves the rest pose")
        {
            state.frozenPose.assign(restPose.size() + 1, translation(glm::vec3(7.0f, 8.0f, 9.0f)));
            animation::RuntimeAnimatorSystem::restoreLayerStack(fresh, state);
            CHECK(sameMatrices(fresh.getBoneMatrices(), restPose));
        }
    }

    TEST_CASE("animation snapshot bridge: a restore queued for an entity that is gone is dropped at the next sync")
    {
        auto& system = animation::RuntimeAnimatorSystem::instance();
        ScopedRegistryEntity kept;
        ScopedRegistryEntity gone;

        system.queueSnapshotRestore(kept.get(), snapshot::AnimationSnapshot{});
        system.queueSnapshotRestore(gone.get(), snapshot::AnimationSnapshot{});
        REQUIRE(system.hasPendingSnapshotRestore(kept.get()));
        REQUIRE(system.hasPendingSnapshotRestore(gone.get()));

        gone.destroy();
        system.syncWithRegistry();
        CHECK_FALSE(system.hasPendingSnapshotRestore(gone.get()));
        CHECK(system.hasPendingSnapshotRestore(kept.get())); // still waits for its animator

        kept.destroy();
        system.syncWithRegistry();
        CHECK_FALSE(system.hasPendingSnapshotRestore(kept.get()));
    }

    TEST_CASE("animation snapshot bridge: the sector walk finds the root and its animated descendants in pre-order")
    {
        entt::registry registry;
        const entt::entity root = registry.create();
        const entt::entity rider = registry.create();      // animated child
        const entt::entity prop = registry.create();       // a mesh without an animator
        const entt::entity group = registry.create();      // a container without a mesh
        const entt::entity grandchild = registry.create(); // animated, under the container
        const entt::entity sibling = registry.create();    // animated, after the container
        giveAnimator(registry, root, 0xA1ull);
        giveAnimator(registry, rider, 0xA2ull);
        registry.emplace<components::MeshComponent>(prop);
        giveAnimator(registry, grandchild, 0xA3ull);
        giveAnimator(registry, sibling, 0xA4ull);
        addChild(registry, root, rider);
        addChild(registry, root, prop);
        addChild(registry, root, group);
        addChild(registry, group, grandchild);
        addChild(registry, root, sibling);

        CHECK(services::collectSectorAnimatedEntities(registry, root) ==
              std::vector<entt::entity>{root, rider, grandchild, sibling});

        // A root without an animator still yields its animated descendants.
        registry.get<components::MeshComponent>(root).animatorRef = asset::AssetRef::invalid();
        CHECK(services::collectSectorAnimatedEntities(registry, root) ==
              std::vector<entt::entity>{rider, grandchild, sibling});

        // An invalid root, or a destroyed child still listed by its parent, is skipped.
        CHECK(services::collectSectorAnimatedEntities(registry, entt::null).empty());
        registry.destroy(rider);
        CHECK(services::collectSectorAnimatedEntities(registry, root) ==
              std::vector<entt::entity>{grandchild, sibling});
    }

    TEST_CASE("animation snapshot bridge: nothing in Animation.dll registers on its dispatcher, and cleanUp unregisters first")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");

        std::size_t scanned = 0;
        for (const auto& entry : fs::recursive_directory_iterator(*root / "VFEngine" / "graphics" / "animation"))
        {
            const fs::path extension = entry.path().extension();
            if (!entry.is_regular_file() || (extension != ".cpp" && extension != ".hpp"))
                continue;
            ++scanned;
            CAPTURE(entry.path().string());
            const std::string code = repo_scan::stripComments(repo_scan::readFile(entry.path()));
            CHECK(code.find("registerQueryHandler") == std::string::npos);
            CHECK(code.find("registerCommandHandler") == std::string::npos);
            CHECK(code.find("subscribe<") == std::string::npos);
        }
        CHECK(scanned > 10u);

        const std::string controller = compactSource("VFEngine/graphics/controllers/AnimatorSystemController.cpp");
        // init() registers last, after the forwarders.
        CHECK(controller.find("registerSnapshotHandlers();}voidAnimatorSystemController::cleanUp(){") != std::string::npos);
        const std::size_t cleanUp = controller.find("voidAnimatorSystemController::cleanUp(){");
        REQUIRE(cleanUp != std::string::npos);
        const std::size_t unregister = controller.find("unregisterSnapshotHandlers();", cleanUp);
        const std::size_t forwardersCleared = controller.find("forwarders.clear();", cleanUp);
        REQUIRE(unregister != std::string::npos);
        REQUIRE(forwardersCleared != std::string::npos);
        CHECK(unregister < forwardersCleared);

        const std::string handlers = compactSource("VFEngine/graphics/controllers/AnimatorSystemControllerEvents.cpp");
        CHECK(handlers.find("voidAnimatorSystemController::registerSnapshotHandlers(){") != std::string::npos);
        CHECK(handlers.find("voidAnimatorSystemController::unregisterSnapshotHandlers(){") != std::string::npos);
    }
}
