#include "SocketAttachmentUpdater.hpp"
#include "AnimationDataCache.hpp"
#include "AnimationLayerStack.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "components/PhysicsAnimationComponent.hpp"
#include "animator/SocketMath.hpp"
#include "math/TransformUtils.hpp"
#include "print/Log.hpp"
#include <glm/gtc/quaternion.hpp>

namespace animation
{
    namespace
    {
        // Takes a world transform to the space an entity's TransformComponent is in: its scene parent's.
        glm::mat4 worldToSceneParent(const entt::registry& registry, entt::entity entity)
        {
            const auto* hierarchy = registry.try_get<components::ParentComponent>(entity);
            if (!hierarchy || !registry.valid(hierarchy->parent))
                return glm::mat4(1.0f);
            const auto* parentWorld = registry.try_get<components::WorldTransformComponent>(hierarchy->parent);
            return parentWorld ? glm::inverse(parentWorld->worldMatrix) : glm::mat4(1.0f);
        }

        // Moves what hangs below an attached entity with it: the scene graph only updates a child whose own transform
        // changed there, so a muzzle flash stayed where the weapon had been.
        void placeChildren(entt::registry& registry, entt::entity entity, const glm::mat4& world)
        {
            const auto* hierarchy = registry.try_get<components::ChildrenComponent>(entity);
            if (!hierarchy)
                return;
            for (const entt::entity child : hierarchy->children)
            {
                if (!registry.valid(child))
                    continue;
                const auto* transform = registry.try_get<components::TransformComponent>(child);
                if (!transform)
                    continue;
                const auto* attachment = registry.try_get<components::SocketAttachmentComponent>(child);
                if (attachment && attachment->isActive && attachment->parentEntity != entt::null)
                    continue; // its own socket places it

                const glm::mat4 childWorld = world * transform->getMatrix();
                registry.get_or_emplace<components::WorldTransformComponent>(child).worldMatrix = childWorld;
                placeChildren(registry, child, childWorld);
            }
        }
    }

    SocketAttachmentUpdater::SocketAttachmentUpdater(
        const std::unordered_map<entt::entity, std::unique_ptr<AnimationLayerStack>>& animators,
        AnimationDataCache& dataCache)
        : animators(animators)
        , dataCache(dataCache)
    {
    }

    void SocketAttachmentUpdater::update()
    {
        buildSocketTransformCache();

        resolvedThisFrame.clear();
        inProgress.clear();

        auto& registry = scene::EntityRegistry::getRegistry();
        auto attachmentView = registry.view<components::SocketAttachmentComponent>();
        for (auto attachedEntity : attachmentView)
        {
            if (!registry.valid(attachedEntity))
                continue;
            resolveChain(attachedEntity);
        }
    }

    void SocketAttachmentUpdater::resolveChain(entt::entity attachedEntity)
    {
        if (resolvedThisFrame.count(attachedEntity))
            return; // already applied this frame
        if (inProgress.count(attachedEntity))
            return; // cycle guard

        inProgress.insert(attachedEntity);

        auto& registry = scene::EntityRegistry::getRegistry();

        // Resolve THIS entity's parent (by name, if pending) BEFORE recursing/applying.
        // The view is visited in arbitrary order, so a chain whose child is reached before
        // its parent must still apply the parent against a resolved parentEntity this frame
        // — otherwise the parent would be marked resolved with a stale/unresolved parent.
        resolveAttachmentParent(attachedEntity);

        const auto* att = registry.try_get<components::SocketAttachmentComponent>(attachedEntity);
        if (att && att->isActive && att->parentEntity != entt::null &&
            registry.valid(att->parentEntity) &&
            registry.all_of<components::SocketAttachmentComponent>(att->parentEntity))
        {
            // Apply the parent first so its WorldTransform is fresh before we read it.
            resolveChain(att->parentEntity);
        }

        applyAttachmentTransform(attachedEntity);

        inProgress.erase(attachedEntity);
        resolvedThisFrame.insert(attachedEntity);
    }

    const std::vector<glm::mat4>* SocketAttachmentUpdater::getCachedSocketTransforms(entt::entity entity) const
    {
        auto it = socketTransformCache.find(entity);
        if (it != socketTransformCache.end())
        {
            return &it->second;
        }
        return nullptr;
    }

    void SocketAttachmentUpdater::resetMissingSocketWarnings()
    {
        missingSocketWarned.clear();
    }

    void SocketAttachmentUpdater::buildSocketTransformCache()
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        socketTransformCache.clear();
        for (auto& [entity, animator] : animators)
        {
            if (!animator || !animator->isInitialized())
                continue;

            if (!registry.valid(entity))
                continue;

            const resource::SkeletonData* skeleton = nullptr;
            if (registry.all_of<components::MeshComponent>(entity))
            {
                const auto& meshComp = registry.get<components::MeshComponent>(entity);
                if (meshComp.meshRef.isValid())
                {
                    skeleton = dataCache.loadSkeleton(meshComp.meshRef.resolve());
                }
            }

            if (!skeleton || skeleton->sockets.empty())
                continue;

            auto& transforms = socketTransformCache[entity];
            // VK-1880: a ragdoll, and the blend back from it, is drawn with its override palette, not the animator's.
            const auto* physicsAnim = registry.try_get<components::PhysicsAnimationComponent>(entity);
            if (physicsAnim && !physicsAnim->overrideBoneMatrices.empty())
                animator->computeSocketTransforms(skeleton->sockets, physicsAnim->overrideBoneMatrices, transforms);
            else
                animator->computeSocketTransforms(skeleton->sockets, transforms);
        }
    }

    void SocketAttachmentUpdater::resolveAttachmentParent(entt::entity attachedEntity)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!registry.valid(attachedEntity) || !registry.all_of<components::SocketAttachmentComponent>(attachedEntity))
        {
            return;
        }
        auto& attachment = registry.get<components::SocketAttachmentComponent>(attachedEntity);

        // VK-1590: a UUID-only attachment (no name) must still arm.
        if (!attachment.needsParentResolution ||
            (attachment.parentEntityName.empty() && attachment.parentEntityUUID == 0))
            return;

        // VK-1590: a re-arm of a live link that races an unloaded parent must not destroy
        // the working link.
        //
        // Resolving into a local and committing at the end does NOT achieve that on its own -
        // nothing between here and the commit reads parentEntity, so deferring the write is
        // indistinguishable from nulling up front. What achieves it is keeping the handle we
        // already have when every lookup misses, which is what `previous` is for. It is
        // deliberately not seeded into `found`: all three lookups below are gated on
        // `found == entt::null` and must still run, so that a parent that MOVED is re-resolved.
        //
        // The flag is still consumed unconditionally: retrying every frame for a permanently
        // absent parent would be an O(attachments x entities) name scan per frame. Re-arming is
        // event-driven instead - the world-sector service writes the handle directly via
        // SectorRefFieldRegistry::applyReference when the target sector loads. NOTE that path
        // covers UUID-carrying attachments only (socketCollectAll skips parentEntityUUID == 0),
        // so a name-only attachment whose parent is absent stays unresolved until the scene is
        // deserialized again (scene load, or the snapshot restore on Stop).
        const entt::entity previous = attachment.parentEntity;
        entt::entity found = entt::null;

        // 1. Exact UUID. O(1), and immune to duplicate names.
        if (attachment.parentEntityUUID != 0)
        {
            found = scene::EntityRegistry::findByUUID(attachment.parentEntityUUID);
            if (found != entt::null && !registry.valid(found))
                found = entt::null;
        }

        // 2. Ancestor walk by name — hierarchy-scoped, so it is the correct binding for prefab
        //    instances, whose UUIDs are re-minted on instantiation.
        if (found == entt::null && !attachment.parentEntityName.empty())
        {
            entt::entity ancestor = entt::null;
            if (registry.all_of<components::ParentComponent>(attachedEntity))
            {
                ancestor = registry.get<components::ParentComponent>(attachedEntity).parent;
            }
            while (ancestor != entt::null && registry.valid(ancestor))
            {
                if (registry.all_of<components::NameComponent>(ancestor) &&
                    registry.get<components::NameComponent>(ancestor).name == attachment.parentEntityName)
                {
                    found = ancestor;
                    break;
                }
                if (registry.all_of<components::ParentComponent>(ancestor))
                    ancestor = registry.get<components::ParentComponent>(ancestor).parent;
                else
                    break;
            }
        }

        // 3. Global name scan. Unlike the old code this does NOT break on the first match:
        //    knowing whether the name was unique is what makes the UUID back-fill below safe.
        //    Cold path (once per attachment per arm), and the full pass costs the same order
        //    as the old early-exit scan's worst case.
        bool nameWasAmbiguous = false;
        if (found == entt::null && !attachment.parentEntityName.empty())
        {
            auto nameView = registry.view<components::NameComponent>();
            for (auto candidate : nameView)
            {
                if (nameView.get<components::NameComponent>(candidate).name != attachment.parentEntityName)
                    continue;
                if (found == entt::null)
                {
                    found = candidate;
                }
                else
                {
                    nameWasAmbiguous = true;
                    break;
                }
            }
            if (nameWasAmbiguous)
            {
                vfLogWarning("[Socket] Parent name '{}' matches multiple entities; binding the "
                             "first. Re-attach in the editor to pin it by UUID.",
                             attachment.parentEntityName);
            }
        }

        attachment.needsParentResolution = false;
        attachment.cachedSocketIndex = -1;
        attachment.parentKind = components::SocketAttachmentComponent::ParentKind::Unknown;

        // A miss keeps the handle we already had, provided it is still a live entity: "I could not
        // find the parent right now" is not the same statement as "this attachment has no parent",
        // and only the second one justifies tearing the link down.
        const bool previousStillLive = previous != entt::null && registry.valid(previous);
        attachment.parentEntity = found != entt::null ? found
                                  : previousStillLive ? previous
                                                      : entt::null;

        // VK-1590: self-heal content authored before parentEntityUUID existed. Only on an
        // UNAMBIGUOUS resolve, so a first-match guess is never made permanent.
        if (found != entt::null && attachment.parentEntityUUID == 0 && !nameWasAmbiguous)
        {
            if (const auto* uuidComp = registry.try_get<components::UUIDComponent>(found))
            {
                attachment.parentEntityUUID = uuidComp->id.getValue();
            }
        }
    }

    void SocketAttachmentUpdater::applyAttachmentTransform(entt::entity attachedEntity)
    {
        using ParentKind = components::SocketAttachmentComponent::ParentKind;

        auto& registry = scene::EntityRegistry::getRegistry();
        if (!registry.valid(attachedEntity) || !registry.all_of<components::SocketAttachmentComponent>(attachedEntity))
            return;
        auto& attachment = registry.get<components::SocketAttachmentComponent>(attachedEntity);

        if (!attachment.isActive || attachment.parentEntity == entt::null)
            return;

        if (!registry.valid(attachment.parentEntity))
            return;

        // VK-1432 fast path: a static-mesh parent's model-space socket offset is constant.
        // Once resolved we skip loadSkeleton/loadSockets (3 locked cache finds), the
        // meshRef.resolve() string copy, and the per-frame getLocalOffsetMatrix() recompute,
        // re-multiplying only by the (possibly moved) parentWorld. Reset via the existing
        // cachedSocketIndex/needsParentResolution invalidation channels.
        if (attachment.parentKind == ParentKind::Static && attachment.cachedSocketIndex >= 0)
        {
            applyModelOffset(attachedEntity, attachment.parentEntity, attachment.cachedStaticSocketOffset);
            return;
        }

        // resolve() returns a const std::string& into the MeshComponent; bind it without
        // copying. It stays valid for this call (no registry mutation of the parent here).
        const std::string* parentMeshPath = nullptr;
        const resource::SkeletonData* skeleton = nullptr;
        const std::vector<animator::SocketDefinition>* staticSockets = nullptr;
        if (registry.all_of<components::MeshComponent>(attachment.parentEntity))
        {
            const auto& meshComp = registry.get<components::MeshComponent>(attachment.parentEntity);
            if (meshComp.meshRef.isValid())
            {
                parentMeshPath = &meshComp.meshRef.resolve();
                skeleton = dataCache.loadSkeleton(*parentMeshPath);
                // Static (non-skeletal) parent: SOK2 sockets. loadSockets returns the
                // skeleton's sockets when skinned, so only use it on the static path.
                if (!skeleton)
                {
                    staticSockets = dataCache.loadSockets(*parentMeshPath);
                }
            }
        }

        int32_t socketIdx = attachment.cachedSocketIndex;
        const bool lookedUp = socketIdx < 0 && (skeleton || staticSockets);
        if (socketIdx < 0 && skeleton)
        {
            socketIdx = skeleton->getSocketIndex(attachment.socketName);
            attachment.cachedSocketIndex = socketIdx;
        }
        else if (socketIdx < 0 && staticSockets)
        {
            socketIdx = animator::indexOfSocket(*staticSockets, attachment.socketName);
            attachment.cachedSocketIndex = socketIdx;
        }

        // A missing socket stays at -1 and is reported once per attachment. The cached skeleton is
        // shared with live animators, so it is never reloaded from here: saving the mesh's sockets
        // queues a mesh reload (RuntimeAnimatorSystem), which resets every attachment's lookup.
        // skeleton/staticSockets are only set alongside parentMeshPath, so lookedUp implies it.
        if (lookedUp)
        {
            if (socketIdx >= 0)
            {
                missingSocketWarned.erase(attachedEntity);
            }
            else if (missingSocketWarned.insert(attachedEntity).second)
            {
                vfLogWarning("[Socket] Socket '{}' not found on mesh '{}'; the attachment stays "
                             "unresolved until the mesh's sockets are saved again.",
                             attachment.socketName, *parentMeshPath);
            }
        }

        // VK-1432: classify the parent once (independent of how the index was obtained — it may
        // have been pre-set by SocketAdapter::attachToSocket). A Static classification caches the
        // constant model-space offset so every later frame takes the fast path above. Only commit
        // on a positive resolve so a transient load failure leaves parentKind == Unknown to retry.
        if (attachment.parentKind == ParentKind::Unknown && socketIdx >= 0)
        {
            if (skeleton)
            {
                // Skinned parents read the per-frame socketTransformCache; never the static fast path.
                attachment.parentKind = ParentKind::Skinned;
            }
            else if (staticSockets && socketIdx < static_cast<int32_t>(staticSockets->size()))
            {
                attachment.parentKind = ParentKind::Static;
                attachment.cachedStaticSocketOffset = (*staticSockets)[socketIdx].getLocalOffsetMatrix();
            }
        }

        if (socketIdx < 0)
            return;

        glm::mat4 socketModelTransform = glm::mat4(1.0f);

        auto cacheIt = socketTransformCache.find(attachment.parentEntity);
        if (cacheIt != socketTransformCache.end() &&
            socketIdx < static_cast<int32_t>(cacheIt->second.size()))
        {
            socketModelTransform = cacheIt->second[socketIdx];
        }
        else if (skeleton && socketIdx < static_cast<int32_t>(skeleton->sockets.size()))
        {
            // VK-1893: no palette yet, so the mesh is drawn in its bind pose, which is already in mesh space (the
            // global inverse was applied on top of it here).
            socketModelTransform = animator::skinnedSocketModelTransform(
                {}, skeleton->bindPoses, skeleton->sockets[socketIdx]);
        }
        else if (staticSockets && socketIdx < static_cast<int32_t>(staticSockets->size()))
        {
            // Static (non-skeletal) parent with no animator: the local offset matrix
            // is the model-space socket transform.
            socketModelTransform = (*staticSockets)[socketIdx].getLocalOffsetMatrix();
        }
        else
        {
            return;
        }

        applyModelOffset(attachedEntity, attachment.parentEntity, socketModelTransform);
    }

    void SocketAttachmentUpdater::applyModelOffset(entt::entity attachedEntity, entt::entity parentEntity,
                                                   const glm::mat4& socketModelTransform)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        glm::mat4 parentWorld = glm::mat4(1.0f);
        if (registry.all_of<components::WorldTransformComponent>(parentEntity))
        {
            parentWorld = registry.get<components::WorldTransformComponent>(parentEntity).worldMatrix;
        }

        placeOnSocket(attachedEntity, parentWorld * socketModelTransform);
    }

    void SocketAttachmentUpdater::placeOnSocket(entt::entity attachedEntity, const glm::mat4& socketWorld)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        glm::mat4 entityLocal = glm::mat4(1.0f);
        if (registry.all_of<components::TransformComponent>(attachedEntity))
        {
            const auto& transform = registry.get<components::TransformComponent>(attachedEntity);
            // VK-1890: the order TransformComponent::getMatrix() uses; glm::quat(vec3) composes the other one.
            glm::mat4 rot = glm::mat4_cast(math::quatFromEulerDegrees(transform.rotation));
            entityLocal = rot * glm::scale(glm::mat4(1.0f), transform.scale);
        }

        glm::mat4 finalWorld = socketWorld * entityLocal;

        registry.get_or_emplace<components::WorldTransformComponent>(attachedEntity).worldMatrix = finalWorld;

        if (registry.all_of<components::TransformComponent>(attachedEntity))
        {
            auto& transform = registry.get<components::TransformComponent>(attachedEntity);
            // The world position was written here, so an entity with a scene parent jumped once the attachment was off.
            const glm::vec3 position = glm::vec3(worldToSceneParent(registry, attachedEntity) * finalWorld[3]);
            if (math::isFinite(position)) // a parent scaled to nothing has no inverse
                transform.position = position;
            transform.isDirty = false;
        }
        placeChildren(registry, attachedEntity, finalWorld);
    }

    void SocketAttachmentUpdater::releaseInPlace(entt::entity attachedEntity)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        const auto* attachment = registry.try_get<components::SocketAttachmentComponent>(attachedEntity);
        const auto* world = registry.try_get<components::WorldTransformComponent>(attachedEntity);
        auto* transform = registry.try_get<components::TransformComponent>(attachedEntity);
        if (!attachment || !world || !transform)
            return;

        // Off, or its socket not found yet: no socket has placed it, so its local transform is its own already.
        if (!attachment->isActive || attachment->parentEntity == entt::null || attachment->cachedSocketIndex < 0)
            return;

        const glm::mat4 local = worldToSceneParent(registry, attachedEntity) * world->worldMatrix;
        math::DecomposedTransform previous{transform->position, transform->rotation, transform->scale};
        // A mirrored parent changes the handedness, which one more negative scale gives back.
        const float handedness = previous.scale.x * previous.scale.y * previous.scale.z;
        if (glm::determinant(glm::mat3(local)) * handedness < 0.0f)
            previous.scale.x = -previous.scale.x;

        const math::DecomposedTransform drawn = math::decomposeEditedMatrix(local, previous);
        if (!math::isFinite(drawn.position) || !math::isFinite(drawn.rotation) || !math::isFinite(drawn.scale))
            return; // scaled to nothing: there is no rotation to read

        transform->position = drawn.position;
        transform->rotation = drawn.rotation;
        transform->scale = drawn.scale;
    }
}
