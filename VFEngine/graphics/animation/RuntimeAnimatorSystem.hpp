#pragma once

#include "AnimationExport.hpp"
#include "AnimatorStateMachine.hpp"
#include "AnimationLayerStack.hpp"
#include "AnimationLOD.hpp"
#include "AnimationDataCache.hpp"
#include "RetargetContext.hpp"
#include "SocketAttachmentUpdater.hpp"
#include "../../services/data/AnimationAuthoringData.hpp"
#include "../../services/events/EventDispatcher.hpp"
#include "../../services/events/animation/AnimationSnapshotEvents.hpp"
#include "asset/AssetGUID.hpp"
#include "math/Frustum.hpp"
#include <entt/entt.hpp>
#include <atomic>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace components
{
    struct MeshComponent;
}

namespace animation
{
    struct AnimationCullingContext
    {
        math::Frustum frustum;
        glm::vec3 cameraPos{0.0f};
        bool enabled = false;
    };

    // An animation event fired this frame (VK-1829). The strings are copies: the source events live in
    // cached animator and clip data that a reload frees before the EXE publishes them.
    struct FiredAnimationEvent
    {
        entt::entity entity = entt::null;
        std::string eventName;
        std::string stateName; // the state of the layer that fired it
        std::string payload;
    };

#pragma warning(push)
#pragma warning(disable: 4251)
    class VF_ANIMATION_API RuntimeAnimatorSystem
    {
    private:
        AnimationDataCache dataCache;

        std::unordered_map<entt::entity, std::unique_ptr<AnimationLayerStack>> animators;
        // Owned retarget contexts, parallel to animators (VK-910). Referenced by raw
        // pointer inside each layer stack's evaluators, so must outlive them.
        std::unordered_map<entt::entity, std::unique_ptr<RetargetContext>> retargetContexts;

        // What each animator was built from (VK-1656). syncWithRegistry() rebuilds an animator
        // whose MeshComponent now names other assets (animator A->B, mesh or retarget swap).
        struct AnimatorSources
        {
            asset::AssetGUID animator;
            asset::AssetGUID mesh;
            asset::AssetGUID retarget;
        };
        std::unordered_map<entt::entity, AnimatorSources> animatorSources;

        // Edit-mode preview of a state or clip on a stack separate from the entity's animator
        // (VK-1656). Members are destroyed bottom-up: the stack holds raw pointers to `data`
        // and `retarget`, and to the cached skeleton and clips.
        struct EditPreviewSession
        {
            services::AnimationEditPreviewRequest request;
            std::unique_ptr<animator::AnimatorData> data; // synthetic one-state graph
            std::unique_ptr<RetargetContext> retarget;
            std::unique_ptr<AnimationLayerStack> stack;
            asset::AssetGUID animator; // State mode: the animator the state was copied from
            asset::AssetGUID mesh;
            float durationSeconds = 0.0f;
        };
        std::unordered_map<entt::entity, EditPreviewSession> editPreviews;

        // Requests from any thread (VK-1656). Animation.dll's EventDispatcher is a private copy,
        // so AnimatorSystemController forwards the EXE's notifications into this queue; it is
        // applied on the main thread at the top of syncWithRegistry()/updateEditModePreview().
        struct PendingRequests
        {
            std::vector<std::string> animatorPaths;
            std::vector<std::string> meshPaths;
            std::vector<std::string> clipPaths;
            bool modeTransition = false;
        };
        PendingRequests pendingRequests;
        std::mutex pendingRequestMutex;
        std::atomic<bool> hasPendingRequests{false};

        std::unique_ptr<SocketAttachmentUpdater> socketUpdater;

        AnimationCullingContext cullingContext;
        AnimationLODManager lodManager;
        std::unordered_map<entt::entity, EntityAnimationLODState> entityLODStates;
        uint32_t culledEntityCount = 0;

        bool initialized = false;
        // Atomic: re-armed by the request API above, which the EXE's forwarders may call off the
        // main thread, and read in updateEditModePreview() on the main thread.
        std::atomic<bool> editPreviewDirty{true};

        // Animation states a streamed sector entity takes when its animator is built (VK-1836).
        // Keyed by the full versioned entity id, so a stale entry never applies to a later spawn
        // that reuses the slot; deliberately not the UUID, which a re-created entity keeps.
        // syncWithRegistry() drops the entries of destroyed entities.
        std::unordered_map<entt::entity, events::animation::snapshot::AnimationSnapshot> pendingRestores;

        struct AnimationInstanceGroup
        {
            entt::entity leader = entt::null;
            std::vector<entt::entity> followers;
        };

        std::unordered_map<AnimationPoseKey, AnimationInstanceGroup, AnimationPoseKey::Hash> instanceGroups;
        uint32_t activeInstanceGroupCount = 0;

        // Events fired by the stacks that advanced this frame (VK-1829). Main thread only: filled by
        // updateAll(), emptied by the EXE's AnimatorSystemController::publishFiredAnimationEvents().
        std::vector<FiredAnimationEvent> firedEventOutbox;

    public:
        static RuntimeAnimatorSystem& instance();

        void initialize();
        void shutdown();

        void setCullingContext(const math::Frustum& frustum, const glm::vec3& cameraPos);
        void clearCullingContext();
        uint32_t getCulledEntityCount() const { return culledEntityCount; }
        const AnimationCullingContext& getCullingContext() const { return cullingContext; }

        void updateAll(float deltaTime);
        void updateSocketAttachments();

        // Fired-event outbox (VK-1829), main thread. Animation.dll's EventDispatcher is a private copy, so
        // the DLL never publishes: it copies each event the stack fired in its last update() into the
        // outbox, and the EXE takes the batch and publishes it on its own dispatcher.
        void queueFiredEvents(entt::entity entity, const AnimationLayerStack& stack);
        [[nodiscard]] std::vector<FiredAnimationEvent> takeFiredAnimationEvents();

        // Edit-mode (no Play) preview: sync animators and evaluate each to a static rest pose
        // (+IK) so socket transforms resolve and skeletal meshes render in rest pose, or to its
        // edit preview session's pose, advanced by deltaTime while playing (VK-1656). Dirty-gated
        // (one bool check when idle) unless a preview session is active. VK-1407.
        void updateEditModePreview(float deltaTime);

        // Thread-safe requests (any thread), applied on the main thread at the next
        // syncWithRegistry()/updateEditModePreview(). VK-1656.
        void requestAnimatorReload(std::string path); // absolute .vfAnimator path that was saved
        // Absolute .vfMesh path whose sockets/IK chains were saved, or that was imported again (VK-1870).
        void requestMeshReload(std::string path);
        void requestClipReload(std::string path);     // absolute .vfAnim path that was imported again (VK-1870)
        void requestModeTransition();                 // Play <-> Edit: ends every edit preview
        void markEditPreviewDirty();

        // Edit-mode preview (VK-1656). Main thread only, in edit mode (the MCP drain). Plays or
        // poses a state of the entity's own animator (base layer), or any clip, on a stack
        // separate from the animator; the animator itself is untouched. Replaces the entity's
        // current preview.
        services::AnimationEditPreviewResult startEditPreview(entt::entity entity,
                                                              const services::AnimationEditPreviewRequest& request);
        bool stopEditPreview(entt::entity entity); // true if one was stopped
        bool stopAllEditPreviews();                // true if any was stopped
        std::optional<services::AnimationEditPreviewStatus> getEditPreviewStatus(entt::entity entity) const;

        void initializeEntityAnimator(entt::entity entity, const std::string& animatorPath);
        void destroyEntityAnimator(entt::entity entity);
        bool hasAnimator(entt::entity entity) const;

        // Sector streaming snapshots (VK-1836). The EXE's AnimatorSystemController answers the
        // snapshot events with these (Animation.dll's EventDispatcher is a private copy). Main
        // thread with the render thread idle: the WorldSector stage, or the Edit->Play sector reset.
        // captureSnapshot is nullopt without an initialized
        // animator; queueSnapshotRestore keeps the state until initializeEntityAnimator builds the
        // entity's animator, or applies it at once when one is already built.
        [[nodiscard]] std::optional<events::animation::snapshot::AnimationSnapshot> captureSnapshot(entt::entity entity) const;
        void queueSnapshotRestore(entt::entity entity, events::animation::snapshot::AnimationSnapshot snapshot);
        [[nodiscard]] bool hasPendingSnapshotRestore(entt::entity entity) const;

        // The stack-level halves, without a registry. includeFrozenPose copies the current palette
        // (an LOD3 animator never evaluates again). restoreLayerStack applies a frozen pose only
        // when its size matches the palette, which it first builds from the rest pose when the
        // stack has never been evaluated.
        [[nodiscard]] static events::animation::snapshot::AnimationSnapshot captureLayerStack(const AnimationLayerStack& stack,
                                                                                              bool includeFrozenPose);
        static void restoreLayerStack(AnimationLayerStack& stack,
                                      const events::animation::snapshot::AnimationSnapshot& snapshot);

        AnimationLayerStack* getLayerStack(entt::entity entity);
        const AnimationLayerStack* getLayerStack(entt::entity entity) const;

        AnimatorStateMachine* getAnimator(entt::entity entity);
        const AnimatorStateMachine* getAnimator(entt::entity entity) const;

        // VK-1851: the skinning matrices the entity is drawn with, for the renderer and physics alike. nullptr without
        // an animator, an initialized stack, a base state machine or a pose: the mesh is then in its bind pose. Valid
        // until the next animation update or animator change, so never store it.
        [[nodiscard]] const std::vector<glm::mat4>* findDrawnPalette(entt::entity entity) const;

        // VK-1882: brings that palette (layers and IK) up to the animator's playhead, advancing nothing. An animator off
        // screen or far away keeps playing but holds its last drawn pose (VK-1850); call this before physics takes the
        // pose over. Main frame thread, outside updateAll(). False without an initialized animator.
        bool evaluatePoseNow(entt::entity entity);

        void syncWithRegistry();

        void clearAll();

        const resource::SkeletonData* loadSkeleton(const std::string& meshPath);

        // Unified socket accessor (VK-1427): skeletal sockets for a skinned mesh, or
        // static SOK2 sockets for a non-skeletal mesh. nullptr if the mesh has neither.
        const std::vector<animator::SocketDefinition>* loadSockets(const std::string& meshPath);

        uint32_t getTotalAnimatorCount() const { return static_cast<uint32_t>(animators.size()); }
        AnimationLODManager& getLODManager() { return lodManager; }
        const AnimationLODManager& getLODManager() const { return lodManager; }

        uint32_t getActiveInstanceGroupCount() const { return activeInstanceGroupCount; }

        const std::vector<glm::mat4>* getCachedSocketTransforms(entt::entity entity) const;

    private:
        using ActiveAnimatorList = std::vector<std::pair<entt::entity, AnimationLayerStack*>>;

        RuntimeAnimatorSystem() = default;
        ~RuntimeAnimatorSystem() = default;
        RuntimeAnimatorSystem(const RuntimeAnimatorSystem&) = delete;
        RuntimeAnimatorSystem& operator=(const RuntimeAnimatorSystem&) = delete;

        // The animators of one frame (VK-1850). advanced: every playing one, once; its events and root motion are
        // this frame's. posed: those with a new palette (evaluated, copied from a leader or interpolated), the only
        // ones IK may solve: a held palette already contains the IK of the frame that wrote it.
        struct FrameAnimators
        {
            ActiveAnimatorList advanced;
            ActiveAnimatorList posed;
        };

        FrameAnimators evaluateAnimations(float deltaTime);
        bool isEntityInFrustum(entt::entity entity, entt::registry& registry) const;
        void applyRootMotion(entt::entity entity, AnimationLayerStack* anim, entt::registry& registry);
        void applyIKPostProcess(entt::entity entity, AnimationLayerStack* anim, entt::registry& registry);

        struct EvalCandidate
        {
            entt::entity entity;
            AnimationLayerStack* anim;
        };

        // Sorts every playing animator by its AnimationLODStep. advanceOnly gets each one that is not evaluated,
        // the interpolated ones included.
        void gatherEvalCandidates(std::vector<EvalCandidate>& evalCandidates,
                                   ActiveAnimatorList& lodInterpolateEntities,
                                   ActiveAnimatorList& advanceOnly);
        // VK-1853: the first candidate with a pose key leads; the later ones with an equal key follow it and are shown
        // its palette. A candidate without a key leads alone.
        void classifyInstanceGroups(const std::vector<EvalCandidate>& evalCandidates,
                                     ActiveAnimatorList& leadersToEvaluate,
                                     std::vector<std::pair<entt::entity, AnimationLayerStack*>>& followersToSync);
        void evaluateLeadersAndSync(ActiveAnimatorList& leadersToEvaluate,
                                     std::vector<std::pair<entt::entity, AnimationLayerStack*>>& followersToSync,
                                     const ActiveAnimatorList& advanceOnly,
                                     FrameAnimators& frame, float deltaTime);
        void cachePosesAndInterpolate(ActiveAnimatorList& posedAnimators,
                                       const ActiveAnimatorList& lodInterpolateEntities);

        // Restores into the entity's initialized animator; nothing when it has none.
        void restoreSnapshot(entt::entity entity, const events::animation::snapshot::AnimationSnapshot& snapshot);

        const resource::SkeletonData* resolveEntitySkeleton(entt::entity entity, std::string& outMeshPath);
        void setupEntityAnimatorComponent(entt::entity entity, AnimationLayerStack* layerStack, const std::string& animatorPath);
        // Builds the retarget context for an entity from its mesh's retargetRef. nullptr when
        // there is no (valid) retarget binding. Used for animators and edit preview sessions.
        std::unique_ptr<RetargetContext> makeRetargetContext(entt::entity entity, const resource::SkeletonData* targetSkeleton);

        void recordAnimatorSources(entt::entity entity, const std::string& animatorPath);
        bool animatorSourcesMatch(entt::entity entity, const components::MeshComponent& meshComp) const;
        // Destroys the entity's animator when its sources changed, then (re)initializes it.
        void syncEntityAnimator(entt::entity entity, const components::MeshComponent& meshComp);

        // Applies the queued requests (main thread). Animators are destroyed before the cached data they point into
        // is freed. After a saved .vfAnimator the next sync re-initializes them with default parameters; after a mesh
        // or clip reload they are rebuilt here and keep their playback state (VK-1870).
        void applyPendingRequests();
        void reloadAnimator(const std::string& path);
        // VK-1870: these two destroy every animator (any of them may point into the dropped data, a retarget source
        // or a blend-tree clip included) when a path was cached at all, and add them to `released`.
        void reloadMeshes(const std::vector<std::string>& meshPaths, std::vector<entt::entity>& released);
        void reloadClips(const std::vector<std::string>& clipPaths, std::vector<entt::entity>& released);
        // Ends every edit preview and destroys every animator, keeping its playback state in pendingRestores.
        void releaseAnimators(std::vector<entt::entity>& released);
        // Builds them again from the current files, continues their playback state and poses them.
        void rebuildAnimators(const std::vector<entt::entity>& released);

        void pruneEditPreviews();
        void releasePreviewPose(entt::entity entity);
    };
#pragma warning(pop)
}
