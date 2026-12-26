#include <doctest.h>

#include <animation/AnimationLayerStack.hpp>
#include <animation/RuntimeAnimatorSystem.hpp>
#include <physics/BonePoseMath.hpp>
#include <physics/RagdollSafety.hpp>

#include <cmath>
#include <string>
#include <vector>

#include "test_animation_fixtures.hpp" // pulls <windows.h>: keep it last

// VK-1851: physics read the base state machine's own palette. An instance-group follower and a throttled animator never
// update that one, and it holds no overlay layer and no IK, so kinematic bones, ragdoll spawns, powered targets and
// blends did not match the picture. The renderer and physics now read one palette, and kinematic bones are placed in
// the world from it. Core needs Jolt, so its half is pinned as source text.

namespace
{
    using namespace animation_fixtures;
    using animation::AnimationLayerStack;

    animator::AnimationLayerData clipLayer(uint64_t guid, const std::string& path)
    {
        animator::AnimationLayerData layer;
        animator::AnimatorState state;
        state.id = 1;
        state.name = "Only";
        state.animationRef = clipRef(guid, path);
        layer.graph.states.push_back(state);
        layer.graph.defaultStateId = 1;
        return layer;
    }

    glm::vec3 translationOf(const glm::mat4& m)
    {
        return glm::vec3(m[3]);
    }

    bool sameRotation(const glm::quat& a, const glm::quat& b)
    {
        return std::abs(glm::dot(a, b)) > 1.0f - 1e-5f;
    }
}

TEST_SUITE("VK-1851 drawn palette")
{
    TEST_CASE("VK-1851 the drawn palette is the composed one, or the initial pose before the first evaluation")
    {
        const ClipLibrary clips;
        const resource::SkeletonData skeleton = makeSkeleton();
        animator::AnimatorData data;
        data.layers.push_back(clipLayer(0xC1ull, "walk"));

        AnimationLayerStack stack;
        CHECK(stack.getDrawnBoneMatrices().empty());

        stack.initialize(data, &skeleton, clips.loader());
        REQUIRE(stack.getBoneMatrices().empty());
        REQUIRE(stack.getBaseStateMachine()->getBoneMatrices().size() == 1u);
        CHECK(&stack.getDrawnBoneMatrices() == &stack.getBaseStateMachine()->getBoneMatrices());

        stack.update(0.25f);
        CHECK(&stack.getDrawnBoneMatrices() == &stack.getBoneMatrices());

        // What IK or the LOD interpolation writes is drawn.
        stack.getMutableBoneMatrices()[0] = glm::translate(glm::mat4(1.0f), glm::vec3(9.0f));
        CHECK(closeTo(translationOf(stack.getDrawnBoneMatrices()[0]), glm::vec3(9.0f)));
    }

    TEST_CASE("VK-1851 a follower is drawn with its leader's palette while its own machine's stays behind")
    {
        const ClipLibrary clips;
        const resource::SkeletonData skeleton = makeSkeleton();
        animator::AnimatorData data;
        data.layers.push_back(clipLayer(0xC1ull, "walk"));

        AnimationLayerStack leader;
        AnimationLayerStack follower;
        leader.initialize(data, &skeleton, clips.loader());
        follower.initialize(data, &skeleton, clips.loader());

        // One frame of RuntimeAnimatorSystem::evaluateLeadersAndSync.
        leader.update(0.5f);
        follower.advanceWithoutPose(0.5f);
        follower.getMutableBoneMatrices() = leader.getBoneMatrices();

        const glm::vec3 drawn = translationOf(follower.getDrawnBoneMatrices()[0]);
        const glm::vec3 machine = translationOf(follower.getBaseStateMachine()->getBoneMatrices()[0]);
        CHECK(closeTo(drawn, translationOf(leader.getDrawnBoneMatrices()[0])));
        CHECK_FALSE(closeTo(drawn, machine, 0.1f));
    }

    TEST_CASE("VK-1851 the drawn palette contains the overlay layers")
    {
        const ClipLibrary clips;
        const resource::SkeletonData skeleton = makeSkeleton();
        animator::AnimatorData data;
        data.layers.push_back(clipLayer(0xC1ull, "walk"));
        data.layers.push_back(clipLayer(0xC4ull, "strafe"));

        AnimationLayerStack stack;
        stack.initialize(data, &skeleton, clips.loader());
        stack.update(0.5f);
        CHECK_FALSE(closeTo(translationOf(stack.getDrawnBoneMatrices()[0]),
                            translationOf(stack.getBaseStateMachine()->getBoneMatrices()[0]), 0.1f));
    }

    TEST_CASE("VK-1851 an entity without an animator has no drawn palette")
    {
        CHECK(animation::RuntimeAnimatorSystem::instance().findDrawnPalette(entt::null) == nullptr);
    }

    TEST_CASE("VK-1851 physics needs a pose every frame in the modes that read it")
    {
        using types::PhysicsAnimationMode;
        CHECK(::physics::needsPoseEveryFrame(PhysicsAnimationMode::Kinematic, 1.0f));
        CHECK(::physics::needsPoseEveryFrame(PhysicsAnimationMode::PoweredRagdoll, 1.0f));
        CHECK(::physics::needsPoseEveryFrame(PhysicsAnimationMode::Animated, 0.5f)); // blending out of a ragdoll
        CHECK_FALSE(::physics::needsPoseEveryFrame(PhysicsAnimationMode::Animated, 1.0f));
        CHECK_FALSE(::physics::needsPoseEveryFrame(PhysicsAnimationMode::Ragdoll, 1.0f));
        CHECK_FALSE(::physics::needsPoseEveryFrame(PhysicsAnimationMode::Ragdoll, 0.5f));
    }

    TEST_CASE("VK-1851 bone world transforms: entity * palette * bind pose")
    {
        const glm::quat boneTurn = glm::angleAxis(0.7f, glm::normalize(glm::vec3(1.0f, 2.0f, 0.5f)));
        const std::vector<glm::mat4> bindPoses = {
            glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 1.0f, 0.0f)) * glm::mat4_cast(boneTurn),
            glm::translate(glm::mat4(1.0f), glm::vec3(0.5f, 1.5f, 0.0f))};
        const std::vector<glm::mat4> bindPalette(2, glm::mat4(1.0f));
        const glm::quat entityTurn = glm::angleAxis(glm::half_pi<float>(), glm::vec3(0.0f, 1.0f, 0.0f));
        const glm::mat4 entity = glm::translate(glm::mat4(1.0f), glm::vec3(10.0f, 0.0f, 5.0f)) * glm::mat4_cast(entityTurn);

        SUBCASE("in the bind pose the bones stand where the entity puts them")
        {
            const auto world = ::physics::boneWorldTransforms(bindPalette, bindPoses, entity);
            REQUIRE(world.size() == 2u);
            CHECK(closeTo(translationOf(world[0]), glm::vec3(10.0f, 1.0f, 5.0f), 1e-4f));
            // +X turned a quarter about +Y is -Z.
            CHECK(closeTo(translationOf(world[1]), glm::vec3(10.0f, 1.5f, 4.5f), 1e-4f));
            CHECK(sameRotation(::physics::rotationWithoutScale(world[0]), entityTurn * boneTurn));
        }
        SUBCASE("a bone the palette does not cover stays in its bind pose")
        {
            const auto full = ::physics::boneWorldTransforms(bindPalette, bindPoses, entity);
            const auto none = ::physics::boneWorldTransforms({}, bindPoses, entity);
            REQUIRE(none.size() == 2u);
            CHECK(closeTo(translationOf(none[0]), translationOf(full[0]), 1e-4f));
            CHECK(closeTo(translationOf(none[1]), translationOf(full[1]), 1e-4f));
        }
        SUBCASE("a skinning matrix moves its bone in mesh space")
        {
            std::vector<glm::mat4> palette = bindPalette;
            palette[1] = glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 0.0f, 0.0f));
            const auto world = ::physics::boneWorldTransforms(palette, bindPoses, entity);
            CHECK(closeTo(translationOf(world[1]), glm::vec3(10.0f, 1.5f, 3.5f), 1e-4f));
        }
        SUBCASE("a parent and a scale move the bones without changing their rotation")
        {
            const glm::mat4 parent = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 100.0f));
            const glm::mat4 scaled = parent * entity * glm::scale(glm::mat4(1.0f), glm::vec3(2.0f));
            const auto world = ::physics::boneWorldTransforms(bindPalette, bindPoses, scaled);
            CHECK(closeTo(translationOf(world[0]), glm::vec3(10.0f, 2.0f, 105.0f), 1e-3f));
            CHECK(sameRotation(::physics::rotationWithoutScale(world[0]), entityTurn * boneTurn));
        }
    }

    TEST_CASE("VK-1851 the rotation of a degenerate or mirrored transform is a unit quaternion")
    {
        CHECK(sameRotation(::physics::rotationWithoutScale(glm::mat4(0.0f)), glm::quat(1.0f, 0.0f, 0.0f, 0.0f)));
        const glm::quat mirrored = ::physics::rotationWithoutScale(glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 2.0f, 3.0f)));
        CHECK(std::abs(glm::length(mirrored) - 1.0f) < 1e-5f);
    }

    TEST_CASE("VK-1851 the renderer and every physics branch read the drawn palette")
    {
        const std::string adapter = compactSource("VFEngine/core/adapters/physics/PhysicsAdapterAnimationOps.cpp");
        CHECK(countOf(adapter, "getBoneMatrices()") == 0u);
        CHECK(countOf(adapter, ".findDrawnPalette(entity)") == 1u);
        // Ragdoll spawn, kinematic bones, ragdoll fallback, powered targets, blend-out, and the helper itself.
        CHECK(countOf(adapter, "drawnPalette(") == 6u);

        const std::string scene = compactSource("VFEngine/graphics/render/gpudriven/GPUDrivenRendererScene.cpp");
        CHECK(countOf(scene, "animatorSystem.findDrawnPalette(entity)") == 1u);
        CHECK(countOf(scene, "->getBoneMatrices()") == 0u);

        const std::string converter = compactSource("VFEngine/core/physics/PhysicsSkeletonConverter.cpp");
        // The guard against a short palette lives in ragdollPalette (test_ragdoll_pose_space.cpp).
        CHECK(countOf(converter, "return::physics::ragdollPalette(") == 1u);
        CHECK(countOf(converter, "animatedPalette[") == 0u);
    }

    TEST_CASE("VK-1851 an animator physics reads is posed off screen and at any distance")
    {
        const std::string eval = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystemEval.cpp");
        CHECK(countOf(eval, "threading::assureStorages<components::WorldTransformComponent,components::PhysicsAnimationComponent>(registry);") == 1u);
        CHECK(countOf(eval, "::physics::needsPoseEveryFrame(physicsAnim->currentMode,physicsAnim->blendOutProgress);") == 1u);
        CHECK(countOf(eval, "constboolpinToLOD0=posedForPhysics||(navAgent&&navAgent->rootMotionDriven);") == 1u);
    }

    TEST_CASE("VK-1851 kinematic bones: world transforms, a teleport first, one move per physics step, no contact with their own character")
    {
        const std::string adapter = compactSource("VFEngine/core/adapters/physics/PhysicsAdapterAnimationOps.cpp");
        CHECK(countOf(adapter, "::physics::boneWorldTransforms(drawnPalette(entity),state.skeletonData.bindPoses,entityWorld)") == 1u);
        CHECK(countOf(adapter, "createKinematicBoneBodies(entity.id,state.buildResult);followDrawnPose(entity.id,state);") == 2u);
        // Leaving Kinematic: the bodies would drift on with their last velocity.
        CHECK(countOf(adapter, "followDrawnPose(entity.id,state);}else{physicsWorld->destroyKinematicBoneBodies(entity.id);}") == 1u);

        const std::string ragdolls = compactSource("VFEngine/core/physics/PhysicsRagdollManager.cpp");
        CHECK(countOf(ragdolls, "constboolteleport=targets.empty();targets.clear();") == 1u);
        CHECK(countOf(ragdolls, "if(!teleport)return;") == 1u);
        CHECK(countOf(ragdolls, "bodyInterface.SetPositionAndRotation(target.body,") == 1u);
        // The velocity comes from the length of the step that uses it. With the frame's delta the bones diverge above
        // twice the step rate.
        CHECK(countOf(ragdolls, "if(!(stepDeltaTime>0.0f)||entityBoneBodies.empty())return;") == 1u);
        CHECK(countOf(ragdolls, "bodyInterface.MoveKinematic(target.body,target.position,target.rotation,stepDeltaTime);") == 1u);
        CHECK(countOf(ragdolls, "MoveKinematic(") == 1u);
        const std::string world = compactSource("VFEngine/core/physics/PhysicsWorld.cpp");
        CHECK(countOf(world, "ragdollManager.stepKinematicBones(deltaTime);physicsSystem->Update(deltaTime,") == 1u);

        const std::string contacts = compactSource("VFEngine/core/physics/PhysicsContactListener.cpp");
        CHECK(countOf(contacts, "if(isBoneAgainstOwnCollider(inBody1,inBody2))returnJPH::ValidateResult::RejectAllContactsForThisBodyPair;") == 1u);

        const std::string characters = compactSource("VFEngine/core/physics/PhysicsCharacterManager.cpp");
        CHECK(countOf(characters, "constIgnoreOwnBonesFilterbodyFilter(entityId);") == 1u);
    }
}
