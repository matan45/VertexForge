#include <doctest.h>

#include <animation/AnimationLayerStack.hpp>
#include <animation/RuntimeAnimatorSystem.hpp>
#include <physics/BonePoseMath.hpp>

#include <cstddef>
#include <string>
#include <vector>

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

// Every ragdoll path places its bodies with boneWorldTransforms() + withoutScale(), also under a parent (VK-1883) and
// for a mesh with a root transform (VK-1884), and reads them back with ragdollPalette() (VK-1876). The pair must be exact
// inverses, or the character jumps when it goes limp. The bodies start on a pose evaluated at that moment (VK-1882),
// sockets follow them (VK-1880), and every entry is one mode change (VK-1877, VK-1881). Core needs Jolt, so its half is
// pinned as source text.

namespace
{
    using namespace animation_fixtures;

    glm::mat4 moved(const glm::vec3& by)
    {
        return glm::translate(glm::mat4(1.0f), by);
    }

    glm::mat4 turned(float angle, const glm::vec3& axis)
    {
        return glm::mat4_cast(glm::angleAxis(angle, glm::normalize(axis)));
    }

    bool sameMatrix(const glm::mat4& a, const glm::mat4& b, float tolerance = 1e-3f)
    {
        for (int column = 0; column < 4; ++column)
            if (!closeTo(glm::vec3(a[column]), glm::vec3(b[column]), tolerance))
                return false;
        return true;
    }

    // Armature (no body) -> Hips (body) -> Arm (body) -> Finger (no body). The bind poses hold an import scale of 0.01.
    struct Rig
    {
        std::vector<int> parents = {-1, 0, 1, 2};
        std::vector<int> physicsToAnim = {1, 2};
        std::vector<glm::mat4> bind;
        std::vector<glm::mat4> inverseBind;
        std::vector<glm::mat4> animated;

        Rig()
        {
            const glm::mat4 imported = glm::scale(glm::mat4(1.0f), glm::vec3(0.01f));
            bind = {turned(-1.57f, {1.0f, 0.0f, 0.0f}) * imported,
                    moved({0.0f, 1.0f, 0.0f}) * turned(0.4f, {1.0f, 2.0f, 0.5f}) * imported,
                    moved({0.4f, 1.5f, 0.1f}) * turned(1.1f, {0.0f, 1.0f, 1.0f}) * imported,
                    moved({0.8f, 1.5f, 0.1f}) * turned(-0.6f, {1.0f, 0.0f, 1.0f}) * imported};
            for (const glm::mat4& pose : bind)
                inverseBind.push_back(glm::inverse(pose));
            animated = {turned(0.1f, {0.0f, 1.0f, 0.0f}),
                        moved({0.2f, 0.1f, 0.3f}) * turned(0.5f, {0.0f, 1.0f, 0.0f}),
                        moved({0.1f, 0.4f, 0.2f}) * turned(0.9f, {1.0f, 0.0f, 0.3f}),
                        moved({0.0f, 0.6f, 0.2f}) * turned(1.3f, {1.0f, 0.2f, 0.3f})};
        }

        // What the ragdoll is spawned with: rigid bodies on the drawn bones.
        std::vector<glm::mat4> bodies(const std::vector<glm::mat4>& palette, const glm::mat4& entity) const
        {
            const auto bones = ::physics::boneWorldTransforms(palette, bind, entity);
            std::vector<glm::mat4> result;
            for (int bone : physicsToAnim)
                result.push_back(::physics::withoutScale(bones[bone]));
            return result;
        }

        std::vector<glm::mat4> drawn(const std::vector<glm::mat4>& bodyWorlds, const std::vector<glm::mat4>& palette,
                                     const glm::mat4& entity) const
        {
            return ::physics::ragdollPalette(bodyWorlds, physicsToAnim, parents, bind, inverseBind, palette, entity);
        }
    };

    bool samePalette(const std::vector<glm::mat4>& a, const std::vector<glm::mat4>& b)
    {
        if (a.size() != b.size())
            return false;
        for (std::size_t bone = 0; bone < a.size(); ++bone)
            if (!sameMatrix(a[bone], b[bone], 1e-5f))
                return false;
        return true;
    }

    // The rig clip on a state with one event, at the given speed.
    animator::AnimationLayerData rigLayer(float speed)
    {
        animator::AnimationLayerData layer;
        animator::AnimatorState state;
        state.id = 1;
        state.name = "Only";
        state.animationRef = clipRef(0xD1ull, "rig");
        state.loop = true;
        state.playbackSpeed = speed;
        state.events = {{"Step", 0.25f, ""}};
        layer.graph.states.push_back(state);
        layer.graph.defaultStateId = 1;
        return layer;
    }
}

TEST_SUITE("Ragdoll pose space")
{
    TEST_CASE("VK-1876 a transform without its scale keeps its position and rotation")
    {
        const glm::mat4 rigid = moved({3.0f, -2.0f, 5.0f}) * turned(0.8f, {1.0f, 2.0f, 3.0f});
        CHECK(sameMatrix(::physics::withoutScale(rigid * glm::scale(glm::mat4(1.0f), glm::vec3(0.01f, 2.0f, 30.0f))), rigid, 1e-5f));
        CHECK(::physics::withoutScale(rigid)[3].w == 1.0f);
    }

    TEST_CASE("VK-1876 VK-1883 a ragdoll at the moment it spawns is drawn exactly like the animation")
    {
        const Rig rig;
        const glm::mat4 placed = moved({10.0f, 2.0f, -5.0f}) * turned(2.1f, {0.2f, 1.0f, 0.1f});
        glm::mat4 entity(1.0f);
        SUBCASE("at the origin") {}
        SUBCASE("moved and turned") { entity = placed; }
        SUBCASE("under a moved and turned parent") { entity = moved({-20.0f, 0.0f, 7.0f}) * turned(-0.7f, {0.0f, 1.0f, 0.0f}) * placed; }
        SUBCASE("scaled up") { entity = placed * glm::scale(glm::mat4(1.0f), glm::vec3(2.5f)); }
        SUBCASE("scaled down") { entity = placed * glm::scale(glm::mat4(1.0f), glm::vec3(0.02f)); }
        SUBCASE("mirrored") { entity = placed * glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f)); }

        const auto palette = rig.drawn(rig.bodies(rig.animated, entity), rig.animated, entity);
        REQUIRE(palette.size() == 4u);
        for (std::size_t bone = 0; bone < palette.size(); ++bone)
        {
            CAPTURE(bone);
            CHECK(sameMatrix(palette[bone], rig.animated[bone]));
        }
    }

    TEST_CASE("VK-1876 a bone is drawn where its body is, and the bones without a body follow it")
    {
        const Rig rig;
        const glm::mat4 entity = moved({10.0f, 2.0f, -5.0f}) * turned(1.2f, {0.0f, 1.0f, 0.0f}) *
                                 glm::scale(glm::mat4(1.0f), glm::vec3(2.0f));
        auto bodies = rig.bodies(rig.animated, entity);
        const glm::mat4 fall = moved({1.0f, -3.0f, 0.5f}) * turned(0.6f, {1.0f, 0.0f, 0.0f});
        bodies[1] = fall * bodies[1]; // only the arm

        const auto palette = rig.drawn(bodies, rig.animated, entity);
        const auto before = ::physics::boneWorldTransforms(rig.animated, rig.bind, entity);
        const auto after = ::physics::boneWorldTransforms(palette, rig.bind, entity);
        CHECK(sameMatrix(after[0], before[0]));
        CHECK(sameMatrix(after[1], before[1]));
        CHECK(sameMatrix(after[2], fall * before[2]));
        CHECK(sameMatrix(after[3], fall * before[3])); // the finger keeps its offset from the arm
    }

    TEST_CASE("VK-1876 a missing or short animated palette means the bind pose")
    {
        const Rig rig;
        const glm::mat4 entity = moved({4.0f, 0.0f, 1.0f});
        const auto none = rig.drawn(rig.bodies({}, entity), {}, entity);
        REQUIRE(none.size() == 4u);
        for (const glm::mat4& bone : none)
            CHECK(sameMatrix(bone, glm::mat4(1.0f)));

        const std::vector<glm::mat4> two(rig.animated.begin(), rig.animated.begin() + 2);
        CHECK(rig.drawn(rig.bodies(two, entity), two, entity).size() == 4u);
    }

    TEST_CASE("VK-1876 an entity scaled to nothing keeps the animated palette instead of dividing by zero")
    {
        const Rig rig;
        const auto palette = rig.drawn(rig.bodies(rig.animated, glm::mat4(1.0f)), rig.animated,
                                       glm::scale(glm::mat4(1.0f), glm::vec3(0.0f)));
        REQUIRE(palette.size() == 4u);
        CHECK(sameMatrix(palette[2], rig.animated[2]));
    }

    TEST_CASE("VK-1883 VK-1884 Core places ragdolls in the world and gameplay bodies in local space")
    {
        const std::string converter = compactSource("VFEngine/core/physics/PhysicsSkeletonConverter.cpp");
        // The bind poses are in mesh space already.
        CHECK(countOf(converter, "globalInverseTransform") == 0u);
        CHECK(countOf(converter, "::physics::withoutScale(boneWorlds[animIdx])") == 1u);
        const std::string builder = compactSource("VFEngine/core/physics/RagdollSettingsBuilder.cpp");
        CHECK(countOf(builder, "::physics::withoutScale(entityWorld*skeletonData.bindPoses[animBoneIdx])") == 1u);

        const std::string adapter = compactSource("VFEngine/core/adapters/physics/PhysicsAdapterAnimationOps.cpp");
        CHECK(countOf(adapter, "PhysicsSkeletonConverter::buildWorldPose(") == 2u);
        // The helper itself, destroyPhysicsAnimation, and the restore after a ragdoll.
        CHECK(countOf(adapter, "getGameplayBodyTransform(") == 3u);
        CHECK(countOf(adapter, "outPosition=transform.position;") == 1u);
    }

    TEST_CASE("VK-1882 the pose is evaluated before the bodies are placed on it")
    {
        const std::string adapter = compactSource("VFEngine/core/adapters/physics/PhysicsAdapterAnimationOps.cpp");
        const std::string evaluate = "if(oldMode==types::PhysicsAnimationMode::Animated)animation::RuntimeAnimatorSystem::instance().evaluatePoseNow(enttEntity);";
        CHECK(countOf(adapter, evaluate) == 1u);
        CHECK(adapter.find(evaluate) < adapter.find("physicsWorld->transitionToRagdoll("));
    }

    TEST_CASE("VK-1881 a ragdoll enters the simulation in one place, which registers its bones")
    {
        const std::string ragdolls = compactSource("VFEngine/core/physics/PhysicsRagdollManager.cpp");
        CHECK(countOf(ragdolls, "AddToPhysicsSystem(") == 1u);
        CHECK(countOf(ragdolls, "activateRagdoll(entityId);it->second.ragdoll->SetPose(currentPose);") == 1u);
        CHECK(countOf(ragdolls, "ragdoll->SetLinearAndAngularVelocity(JPH::Vec3::sZero(),JPH::Vec3::sZero());") == 1u);
        // Built is not active.
        CHECK(countOf(ragdolls, "returnit!=entityRagdolls.end()&&it->second.inSystem;") == 1u);
        const std::string adapter = compactSource("VFEngine/core/adapters/physics/PhysicsAdapterAnimationOps.cpp");
        CHECK(countOf(adapter, "returnphysicsWorld&&physicsWorld->isRagdollActive(entity.id);") == 1u);
    }

    TEST_CASE("the root of a powered ragdoll is driven with the length of the physics step")
    {
        const std::string world = compactSource("VFEngine/core/physics/PhysicsWorld.cpp");
        CHECK(countOf(world, "ragdollManager.stepRagdollRoots(deltaTime);ragdollManager.stepKinematicBones(deltaTime);") == 1u);
        const std::string ragdolls = compactSource("VFEngine/core/physics/PhysicsRagdollManager.cpp");
        CHECK(countOf(ragdolls, "(drive.strength/stepDeltaTime)") == 1u);
        CHECK(countOf(ragdolls, ".GetAngularVelocity(stepDeltaTime)") == 1u);
        // Deactivated, motors off, or nothing to follow: the root is free again.
        CHECK(countOf(ragdolls, "rootDrive.reset();") == 2u);
        CHECK(countOf(ragdolls, "drive.reset();return;") == 1u);
        // A hit on the root keeps its one step.
        CHECK(countOf(ragdolls, "rootDrive->impulsed=true;") == 2u);
    }

    TEST_CASE("VK-1877 VK-1881 every mode change goes through setPhysicsAnimationMode")
    {
        const std::string service = compactSource("VFEngine/services/impl/physics/PhysicsAnimationServiceImpl.cpp");
        CHECK(countOf(service, "setMode(entity,types::PhysicsAnimationMode::Ragdoll);") == 1u);
        CHECK(countOf(service, "if(::physics::usesRagdollBodies(getMode(entity)))setMode(entity,types::PhysicsAnimationMode::Animated);") == 1u);
        CHECK(countOf(service, "currentMode=") == 0u);

        const std::string play = compactSource("VFEngine/services/impl/physics/PhysicsPlayModeHandler.cpp");
        CHECK(countOf(play, "physAnimComp.currentMode=types::PhysicsAnimationMode::Animated;"
                            "physicsProvider->setPhysicsAnimationMode(handle,physAnimComp.config.defaultMode);") == 1u);
        CHECK(countOf(play, "createKinematicBones(") == 0u);
    }

    TEST_CASE("VK-1882 a pose evaluated on demand is the one update() would have shown, and nothing else moves")
    {
        const resource::SkeletonData skeleton = makeRigSkeleton();
        const resource::AnimationData clip = makeRigClip();
        const auto loader = [&clip](const std::string&) -> const resource::AnimationData* { return &clip; };

        animator::AnimatorData data;
        data.layers.push_back(rigLayer(1.0f));
        bool rootMotion = false;
        SUBCASE("one layer") {}
        SUBCASE("root motion") { rootMotion = true; }
        SUBCASE("an overlay layer") { data.layers.push_back(rigLayer(0.5f)); }

        animation::AnimationLayerStack posed;
        animation::AnimationLayerStack hidden;
        for (animation::AnimationLayerStack* stack : {&posed, &hidden})
        {
            stack->initialize(data, &skeleton, loader);
            stack->setRootMotionEnabled(rootMotion);
            stack->setLayerWeight(1, 0.5f); // ignored without an overlay
            stack->update(0.1f);
        }

        posed.update(0.3f);
        hidden.advanceWithoutPose(0.3f); // off screen
        CHECK_FALSE(samePalette(hidden.getBoneMatrices(), posed.getBoneMatrices()));

        hidden.evaluatePoseNow();
        CHECK(samePalette(hidden.getBoneMatrices(), posed.getBoneMatrices()));
        CHECK(machineStateDiff(hidden.getBaseStateMachine()->getMachineState(), posed.getBaseStateMachine()->getMachineState()) == "");
        CHECK(firedNames(*hidden.getBaseStateMachine()) == std::vector<std::string>{"Step"});
        CHECK(hidden.getFiredEvents().size() == posed.getFiredEvents().size());
        const glm::vec3 delta = posed.consumeRootMotionDelta();
        CHECK(closeTo(hidden.consumeRootMotionDelta(), delta));
        CHECK((glm::length(delta) > 0.01f) == rootMotion);

        // The next frame, over the loop point, continues as if nothing had happened.
        posed.update(0.8f);
        hidden.update(0.8f);
        CHECK(samePalette(hidden.getBoneMatrices(), posed.getBoneMatrices()));
        CHECK(firedNames(*hidden.getBaseStateMachine()) == firedNames(*posed.getBaseStateMachine()));
        CHECK(closeTo(hidden.consumeRootMotionDelta(), posed.consumeRootMotionDelta()));
    }

    TEST_CASE("VK-1882 a pose evaluated after an instant transition keeps the motion of the state it left")
    {
        const ClipLibrary clips;
        const resource::SkeletonData skeleton = makeSkeleton();
        animator::AnimatorData data;
        data.graph = makeTwinGraph(false, 0.0f);

        animation::AnimatorStateMachine posed;
        animation::AnimatorStateMachine hidden;
        for (animation::AnimatorStateMachine* machine : {&posed, &hidden})
        {
            machine->initialize(data, &skeleton, clips.loader());
            machine->setRootMotionEnabled(true);
            machine->setBool("go", true);
            for (int i = 0; i < 12; ++i)
                machine->update(0.1f);
            REQUIRE(machine->getMachineState().currentStateId == 2u);
            REQUIRE_FALSE(machine->isBlending());
            machine->setBool("go", false);
            machine->setTrigger("back");
        }

        posed.update(0.1f);
        hidden.advanceWithoutPose(0.1f);
        hidden.evaluatePoseNow();
        REQUIRE(hidden.getMachineState().currentStateId == 1u);
        CHECK(machineStateDiff(hidden.getMachineState(), posed.getMachineState()) == "");
        CHECK(samePalette(hidden.getBoneMatrices(), posed.getBoneMatrices()));
        const glm::vec3 delta = posed.consumeRootMotionDelta();
        CHECK(delta.z > 0.1f); // Run moves along +Z, Walk along +X
        CHECK(closeTo(hidden.consumeRootMotionDelta(), delta));

        posed.update(0.1f);
        hidden.update(0.1f);
        CHECK(closeTo(hidden.consumeRootMotionDelta(), posed.consumeRootMotionDelta()));
    }

    TEST_CASE("VK-1882 without an animator there is nothing to evaluate")
    {
        CHECK_FALSE(animation::RuntimeAnimatorSystem::instance().evaluatePoseNow(entt::null));
        animation::AnimatorStateMachine machine;
        machine.evaluatePoseNow();
        CHECK(machine.getBoneMatrices().empty());
        animation::AnimationLayerStack stack;
        stack.evaluatePoseNow();
        CHECK(stack.getBoneMatrices().empty());
    }

    TEST_CASE("VK-1880 sockets follow the palette the ragdoll is drawn with")
    {
        const resource::SkeletonData skeleton = makeRigSkeleton();
        const resource::AnimationData clip = makeRigClip();
        animator::AnimatorData data;
        data.layers.push_back(rigLayer(1.0f));
        animation::AnimationLayerStack stack;
        stack.initialize(data, &skeleton, [&clip](const std::string&) -> const resource::AnimationData* { return &clip; });
        stack.update(0.2f);

        std::vector<animator::SocketDefinition> sockets(1);
        sockets[0].name = "Grip";
        sockets[0].boneIndex = 2;
        sockets[0].localPosition = glm::vec3(0.0f, 0.5f, 0.0f);

        std::vector<glm::mat4> animated;
        std::vector<glm::mat4> out;
        stack.computeSocketTransforms(sockets, animated);
        stack.computeSocketTransforms(sockets, stack.getBoneMatrices(), out);
        REQUIRE(animated.size() == 1u);
        REQUIRE(out.size() == 1u);
        CHECK(sameMatrix(out[0], animated[0], 1e-6f));

        std::vector<glm::mat4> ragdoll(3, glm::mat4(1.0f));
        ragdoll[2] = moved({5.0f, -1.0f, 0.0f});
        stack.computeSocketTransforms(sockets, ragdoll, out);
        REQUIRE(out.size() == 1u);
        CHECK(closeTo(glm::vec3(out[0][3]), glm::vec3(5.0f, -0.5f, 0.0f)));

        const std::string updater = compactSource("VFEngine/graphics/animation/SocketAttachmentUpdater.cpp");
        CHECK(countOf(updater, "if(physicsAnim&&!physicsAnim->overrideBoneMatrices.empty())"
                               "animator->computeSocketTransforms(skeleton->sockets,physicsAnim->overrideBoneMatrices,transforms);") == 1u);
    }

    TEST_CASE("VK-1881 leaving a ragdoll keeps its pose on screen, and only Animated blends out")
    {
        const std::string adapter = compactSource("VFEngine/core/adapters/physics/PhysicsAdapterAnimationOps.cpp");
        CHECK(countOf(adapter, "if(oldUsesRagdollBodies&&newMode==types::PhysicsAnimationMode::Animated&&!physAnimComp.overrideBoneMatrices.empty())"
                               "{physAnimComp.capturedPoseMatrices=physAnimComp.overrideBoneMatrices;physAnimComp.blendOutProgress=0.0f;}"
                               "else{physAnimComp.capturedPoseMatrices.clear();physAnimComp.blendOutProgress=1.0f;"
                               "if(!newUsesRagdollBodies)physAnimComp.overrideBoneMatrices.clear();}") == 1u);
        CHECK(countOf(adapter, "blendOutProgress=0.0f;") == 1u);
    }
}
