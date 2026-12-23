#pragma once

#include "AnimationExport.hpp"
#include "AnimatorStateMachine.hpp"
#include "AnimationEvaluator.hpp"
#include "AnimationBlender.hpp"
#include "AnimationPoseKey.hpp"
#include "animator/AnimationLayerTypes.hpp"
#include "animator/AnimatorTypes.hpp"
#include "resource/Types.hpp"
#include <glm/glm.hpp>
#include <vector>
#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace animation
{
    struct AnimationLayerRuntime
    {
        std::string name;
        float weight = 1.0f;
        animator::LayerBlendMode blendMode = animator::LayerBlendMode::Override;
        animator::LayerSourceMode sourceMode = animator::LayerSourceMode::StateMachine;
        animator::BoneMask boneMask;
        bool hasMask = false;

        std::unique_ptr<AnimatorStateMachine> stateMachine;

        AnimationEvaluator directClipEvaluator;
        const resource::AnimationData* directClipData = nullptr;
        float clipTime = 0.0f;
        bool clipLoop = true;
        float clipSpeed = 1.0f;
        bool clipPlaying = true;

        animator::AdditiveReferencePose additiveRefPose = animator::AdditiveReferencePose::FirstFrame;
        float additiveRefFrame = 0.0f;
        std::vector<glm::mat4> referencePose;

        AnimationLayerRuntime() = default;
        ~AnimationLayerRuntime() = default;
        AnimationLayerRuntime(AnimationLayerRuntime&&) noexcept = default;
        AnimationLayerRuntime& operator=(AnimationLayerRuntime&&) noexcept = default;
        AnimationLayerRuntime(const AnimationLayerRuntime&) = delete;
        AnimationLayerRuntime& operator=(const AnimationLayerRuntime&) = delete;
    };

    // An event a layer's state machine fired in the last update() (VK-1829). `event` points into
    // cached animator or clip data that a reload frees: copy what must outlive the frame.
    struct FiredLayerEvent
    {
        const animator::AnimationEvent* event = nullptr;
        uint32_t layerIndex = 0;
        const animator::AnimatorState* state = nullptr; // the state that fired it, also when a transition left it since
    };

#pragma warning(push)
#pragma warning(disable: 4251)
    class VF_ANIMATION_API AnimationLayerStack
    {
    public:
        AnimationLayerStack();
        ~AnimationLayerStack();
        AnimationLayerStack(AnimationLayerStack&&) noexcept = default;
        AnimationLayerStack& operator=(AnimationLayerStack&&) noexcept = default;
        AnimationLayerStack(const AnimationLayerStack&) = delete;
        AnimationLayerStack& operator=(const AnimationLayerStack&) = delete;

        void initialize(const animator::AnimatorData& data, const resource::SkeletonData* skeleton,
                         AnimationLoadCallback loadCallback, const RetargetContext* retarget = nullptr);

        void update(float deltaTime);

        // VK-1838: update() without the pose, for an instance-group follower whose palette is its leader's copy.
        // Every layer advances (time, transitions, events, the base layer's root motion) exactly as update()
        // advances it; no pose is evaluated and getBoneMatrices() is left as it was.
        void advanceWithoutPose(float deltaTime);

        // VK-1882: composes the pose of the current playheads without advancing anything (time, transitions, events, root
        // motion). For a stack whose palette is old, because advanceWithoutPose() moved it on. IK is not included.
        void evaluatePoseNow();

        // Evaluate the current (frame-0 / rest) pose into finalBoneMatrices WITHOUT
        // advancing time, firing transitions, or collecting events. For the edit-mode
        // socket-attachment preview (VK-1407). Idempotent.
        void evaluateRestPose();

        const std::vector<glm::mat4>& getBoneMatrices() const { return finalBoneMatrices; }
        std::vector<glm::mat4>& getMutableBoneMatrices() { return finalBoneMatrices; }

        // VK-1851: the palette the renderer draws: the composed one (layers, IK, LOD interpolation, a leader's copy),
        // or the base machine's initial pose while this stack was never evaluated. May be empty. Outside the animation
        // module use RuntimeAnimatorSystem::findDrawnPalette().
        [[nodiscard]] const std::vector<glm::mat4>& getDrawnBoneMatrices() const;

        // VK-1853: what the next composed pose depends on; stacks with equal keys may share one palette. nullopt when
        // the pose is this stack's own: a contributing machine blends, is paused or has no clip, the base layer has no
        // state machine, the skeleton is retargeted, or there are too many inputs for a key.
        [[nodiscard]] std::optional<AnimationPoseKey> makePoseKey() const;

        // Layer management
        void setLayerWeight(uint32_t layerIndex, float weight);
        float getLayerWeight(uint32_t layerIndex) const;
        uint32_t getLayerCount() const;
        std::string getLayerName(uint32_t layerIndex) const;

        // Base layer state machine access (backward compat)
        AnimatorStateMachine* getBaseStateMachine();
        const AnimatorStateMachine* getBaseStateMachine() const;

        // Per-layer state machine access
        AnimatorStateMachine* getLayerStateMachine(uint32_t layerIndex);
        const AnimatorStateMachine* getLayerStateMachine(uint32_t layerIndex) const;

        // Shared parameter access (applied to all layers)
        void setFloat(const std::string& name, float value);
        void setInt(const std::string& name, int32_t value);
        void setBool(const std::string& name, bool value);
        void setTrigger(const std::string& name);

        float getFloat(const std::string& name) const;
        int32_t getInt(const std::string& name) const;
        bool getBool(const std::string& name) const;

        // Playback control (all layers)
        void play();
        void pause();
        void stop();
        void reset();

        bool isInitialized() const { return initialized; }
        bool isPlaying() const;
        bool isBlending() const;

        std::string getCurrentStateName() const;
        float getNormalizedTime() const;

        // Seconds-per-frame of the base layer's current clip (one source frame). Falls back to
        // 1/30s. Used by the prefab-rig preview frame-step scrub (VK-1433). Does not advance time.
        float getCurrentClipFrameDuration() const;

        // Duration (seconds) of the base layer's current state clip (0 if unresolvable). Used by
        // the prefab-rig preview to convert a frame step into a normalized seek (VK-1433).
        float getCurrentStateDuration() const;

        // Editor-only absolute seek (VK-1433 prefab-rig preview scrub). Seeks the base layer's
        // state machine to clamp(t,0,1) of its current state, then recomposes finalBoneMatrices
        // via blendLayers(). update()/Play behavior is unchanged (this is a separate path).
        void setNormalizedTime(float t);

        bool forceTransitionTo(const std::string& stateName, float blendDuration = 0.25f);

        // Root motion (base layer only)
        void setRootMotionEnabled(bool enabled);
        glm::vec3 consumeRootMotionDelta();

        // Events of the layers that advanced in the last update(), each with its layer (VK-1829)
        const std::vector<FiredLayerEvent>& getFiredEvents() const;

        // Socket computation
        void computeSocketTransforms(const std::vector<animator::SocketDefinition>& sockets,
                                      std::vector<glm::mat4>& outSocketModelTransforms) const;
        // VK-1880: on another palette than this stack's own: the one a ragdoll is drawn with.
        void computeSocketTransforms(const std::vector<animator::SocketDefinition>& sockets,
                                      const std::vector<glm::mat4>& palette,
                                      std::vector<glm::mat4>& outSocketModelTransforms) const;

        // Snapshot/restore support
        const std::vector<AnimationLayerRuntime>& getLayers() const { return layers; }
        const animator::AnimatorRuntimeParameters& getSharedParameters() const { return sharedParameters; }
        void restoreLayerState(uint32_t layerIndex, const AnimatorStateMachineState& machineState,
                               float clipTime, bool clipPlaying, float weight);
        void restoreSharedParameters(const std::unordered_map<std::string, std::variant<float, int32_t, bool>>& params);

        // Access to animator data for editor/service layer
        const animator::AnimatorData* getAnimatorData() const { return animatorData; }

    private:
        std::vector<AnimationLayerRuntime> layers;
        std::vector<glm::mat4> finalBoneMatrices;
        const animator::AnimatorData* animatorData = nullptr;
        const resource::SkeletonData* skeletonData = nullptr;
        const RetargetContext* retargetContext = nullptr; // null = native skeleton (VK-910)
        AnimationLoadCallback animationLoadCallback;
        animator::AnimatorRuntimeParameters sharedParameters;
        bool initialized = false;
        std::vector<FiredLayerEvent> firedEvents;

        // The layer walk of update() and advanceWithoutPose() (VK-1838): false when the stack is not initialized.
        bool advanceLayers(float deltaTime, bool evaluatePose);

        void blendLayers();
        void evaluateBaseLayerPose();
        std::vector<glm::mat4> evaluateLayerPose(AnimationLayerRuntime& layer);
        void applyOverlayLayer(AnimationLayerRuntime& layer);

        void resolveBoneMasks();
        const animator::BoneMaskDefinition* findBoneMaskDefinition(const std::string& maskName) const;
        void resolveBoneMaskIndices(AnimationLayerRuntime& layer, const animator::BoneMaskDefinition& maskDef);

        void initializeSharedParameters(const animator::AnimatorData& data);
        void initializeLayerRuntimes(const animator::AnimatorData& data);
        void initializeSingleGraphLayer(const animator::AnimatorData& data);

        void computeReferencePose(AnimationLayerRuntime& layer);
        const resource::AnimationData* findReferencePoseClip(const AnimationLayerRuntime& layer) const;
        void updateDirectClipPlayback(AnimationLayerRuntime& layer, float deltaTime);
    };
#pragma warning(pop)
}
