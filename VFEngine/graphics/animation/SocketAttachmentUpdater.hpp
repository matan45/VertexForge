#pragma once

#include "AnimationExport.hpp"
#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace animation
{
    class AnimationLayerStack;
    class AnimationDataCache;

#pragma warning(push)
#pragma warning(disable: 4251)
    class VF_ANIMATION_API SocketAttachmentUpdater
    {
    public:
        SocketAttachmentUpdater(
            const std::unordered_map<entt::entity, std::unique_ptr<AnimationLayerStack>>& animators,
            AnimationDataCache& dataCache);

        void update();
        const std::vector<glm::mat4>* getCachedSocketTransforms(entt::entity entity) const;

        // A missing socket is reported once per attached entity; a mesh reload (sockets saved)
        // calls this so a socket that is still missing afterwards is reported again.
        void resetMissingSocketWarnings();

        // Puts an entity on a socket. Its own rotation and scale are offsets from the socket and stay as they are; its
        // local position becomes the place it is drawn at, in the space of its scene parent. Its children move with it.
        static void placeOnSocket(entt::entity attachedEntity, const glm::mat4& socketWorld);

        // Call before the attachment is removed: makes the whole local transform the pose the entity is drawn at, so it
        // stays there. Changes nothing when no socket has placed it.
        static void releaseInPlace(entt::entity attachedEntity);

    private:
        void buildSocketTransformCache();
        void resolveAttachmentParent(entt::entity attachedEntity);
        void applyAttachmentTransform(entt::entity attachedEntity);
        // Shared tail: places the entity at parentWorld * socketModelTransform.
        void applyModelOffset(entt::entity attachedEntity, entt::entity parentEntity,
                              const glm::mat4& socketModelTransform);
        // Depth-first, parent-first resolve so chained sockets converge in one frame.
        void resolveChain(entt::entity attachedEntity);

        const std::unordered_map<entt::entity, std::unique_ptr<AnimationLayerStack>>& animators;
        AnimationDataCache& dataCache;
        std::unordered_map<entt::entity, std::vector<glm::mat4>> socketTransformCache;
        std::unordered_set<entt::entity> resolvedThisFrame;
        std::unordered_set<entt::entity> inProgress;
        std::unordered_set<entt::entity> missingSocketWarned;
    };
#pragma warning(pop)
}
