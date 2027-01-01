#include "PhysicsAdapter.hpp"
#include "../../physics/PhysicsSkeletonConverter.hpp"
#include "../../physics/RagdollSettingsBuilder.hpp"
#include "../../graphics/animation/RuntimeAnimatorSystem.hpp"
#include "../../graphics/animation/AnimatorStateMachine.hpp"
#include "../../services/events/physics/PhysicsAnimationEvents.hpp"
#include "../../services/events/EventDispatcher.hpp"
#include "../../services/events/PendingNotifications.hpp"
#include "components/PhysicsAnimationComponent.hpp"
#include "components/Components.hpp"
#include "math/TransformUtils.hpp"
#include "physics/BonePoseMath.hpp"
#include "physics/RagdollSafety.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/HierarchyMatrix.hpp"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <algorithm>

#include "print/Log.hpp"
namespace core
{
    namespace
    {
        // Lightweight pose blend for mode transitions; both inputs are skinning matrices
        std::vector<glm::mat4> blendPoseMatrices(const std::vector<glm::mat4>& from,
                                                 const std::vector<glm::mat4>& to, float t)
        {
            size_t count = std::min(from.size(), to.size());
            std::vector<glm::mat4> result(count);
            for (size_t i = 0; i < count; ++i)
            {
                glm::vec3 fromScale(glm::length(glm::vec3(from[i][0])), glm::length(glm::vec3(from[i][1])),
                                    glm::length(glm::vec3(from[i][2])));
                glm::vec3 toScale(glm::length(glm::vec3(to[i][0])), glm::length(glm::vec3(to[i][1])),
                                  glm::length(glm::vec3(to[i][2])));

                glm::quat fromRot = glm::normalize(glm::quat_cast(from[i]));
                glm::quat toRot = glm::normalize(glm::quat_cast(to[i]));

                glm::vec3 position = glm::mix(glm::vec3(from[i][3]), glm::vec3(to[i][3]), t);
                glm::quat rotation = glm::slerp(fromRot, toRot, t);
                glm::vec3 scale = glm::mix(fromScale, toScale, t);

                result[i] = glm::translate(glm::mat4(1.0f), position) * glm::mat4_cast(rotation) *
                            glm::scale(glm::mat4(1.0f), scale);
            }
            return result;
        }

        // VK-1851: the palette the entity is drawn with, never the base state machine's own: a follower or a throttled
        // animator leaves that one stale, and it has no overlay layers or IK. Empty without a pose. Do not store it.
        const std::vector<glm::mat4>& drawnPalette(entt::entity entity)
        {
            static const std::vector<glm::mat4> noPose;
            const auto* palette = animation::RuntimeAnimatorSystem::instance().findDrawnPalette(entity);
            return palette ? *palette : noPose;
        }

        float smoothstep01(float t)
        {
            t = std::clamp(t, 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        // VK-1883: the entity's LOCAL transform, on purpose. Gameplay bodies are created from it and synced back to it
        // (PhysicsPlayModeEnter, syncStandardPhysicsEntity), so it is where a suspended one must return. Bones and
        // ragdolls live in the world: they use scene::composeWorldMatrix.
        void getGameplayBodyTransform(entt::registry& registry, entt::entity entity,
                                      glm::vec3& outPosition, glm::quat& outRotation)
        {
            outPosition = glm::vec3(0.0f);
            outRotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
            if (registry.valid(entity) && registry.all_of<components::TransformComponent>(entity))
            {
                const auto& transform = registry.get<components::TransformComponent>(entity);
                outPosition = transform.position;
                outRotation = math::quatFromEulerDegrees(transform.rotation);
            }
        }
    }

    bool PhysicsAdapter::createPhysicsAnimation(services::EntityHandle entity,
                                                 const types::PhysicsAnimationConfig& config,
                                                 const resource::SkeletonData& skeletonData)
    {
        if (!physicsWorld) return false;

        const auto enttEntity = static_cast<entt::entity>(static_cast<uint32_t>(entity.id));
        const glm::mat4 entityWorld = scene::composeWorldMatrix(scene::EntityRegistry::getRegistry(), enttEntity);
        auto buildResult = physics::RagdollSettingsBuilder::build(config, skeletonData, entityWorld);
        if (!buildResult.success)
        {
            vfLogWarning("Failed to build ragdoll settings for entity {}: {}", entity.id, buildResult.errorMessage);
            return false;
        }

        if (!physicsWorld->createRagdoll(entity.id, buildResult))
        {
            vfLogWarning("Failed to create ragdoll in PhysicsWorld for entity {}", entity.id);
            return false;
        }

        PhysicsAnimationState state;
        state.buildResult = std::move(buildResult);
        state.skeletonData = skeletonData;
        resolveMotorProfile(state, config);
        physicsAnimationEntities[entity.id] = std::move(state);

        return true;
    }

    void PhysicsAdapter::resolveMotorProfile(PhysicsAnimationState& state,
                                              const types::PhysicsAnimationConfig& config) const
    {
        const auto& conversion = state.buildResult.skeletonConversion;
        size_t boneCount = conversion.physicsToAnimBoneIndex.size();
        state.profileStrengths.assign(boneCount, config.defaultMotorStrength);
        state.maxTorques.assign(boneCount, config.defaultMotorMaxTorque);

        for (size_t i = 0; i < boneCount; ++i)
        {
            int animIdx = conversion.physicsToAnimBoneIndex[i];
            if (animIdx < 0 || animIdx >= static_cast<int>(state.skeletonData.bones.size())) continue;

            const types::BoneMotorSettings* motor =
                config.findBoneMotor(state.skeletonData.bones[animIdx].name);
            if (motor)
            {
                state.profileStrengths[i] = std::clamp(motor->strength, 0.0f, 1.0f);
                state.maxTorques[i] = motor->maxTorque;
            }
        }
    }

    void PhysicsAdapter::destroyPhysicsAnimation(services::EntityHandle entity)
    {
        if (!physicsWorld) return;
        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = static_cast<entt::entity>(static_cast<uint32_t>(entity.id));
        glm::vec3 entityPos;
        glm::quat entityRot;
        const bool canResyncGameplayBody =
            registry.valid(enttEntity) && registry.all_of<components::TransformComponent>(enttEntity);
        if (canResyncGameplayBody)
            getGameplayBodyTransform(registry, enttEntity, entityPos, entityRot);

        physicsWorld->destroyKinematicBoneBodies(entity.id);
        physicsWorld->destroyRagdoll(entity.id);
        if (canResyncGameplayBody)
            physicsWorld->setEntityRigidBodyTransform(entity.id, entityPos, entityRot);
        physicsWorld->setEntityRigidBodyEnabled(entity.id, true);
        physicsAnimationEntities.erase(entity.id);
    }

    bool PhysicsAdapter::hasPhysicsAnimation(services::EntityHandle entity) const
    {
        return physicsAnimationEntities.contains(entity.id);
    }

    bool PhysicsAdapter::isRagdollActive(services::EntityHandle entity) const
    {
        return physicsWorld && physicsWorld->isRagdollActive(entity.id);
    }

    void PhysicsAdapter::applyRagdollImpulse(services::EntityHandle entity, const glm::vec3& impulse)
    {
        if (physicsWorld) physicsWorld->applyRagdollImpulse(entity.id, impulse);
    }

    void PhysicsAdapter::applyRagdollBoneImpulse(services::EntityHandle entity, int animBoneIndex,
                                                  const glm::vec3& impulse)
    {
        if (!physicsWorld) return;
        auto it = physicsAnimationEntities.find(entity.id);
        if (it == physicsAnimationEntities.end()) return;

        const auto& convMap = it->second.buildResult.skeletonConversion.animToPhysicsBoneIndex;
        auto mapIt = convMap.find(animBoneIndex);
        if (mapIt == convMap.end()) return;

        physicsWorld->applyRagdollBoneImpulse(entity.id, mapIt->second, impulse);
    }

    void PhysicsAdapter::setPhysicsAnimationMode(services::EntityHandle entity,
                                                  types::PhysicsAnimationMode newMode)
    {
        if (!physicsWorld) return;
        auto it = physicsAnimationEntities.find(entity.id);
        if (it == physicsAnimationEntities.end()) return;
        auto& state = it->second;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = static_cast<entt::entity>(static_cast<uint32_t>(entity.id));
        if (!registry.valid(enttEntity) ||
            !registry.all_of<components::PhysicsAnimationComponent>(enttEntity))
            return;

        auto& physAnimComp = registry.get<components::PhysicsAnimationComponent>(enttEntity);
        types::PhysicsAnimationMode oldMode = physAnimComp.currentMode;
        if (oldMode == newMode) return;

        // VK-1882: an animated character off screen or far away holds the pose it was last drawn with. The bodies must
        // start at the pose it has now.
        if (oldMode == types::PhysicsAnimationMode::Animated)
            animation::RuntimeAnimatorSystem::instance().evaluatePoseNow(enttEntity);

        auto* animator = animation::RuntimeAnimatorSystem::instance().getAnimator(enttEntity);

        bool oldUsesRagdollBodies = ::physics::usesRagdollBodies(oldMode);
        bool newUsesRagdollBodies = ::physics::usesRagdollBodies(newMode);

        if (!oldUsesRagdollBodies && newUsesRagdollBodies)
        {
            // Spawn the ragdoll on the drawn pose, or the bind pose without one (VK-1883, VK-1884)
            const auto& conversion = state.buildResult.skeletonConversion;
            const glm::mat4 entityWorld = scene::composeWorldMatrix(registry, enttEntity);
            physicsWorld->transitionToRagdoll(
                entity.id,
                physics::PhysicsSkeletonConverter::buildWorldPose(
                    conversion.physicsSkeleton,
                    ::physics::boneWorldTransforms(drawnPalette(enttEntity), state.skeletonData.bindPoses, entityWorld),
                    conversion.physicsToAnimBoneIndex, glm::vec3(entityWorld[3])));
        }
        else if (oldUsesRagdollBodies && !newUsesRagdollBodies)
        {
            physicsWorld->deactivateRagdoll(entity.id);
            if (newMode == types::PhysicsAnimationMode::Kinematic)
            {
                physicsWorld->createKinematicBoneBodies(entity.id, state.buildResult);
                followDrawnPose(entity.id, state);
            }
        }
        else if (!oldUsesRagdollBodies && !newUsesRagdollBodies)
        {
            if (newMode == types::PhysicsAnimationMode::Kinematic)
            {
                physicsWorld->createKinematicBoneBodies(entity.id, state.buildResult);
                followDrawnPose(entity.id, state);
            }
            else
            {
                // Kinematic -> Animated: nothing moves the bone bodies any more, and they would keep their last velocity.
                physicsWorld->destroyKinematicBoneBodies(entity.id);
            }
        }

        // VK-1437 fix #A: suspend the entity's gameplay collider while it is in a ragdoll mode and
        // restore it when leaving, so the ragdoll bones don't fight a coexisting capsule.
        switch (::physics::colliderActionForModeChange(oldMode, newMode))
        {
        case ::physics::GameplayColliderAction::Suspend: physicsWorld->setEntityRigidBodyEnabled(entity.id, false); break;
        case ::physics::GameplayColliderAction::Restore:
        {
            glm::vec3 bodyPosition;
            glm::quat bodyRotation;
            getGameplayBodyTransform(registry, enttEntity, bodyPosition, bodyRotation);
            physicsWorld->setEntityRigidBodyTransform(entity.id, bodyPosition, bodyRotation);
            physicsWorld->setEntityRigidBodyEnabled(entity.id, true);
            break;
        }
        case ::physics::GameplayColliderAction::None: break;
        }

        // PoweredRagdoll <-> Ragdoll: bodies stay in place, only motors change below

        if (newMode == types::PhysicsAnimationMode::Ragdoll)
        {
            physicsWorld->setRagdollMotorsOff(entity.id);
            if (animator) animator->pause();
        }
        else
        {
            // Powered ragdoll needs the animator producing target poses every frame
            if (animator) animator->play();
        }

        if (newUsesRagdollBodies)
        {
            state.settleFrames = 0;
            state.settledNotified = false;
            physAnimComp.ragdollSettled = false;
        }
        if (newMode == types::PhysicsAnimationMode::PoweredRagdoll)
        {
            state.blendInProgress = oldMode == types::PhysicsAnimationMode::Ragdoll ? 1.0f : 0.0f;
        }
        if (oldUsesRagdollBodies && newMode == types::PhysicsAnimationMode::Animated &&
            !physAnimComp.overrideBoneMatrices.empty())
        {
            // Crossfade from the last physics-driven pose. The override stays, so that pose is still drawn until
            // updatePhysicsAnimations blends from it; clearing it showed the animated pose for one frame (VK-1881).
            physAnimComp.capturedPoseMatrices = physAnimComp.overrideBoneMatrices;
            physAnimComp.blendOutProgress = 0.0f;
        }
        else
        {
            // Only Animated blends out. A blend left unfinished here would run at the next return to Animated.
            physAnimComp.capturedPoseMatrices.clear();
            physAnimComp.blendOutProgress = 1.0f;
            if (!newUsesRagdollBodies)
                physAnimComp.overrideBoneMatrices.clear();
        }

        physAnimComp.currentMode = newMode;
    }

    void PhysicsAdapter::setBoneMotorStrength(services::EntityHandle entity, const std::string& boneName,
                                               float strength)
    {
        auto it = physicsAnimationEntities.find(entity.id);
        if (it == physicsAnimationEntities.end()) return;
        auto& state = it->second;

        int animIdx = state.skeletonData.getBoneIndex(boneName);
        if (animIdx < 0) return;

        const auto& convMap = state.buildResult.skeletonConversion.animToPhysicsBoneIndex;
        auto mapIt = convMap.find(animIdx);
        if (mapIt == convMap.end()) return;

        if (mapIt->second >= 0 && mapIt->second < static_cast<int>(state.profileStrengths.size()))
        {
            state.profileStrengths[mapIt->second] = std::clamp(strength, 0.0f, 1.0f);
        }
    }

    void PhysicsAdapter::setGlobalMotorStrength(services::EntityHandle entity, float strength)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = static_cast<entt::entity>(static_cast<uint32_t>(entity.id));
        if (registry.valid(enttEntity) &&
            registry.all_of<components::PhysicsAnimationComponent>(enttEntity))
        {
            registry.get<components::PhysicsAnimationComponent>(enttEntity).globalMotorStrength =
                std::clamp(strength, 0.0f, 1.0f);
        }
    }

    void PhysicsAdapter::applyHitReaction(services::EntityHandle entity, const std::string& boneName,
                                           const glm::vec3& impulse, float recoverTime)
    {
        if (!physicsWorld) return;
        auto it = physicsAnimationEntities.find(entity.id);
        if (it == physicsAnimationEntities.end()) return;
        auto& state = it->second;

        int animIdx = state.skeletonData.getBoneIndex(boneName);
        if (animIdx < 0) return;

        const auto& conversion = state.buildResult.skeletonConversion;
        auto mapIt = conversion.animToPhysicsBoneIndex.find(animIdx);
        if (mapIt == conversion.animToPhysicsBoneIndex.end()) return;
        int physicsBone = mapIt->second;

        physicsWorld->applyRagdollBoneImpulse(entity.id, physicsBone, impulse);

        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = static_cast<entt::entity>(static_cast<uint32_t>(entity.id));
        if (!registry.valid(enttEntity) ||
            !registry.all_of<components::PhysicsAnimationComponent>(enttEntity))
            return;
        auto& physAnimComp = registry.get<components::PhysicsAnimationComponent>(enttEntity);
        const auto& hitConfig = physAnimComp.config.hitReaction;

        // Parent indices of the physics skeleton, for descendant chain resolution
        const JPH::Skeleton* physicsSkeleton = conversion.physicsSkeleton;
        std::vector<int> parentIndices(physicsSkeleton->GetJointCount());
        for (int i = 0; i < physicsSkeleton->GetJointCount(); ++i)
            parentIndices[i] = physicsSkeleton->GetJoint(i).mParentJointIndex;

        ::physics::HitReactionInstance instance;
        instance.affectedPhysicsBones =
            ::physics::HitReactionState::resolveChain(physicsBone, parentIndices, hitConfig.chainDepth);
        instance.recoverTime = recoverTime >= 0.0f ? recoverTime : hitConfig.defaultRecoverTime;
        instance.dipStrength = std::clamp(hitConfig.strengthDip, 0.0f, 1.0f);
        state.hitReactions.active.push_back(std::move(instance));

        state.settleFrames = 0;
        state.settledNotified = false;
        physAnimComp.ragdollSettled = false;
    }

    bool PhysicsAdapter::isRagdollSettled(services::EntityHandle entity) const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto enttEntity = static_cast<entt::entity>(static_cast<uint32_t>(entity.id));
        if (registry.valid(enttEntity) &&
            registry.all_of<components::PhysicsAnimationComponent>(enttEntity))
        {
            return registry.get<components::PhysicsAnimationComponent>(enttEntity).ragdollSettled;
        }
        return false;
    }

    void PhysicsAdapter::followDrawnPose(uint64_t entityId, const PhysicsAnimationState& state)
    {
        const auto entity = static_cast<entt::entity>(static_cast<uint32_t>(entityId));
        const glm::mat4 entityWorld = scene::composeWorldMatrix(scene::EntityRegistry::getRegistry(), entity);
        physicsWorld->updateKinematicBonePoses(
            entityId,
            ::physics::boneWorldTransforms(drawnPalette(entity), state.skeletonData.bindPoses, entityWorld),
            state.buildResult.skeletonConversion.physicsToAnimBoneIndex);
    }

    void PhysicsAdapter::updatePhysicsAnimations(float deltaTime)
    {
        if (!physicsWorld || physicsAnimationEntities.empty()) return;

        auto& registry = scene::EntityRegistry::getRegistry();

        ::events::PendingNotifications notifications;
        for (auto& [entityId, state] : physicsAnimationEntities)
        {
            auto entity = static_cast<entt::entity>(static_cast<uint32_t>(entityId));
            if (!registry.valid(entity)) continue;
            if (!registry.all_of<components::PhysicsAnimationComponent>(entity)) continue;

            auto& physAnimComp = registry.get<components::PhysicsAnimationComponent>(entity);
            if (!physAnimComp.isInitialized) continue;

            if (physAnimComp.currentMode == types::PhysicsAnimationMode::Kinematic)
            {
                followDrawnPose(entityId, state);
            }
            else if (physAnimComp.currentMode == types::PhysicsAnimationMode::Ragdoll)
            {
                const auto& conversion = state.buildResult.skeletonConversion;
                JPH::SkeletonPose ragdollPose;
                ragdollPose.SetSkeleton(conversion.physicsSkeleton);

                if (physicsWorld->getRagdollPose(entityId, ragdollPose))
                {
                    physAnimComp.overrideBoneMatrices =
                        physics::PhysicsSkeletonConverter::ragdollPoseToSkinningMatrices(
                            ragdollPose, conversion, state.skeletonData, drawnPalette(entity),
                            scene::composeWorldMatrix(registry, entity));
                }

                updateSettleDetection(entityId, state, physAnimComp, notifications);
            }
            else if (physAnimComp.currentMode == types::PhysicsAnimationMode::PoweredRagdoll)
            {
                const auto& conversion = state.buildResult.skeletonConversion;
                const std::vector<glm::mat4>& animMatrices = drawnPalette(entity);
                const glm::mat4 entityWorld = scene::composeWorldMatrix(registry, entity);

                // Drive joint motors toward last frame's animator pose; targets are
                // consumed by the next physics step
                if (!animMatrices.empty())
                {
                    JPH::SkeletonPose targetPose = physics::PhysicsSkeletonConverter::buildWorldPose(
                        conversion.physicsSkeleton,
                        ::physics::boneWorldTransforms(animMatrices, state.skeletonData.bindPoses, entityWorld),
                        conversion.physicsToAnimBoneIndex, glm::vec3(entityWorld[3]));

                    state.hitReactions.update(deltaTime);
                    std::vector<float> effectiveStrengths = ::physics::resolveEffectiveStrengths(
                        state.profileStrengths, state.hitReactions, physAnimComp.globalMotorStrength);

                    physicsWorld->driveRagdollToPose(entityId, targetPose, effectiveStrengths,
                                                     state.maxTorques);
                    physicsWorld->driveRagdollRoot(
                        entityId, targetPose,
                        physAnimComp.config.rootMotorStrength * physAnimComp.globalMotorStrength);
                }
                else
                {
                    physicsWorld->driveRagdollRoot(entityId, JPH::SkeletonPose(), 0.0f); // nothing to follow
                }

                // Visual pose comes from the ragdoll (motors make it track the animation)
                JPH::SkeletonPose ragdollPose;
                ragdollPose.SetSkeleton(conversion.physicsSkeleton);
                if (physicsWorld->getRagdollPose(entityId, ragdollPose))
                {
                    auto ragdollMatrices = physics::PhysicsSkeletonConverter::ragdollPoseToSkinningMatrices(
                        ragdollPose, conversion, state.skeletonData, animMatrices, entityWorld);

                    if (state.blendInProgress < 1.0f && !animMatrices.empty())
                    {
                        state.blendInProgress += deltaTime /
                            std::max(physAnimComp.config.poweredBlendInTime, 0.001f);
                        state.blendInProgress = std::min(state.blendInProgress, 1.0f);
                        physAnimComp.overrideBoneMatrices = blendPoseMatrices(
                            animMatrices, ragdollMatrices, smoothstep01(state.blendInProgress));
                    }
                    else
                    {
                        physAnimComp.overrideBoneMatrices = std::move(ragdollMatrices);
                    }
                }

                updateSettleDetection(entityId, state, physAnimComp, notifications);
            }
            else if (physAnimComp.blendOutProgress < 1.0f)
            {
                // Ragdoll -> Animated crossfade from the captured physics pose
                const std::vector<glm::mat4>& animMatrices = drawnPalette(entity);

                physAnimComp.blendOutProgress += deltaTime /
                    std::max(physAnimComp.config.ragdollToAnimatedBlendTime, 0.001f);

                if (physAnimComp.blendOutProgress >= 1.0f || animMatrices.empty() ||
                    physAnimComp.capturedPoseMatrices.empty())
                {
                    physAnimComp.blendOutProgress = 1.0f;
                    physAnimComp.capturedPoseMatrices.clear();
                    physAnimComp.overrideBoneMatrices.clear();
                }
                else
                {
                    physAnimComp.overrideBoneMatrices = blendPoseMatrices(
                        physAnimComp.capturedPoseMatrices, animMatrices,
                        smoothstep01(physAnimComp.blendOutProgress));
                }
            }
        }

        notifications.publishAll();
    }

    void PhysicsAdapter::updateSettleDetection(uint64_t entityId, PhysicsAnimationState& state,
                                                components::PhysicsAnimationComponent& physAnimComp,
                                                ::events::PendingNotifications& notifications)
    {
        const auto& config = physAnimComp.config;
        if (physicsWorld->isRagdollBelowVelocityThreshold(entityId,
                                                          config.settleLinearVelocityThreshold,
                                                          config.settleAngularVelocityThreshold))
        {
            ++state.settleFrames;
            if (state.settleFrames >= config.settleFrameCount && !state.settledNotified)
            {
                state.settledNotified = true;
                physAnimComp.ragdollSettled = true;

                events::physicsAnimation::RagdollSettledNotification notification;
                notification.entity = services::EntityHandle{entityId};
                notifications.add(std::move(notification));
            }
        }
        else
        {
            state.settleFrames = 0;
            state.settledNotified = false;
            physAnimComp.ragdollSettled = false;
        }
    }
}
