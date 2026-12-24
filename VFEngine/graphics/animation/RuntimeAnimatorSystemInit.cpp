#include "RuntimeAnimatorSystem.hpp"
#include "AnimationLayerStack.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "asset/AssetRef.hpp"
#include "resource/ResourceManager.hpp"

namespace animation
{
    namespace
    {
        // VK-1838: AssetRef::resolve() caches the path in mutable members without a lock. Every entity that plays one
        // .vfAnimator shares its AnimatorData, and a state's clips are first resolved when a machine enters the state,
        // inside the frame's parallel animator pass, where instance-group followers that take the same transition
        // together now run side by side. Resolving every clip reference here, on the main thread, leaves those calls
        // read-only. A reference whose asset is missing stays unresolved (failed lookups are not cached) and writes
        // nothing when it is looked up again.
        void resolveClipRefs(const animator::AnimatorGraph& graph)
        {
            for (const animator::AnimatorState& state : graph.states)
            {
                if (state.animationRef.isValid())
                    static_cast<void>(state.animationRef.resolve());
                if (state.blendTree.has_value())
                {
                    for (const animator::BlendTreeEntry& entry : state.blendTree->entries)
                    {
                        if (entry.animationRef.isValid())
                            static_cast<void>(entry.animationRef.resolve());
                    }
                }
            }
        }

        void resolveClipRefs(const animator::AnimatorData& data)
        {
            resolveClipRefs(data.graph);
            for (const animator::AnimationLayerData& layer : data.layers)
            {
                if (layer.directClipRef.isValid())
                    static_cast<void>(layer.directClipRef.resolve());
                resolveClipRefs(layer.graph);
            }
        }
    }

    std::unique_ptr<RetargetContext> RuntimeAnimatorSystem::makeRetargetContext(
        entt::entity entity, const resource::SkeletonData* targetSkeleton)
    {
        if (!targetSkeleton)
            return nullptr;

        auto& registry = scene::EntityRegistry::getRegistry();
        if (!registry.all_of<components::MeshComponent>(entity))
            return nullptr;

        const auto& meshComp = registry.get<components::MeshComponent>(entity);
        if (!meshComp.retargetRef.isValid())
            return nullptr;

        auto map = resource::ResourceManager::loadRetargetMap(meshComp.retargetRef);
        if (!map)
        {
            vfLogWarning("[RuntimeAnimatorSystem] Entity {} retarget map failed to load",
                         static_cast<uint32_t>(entity));
            return nullptr;
        }

        auto sourceRig = resource::ResourceManager::loadHumanoidRig(asset::AssetRef::fromHexString(map->sourceRigAssetGuid));
        auto targetRig = resource::ResourceManager::loadHumanoidRig(asset::AssetRef::fromHexString(map->targetRigAssetGuid));
        if (!sourceRig || !targetRig)
        {
            vfLogWarning("[RuntimeAnimatorSystem] Entity {} retarget rig(s) failed to load",
                         static_cast<uint32_t>(entity));
            return nullptr;
        }

        // Source skeleton (the mesh the clips were authored for) — optional; the
        // context degrades gracefully (ratio 1, unscaled hips) when unavailable.
        const resource::SkeletonData* sourceSkeleton = nullptr;
        if (!sourceRig->sourceSkeletonAssetGuid.empty())
        {
            const std::string sourceMeshPath = asset::AssetRef::fromHexString(sourceRig->sourceSkeletonAssetGuid).resolve();
            if (!sourceMeshPath.empty())
                sourceSkeleton = dataCache.loadSkeleton(sourceMeshPath);
        }

        auto ctx = std::make_unique<RetargetContext>(
            RetargetContext::build(*targetSkeleton, sourceSkeleton, *sourceRig, *targetRig, *map));
        if (ctx->empty())
            return nullptr;

        return ctx;
    }

    void RuntimeAnimatorSystem::initialize()
    {
        if (initialized)
            return;

        initialized = true;
        socketUpdater = std::make_unique<SocketAttachmentUpdater>(animators, dataCache);
        // Animation.dll's EventDispatcher is a private copy the EXE never uses, so this system
        // registers nothing on it: EXE notifications arrive through AnimatorSystemController's
        // forwarders and the request API, the sector snapshot events through its handlers
        // (VK-1836), and fired animation events leave through the outbox the EXE drains (VK-1829).
    }

    std::optional<events::animation::snapshot::AnimationSnapshot> RuntimeAnimatorSystem::captureSnapshot(entt::entity entity) const
    {
        auto it = animators.find(entity);
        if (it == animators.end() || !it->second || !it->second->isInitialized())
            return std::nullopt;

        auto lodIt = entityLODStates.find(entity);
        const bool frozen = lodIt != entityLODStates.end() && lodIt->second.currentLOD == AnimationLODLevel::LOD3;
        return captureLayerStack(*it->second, frozen);
    }

    void RuntimeAnimatorSystem::queueSnapshotRestore(entt::entity entity,
                                                     events::animation::snapshot::AnimationSnapshot snapshot)
    {
        // Called from the WorldSector stage, and initializeEntityAnimator also runs on the render
        // thread (the GPU-driven scene's fallback). The frame synchronizer orders the two: the
        // render thread runs only after the Render task woke it, and the next frame's stages run
        // after beginFrame() waited for it. So pendingRestores needs no lock.
        auto it = animators.find(entity);
        if (it != animators.end() && it->second && it->second->isInitialized())
        {
            // Not expected for a freshly streamed entity, whose animator is built later in the frame.
            pendingRestores.erase(entity);
            restoreSnapshot(entity, snapshot);
            return;
        }
        pendingRestores[entity] = std::move(snapshot);
    }

    bool RuntimeAnimatorSystem::hasPendingSnapshotRestore(entt::entity entity) const
    {
        return pendingRestores.contains(entity);
    }

    events::animation::snapshot::AnimationSnapshot RuntimeAnimatorSystem::captureLayerStack(const AnimationLayerStack& layerStack,
                                                                                            bool includeFrozenPose)
    {
        events::animation::snapshot::AnimationSnapshot snapshot;

        // Capture per-layer state
        const auto& layers = layerStack.getLayers();
        snapshot.layers.resize(layers.size());
        for (size_t i = 0; i < layers.size(); ++i)
        {
            auto& layerSnap = snapshot.layers[i];
            layerSnap.weight = layers[i].weight;
            layerSnap.clipTime = layers[i].clipTime;
            layerSnap.clipPlaying = layers[i].clipPlaying;

            if (layers[i].stateMachine)
            {
                const auto& machineState = layers[i].stateMachine->getMachineState();
                layerSnap.currentStateId = machineState.currentStateId;
                layerSnap.previousStateId = machineState.previousStateId;
                layerSnap.stateTime = machineState.stateTime;
                layerSnap.previousStateTime = machineState.previousStateTime;
                layerSnap.blendWeight = machineState.blendWeight;
                layerSnap.blendDuration = machineState.blendDuration;
                layerSnap.blendElapsed = machineState.blendElapsed;
                layerSnap.isBlending = machineState.isBlending;
                layerSnap.isPlaying = machineState.isPlaying;
                layerSnap.currentLoopCount = machineState.currentLoopCount;
                layerSnap.previousNormalizedTime = machineState.previousNormalizedTime;
            }
        }

        // Capture shared parameters
        const auto& params = layerStack.getSharedParameters();
        for (const auto& [name, value] : params.values)
        {
            snapshot.parameters[name] = value;
        }

        // Capture root motion state from base layer
        auto* baseSM = layerStack.getBaseStateMachine();
        if (baseSM)
            snapshot.rootMotionEnabled = baseSM->isRootMotionEnabled();

        // Capture frozen pose for LOD3 entities
        if (includeFrozenPose)
        {
            snapshot.frozenPose = layerStack.getBoneMatrices();
        }

        return snapshot;
    }

    void RuntimeAnimatorSystem::restoreSnapshot(entt::entity entity,
                                                 const events::animation::snapshot::AnimationSnapshot& snapshot)
    {
        auto it = animators.find(entity);
        if (it == animators.end() || !it->second || !it->second->isInitialized())
            return;

        restoreLayerStack(*it->second, snapshot);
    }

    void RuntimeAnimatorSystem::restoreLayerStack(AnimationLayerStack& layerStack,
                                                   const events::animation::snapshot::AnimationSnapshot& snapshot)
    {
        // Restore shared parameters first (affects transition evaluation)
        layerStack.restoreSharedParameters(snapshot.parameters);

        // Restore per-layer state
        for (size_t i = 0; i < snapshot.layers.size() && i < layerStack.getLayers().size(); ++i)
        {
            const auto& layerSnap = snapshot.layers[i];

            AnimatorStateMachineState machineState;
            machineState.currentStateId = layerSnap.currentStateId;
            machineState.previousStateId = layerSnap.previousStateId;
            machineState.stateTime = layerSnap.stateTime;
            machineState.previousStateTime = layerSnap.previousStateTime;
            machineState.blendWeight = layerSnap.blendWeight;
            machineState.blendDuration = layerSnap.blendDuration;
            machineState.blendElapsed = layerSnap.blendElapsed;
            machineState.isBlending = layerSnap.isBlending;
            machineState.isPlaying = layerSnap.isPlaying;
            machineState.currentLoopCount = layerSnap.currentLoopCount;
            machineState.previousNormalizedTime = layerSnap.previousNormalizedTime;
            // Not in the snapshot. 0 would let an exit time this loop already passed be evaluated again (VK-1871).
            machineState.exitTimeEvaluatedAtLoop = layerSnap.currentLoopCount;

            layerStack.restoreLayerState(static_cast<uint32_t>(i), machineState,
                                          layerSnap.clipTime, layerSnap.clipPlaying, layerSnap.weight);
        }

        // Restore root motion
        layerStack.setRootMotionEnabled(snapshot.rootMotionEnabled);

        // Restore frozen pose for LOD3
        if (!snapshot.frozenPose.empty())
        {
            // A freshly built stack has no palette until its first evaluation, and LOD3 never
            // evaluates, so the size check below always failed (VK-1836): build the rest pose first.
            if (layerStack.getMutableBoneMatrices().empty())
                layerStack.evaluateRestPose();

            auto& matrices = layerStack.getMutableBoneMatrices();
            if (matrices.size() == snapshot.frozenPose.size())
                matrices = snapshot.frozenPose;
        }
    }

    const resource::SkeletonData* RuntimeAnimatorSystem::resolveEntitySkeleton(entt::entity entity, std::string& outMeshPath)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (registry.all_of<components::MeshComponent>(entity))
        {
            const auto& meshComp = registry.get<components::MeshComponent>(entity);
            outMeshPath = meshComp.meshRef.resolve();
            if (!outMeshPath.empty())
                return dataCache.loadSkeleton(outMeshPath);
        }
        return nullptr;
    }

    void RuntimeAnimatorSystem::setupEntityAnimatorComponent(entt::entity entity, AnimationLayerStack* layerStack, const std::string& animatorPath)
    {
        auto& registry = scene::EntityRegistry::getRegistry();

        if (!registry.all_of<components::AnimatorComponent>(entity))
            registry.emplace<components::AnimatorComponent>(entity);

        auto& animComp = registry.get<components::AnimatorComponent>(entity);
        animComp.stateMachine = layerStack->getBaseStateMachine();
        animComp.animatorRef = asset::AssetRef::fromPath(animatorPath);
        animComp.isInitialized = true;

        if (registry.all_of<components::MeshComponent>(entity))
        {
            const auto& meshComp = registry.get<components::MeshComponent>(entity);
            animComp.applyRootMotion = meshComp.applyRootMotion;
        }
        layerStack->setRootMotionEnabled(animComp.applyRootMotion);
    }

    void RuntimeAnimatorSystem::initializeEntityAnimator(entt::entity entity, const std::string& animatorPath)
    {
        if (animatorPath.empty())
            return;

        auto it = animators.find(entity);
        if (it != animators.end())
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            if (registry.all_of<components::AnimatorComponent>(entity))
            {
                auto& animComp = registry.get<components::AnimatorComponent>(entity);
                if (animComp.animatorRef.resolve() == animatorPath && animComp.isInitialized)
                    return;
            }
            destroyEntityAnimator(entity);
        }

        auto animatorData = dataCache.loadAnimatorData(animatorPath);
        if (!animatorData)
            return;

        std::string meshPath;
        const resource::SkeletonData* skeleton = resolveEntitySkeleton(entity, meshPath);
        if (!skeleton)
        {
            if (meshPath.empty())
            {
                vfLogWarning("[RuntimeAnimatorSystem] Entity {} has no mesh path - cannot create animator",
                             static_cast<uint32_t>(entity));
            }
            return;
        }

        // Stored before the stack that points at it (no animator exists for the entity here).
        std::unique_ptr<RetargetContext> retargetContext = makeRetargetContext(entity, skeleton);
        const RetargetContext* retarget = retargetContext.get();
        if (retargetContext)
            retargetContexts[entity] = std::move(retargetContext);
        else
            retargetContexts.erase(entity);

        resolveClipRefs(*animatorData); // VK-1838: main thread, before any parallel pass can enter a state

        auto layerStack = std::make_unique<AnimationLayerStack>();
        layerStack->initialize(*animatorData, skeleton, [this](const std::string& path) -> const resource::AnimationData*
        {
            return dataCache.loadAnimation(path);
        }, retarget);

        // The skeleton may be another one than before (a reimport, another mesh). The targets stay.
        if (auto* ik = scene::EntityRegistry::getRegistry().try_get<components::IKTargetComponent>(entity))
        {
            for (components::IKChainRuntimeState& state : ik->runtimeStates)
            {
                state.resolvedBoneIndices.clear();
                state.resolvedTipIndex = -1;
            }
        }

        AnimationLayerStack* rawPtr = layerStack.get();
        animators[entity] = std::move(layerStack);
        setupEntityAnimatorComponent(entity, rawPtr, animatorPath);
        recordAnimatorSources(entity, animatorPath);

        // The state a streamed sector entity had when its sector unloaded (VK-1836). Applied after
        // setupEntityAnimatorComponent, so the snapshot's root-motion flag wins. A failed build
        // above keeps the entry for the next attempt.
        if (auto restoreIt = pendingRestores.find(entity); restoreIt != pendingRestores.end())
        {
            restoreSnapshot(entity, restoreIt->second);
            pendingRestores.erase(restoreIt);
        }
        editPreviewDirty = true;
    }
}
