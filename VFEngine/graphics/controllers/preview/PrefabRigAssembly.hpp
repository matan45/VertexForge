#pragma once

// VK-1433 Layer A — Prefab Rig Preview, standalone entt-free assembly.
//
// Given an in-memory PrefabRigDesc (parsed from a .vfPrefab by the editor window),
// PrefabRigAssembly assembles a multi-part character rig and advances it every
// frame using the engine's PURE solvers — the SAME math/order as main-scene Play,
// but WITHOUT ever touching the shared scene::EntityRegistry. No entt entity is
// ever created here (the isolation invariant of the ticket).
//
// The per-frame update order mirrors Play exactly (line refs pinned in the .cpp):
//   1. each skeletal part: animator->update(dt)  (or evaluateRestPose() if paused)
//   2. resolve the attachment chain in topological (parent-before-child) order,
//      composing each child's partWorld from its parent's socket world transform.
//   3. each IK chain: feed the runtime target from the bound part's grip socket.
//   4. each body part with chains: IKPostProcessor::applyIK on its bone matrices.
//   5. with chains, step 2 again: Play places attachments on the bones as IK left them.
//
// The pure math is factored into the free functions in namespace prefabrig below so
// it is unit-testable on the CPU with hand-built SkeletonData/SocketDefinition
// inputs (no AnimationLayerStack, no Vulkan, no assets) — see
// tests/test_prefab_rig_assembly.cpp.

#include "../../animation/AnimationLayerStack.hpp"
#include "../../animation/AnimationDataCache.hpp"
#include "../../animation/RetargetContext.hpp"
#include "animator/SocketTypes.hpp"
#include "animator/IKTypes.hpp"
#include "components/IKComponent.hpp"
#include "resource/Types.hpp"

#include <glm/glm.hpp>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace controllers
{
    // ----------------------------------------------------------------------
    // Input description (asset-agnostic; built by the window from prefab JSON).
    // ----------------------------------------------------------------------

    struct PrefabRigPart
    {
        std::string meshPath;           // .vfMesh (skeletal or static)
        std::string animatorPath;       // empty => no animator (a static part, or a skinned one in its bind pose)
        std::string retargetPath;       // empty => no retarget (.vfretarget map)

        int parentPartIndex = -1;       // -1 => root part
        std::string attachParentSocket; // bone/static socket name on the parent (empty for roots)

        // From the SocketAttachment-driven child transform. The translation is
        // intentionally NOT carried: the child rides the socket origin, matching
        // SocketAttachmentUpdater::applyModelOffset (translation dropped).
        glm::vec3 attachChildRotation{0.0f}; // degrees (Euler), as TransformComponent.rotation
        glm::vec3 attachChildScale{1.0f};

        // The mesh node's accumulated LOCAL transform within the prefab (its own + ancestor
        // TransformComponents). Applied to ROOT parts so the preview matches the scene viewport's
        // authored rotation/scale/position. Socketed children ignore it (socket drives their world).
        glm::mat4 localTransform{1.0f};

        // VK-1433 Layer B (rendering) material references, populated by the editor window
        // from the prefab's MaterialComponent. PrefabRigAssembly's simulation is material-
        // free and ignores these entirely; only the preview controller (Layer B) reads them.
        std::string defaultMaterialPath;                       // .vfMat/.vfMatInstance for the whole part
        std::map<std::string, std::string> subMeshMaterials;   // submesh name -> material path override
    };

    struct PrefabRigIK
    {
        animator::ik::IKChainConfig chain; // chainName/tipBoneName/chainBoneNames/constraints/weight/enabled

        int bodyPartIndex = -1;            // which skeletal part owns (solves) the chain
        int targetPartIndex = -1;          // part whose socket drives the target (editor-transient binding)
        std::string targetSocketName;      // grip socket name on the target part (editor-transient binding)
    };

    struct PrefabRigDesc
    {
        std::vector<PrefabRigPart> parts;
        std::vector<PrefabRigIK> ik;
    };

    // ----------------------------------------------------------------------
    // Pure, CPU-testable math (no AnimationLayerStack / Vulkan / assets).
    // Each function mirrors a verified Play formula; the comment pins the source.
    // ----------------------------------------------------------------------
    namespace prefabrig
    {
        // Bone-socket model transform for one socket, the same animator::skinnedSocketModelTransform the
        // game uses (VK-1893): the offset is in the bone's own axes, without the bone's scale.
        // Without a bone (-1) it is the plain offset; an index the skeleton does not have gives identity.
        glm::mat4 socketModelTransform(const std::vector<glm::mat4>& boneMatrices,
                                       const std::vector<glm::mat4>& bindPoses,
                                       const animator::SocketDefinition& socket);

        // Child world transform from a resolved socket world transform. Mirrors
        // SocketAttachmentUpdater::applyModelOffset:
        //   entityLocal = mat4_cast(math::quatFromEulerDegrees(rotationDeg)) * scale(scaleVec)
        //                 (the order of TransformComponent::getMatrix, VK-1890)
        //   childWorld  = socketWorld * entityLocal       (the socket TRANSLATION is the
        //                                                   only positional contribution —
        //                                                   the child's own translation is
        //                                                   intentionally dropped)
        glm::mat4 composeChildWorld(const glm::mat4& socketWorld,
                                    const glm::vec3& childRotationDeg,
                                    const glm::vec3& childScale);

        // World-space IK target origin of a grip on the target part. gripModel is the grip socket in
        // that part's model space: on its bone when the part is skinned (VK-1893), else its offset.
        glm::vec3 ikTargetFromSocket(const glm::mat4& targetPartWorld,
                                     const glm::mat4& gripModel);
    }

    // ----------------------------------------------------------------------
    // PrefabRigAssembly — owns the per-part state and advances it each frame.
    // ----------------------------------------------------------------------
    class PrefabRigAssembly
    {
    public:
        PrefabRigAssembly();
        ~PrefabRigAssembly();

        PrefabRigAssembly(const PrefabRigAssembly&) = delete;
        PrefabRigAssembly& operator=(const PrefabRigAssembly&) = delete;
        PrefabRigAssembly(PrefabRigAssembly&&) = delete;            // holds self-referential pointers
        PrefabRigAssembly& operator=(PrefabRigAssembly&&) = delete;

        // Loads skeletons/sockets/animators from disk (via AnimationDataCache) and builds
        // one AnimationLayerStack per skeletal part. Returns false (and logs) if no part
        // could be built; partially-built parts are kept (a static-only part is valid).
        // Re-calling rebuilds from scratch.
        bool build(const PrefabRigDesc& desc);

        // Cheap transform-only refresh: applies a STRUCTURE-IDENTICAL desc's transform fields
        // (a root part's localTransform, a child part's attachRotationDeg/attachScale) in place,
        // WITHOUT reloading any skeleton/animator/socket/mesh data — the disk+GPU cost a full
        // build() pays. Returns false if the structure drifted (part count / mesh / animator /
        // retarget / parent / attach socket / IK count changed) so the caller can fall back to a
        // full build(). Folds the new transforms into partWorld immediately (resolveAttachmentsAndIK).
        bool updateTransformsFromDesc(const PrefabRigDesc& desc);

        // Advances animators, resolves attachments (topological), feeds + applies IK.
        // Order identical to Play (see the .cpp). No-op if not built.
        void update(float dt);

        bool isBuilt() const { return built; }
        size_t partCount() const { return parts.size(); }

        // --- Accessors for Layer B (rendering) ------------------------------
        // Composed (post-IK) bone matrices for an animated part; identities (the bind pose) for a part
        // without an animator; empty for an out-of-range index.
        const std::vector<glm::mat4>& boneMatrices(size_t part) const;
        // Model->world matrix for a part (root = preview/turntable model matrix).
        glm::mat4 partWorld(size_t part) const;
        // Mesh path of a part (for the renderer to load geometry), "" if out of range.
        const std::string& meshPath(size_t part) const;
        // Path of a part's .vfAnimator, "" without one or out of range.
        const std::string& animatorPath(size_t part) const;
        // The part's mesh has a skeleton, with or without an animator.
        bool isSkeletalPart(size_t part) const;

        // Read-only skeleton (bind poses + per-bone parentIndex + bone names) for a skeletal
        // part, so an editor overlay can draw the bone hierarchy. Combine with boneMatrices(part)
        // and the prefabrig joint formula to place joints in world space. Returns a reference to
        // an empty static SkeletonData for static parts or an out-of-range index (never dangles),
        // matching the emptyMatrices / emptySockets idiom. Pure data; does not affect update().
        const resource::SkeletonData& skeleton(size_t part) const;

        // --- Authoring accessors (live edit, no disk round-trip) ------------
        // Mutating these is reflected on the next update(): editable bone/static sockets
        // per part, and the IK chain configs. Returns a reference to an empty static
        // vector for an out-of-range part (never dangles).
        std::vector<animator::SocketDefinition>& editableSockets(size_t part);
        const std::vector<animator::SocketDefinition>& editableSockets(size_t part) const;
        std::vector<animator::ik::IKChainConfig>& editableChains();
        const std::vector<animator::ik::IKChainConfig>& editableChains() const;

        // Re-runs the by-name binding resolution that build() does (a child part's index into its
        // PARENT's sockets, and an IK chain's index into its TARGET part's sockets) using the cached
        // source names. Call this after overwriting a part's editableSockets() — a rename/reorder
        // would otherwise leave those cached indices stale (attachment / IK silently follows the
        // wrong socket until a full rebuild). The next resolveAttachmentsAndIK() uses fresh indices.
        void reresolveSocketBindings();

        // The sockets and IK chain configs edited since build(). They exist nowhere else until they are saved to the
        // mesh, so a rig built again because a file changed takes them over: apply them after its build().
        struct AuthoringEdits
        {
            struct PartSockets
            {
                size_t part = 0;
                std::string meshPath;
                std::vector<animator::SocketDefinition> sockets;
            };
            std::vector<PartSockets> sockets;                 // edited parts only
            std::vector<animator::ik::IKChainConfig> chains;  // all of them, empty when none was edited
        };
        AuthoringEdits authoringEdits() const;
        void applyAuthoringEdits(const AuthoringEdits& edits);

        // --- IK overlay state (read-only, populated by update()) ------------
        // Resolved per-chain data for an editor overlay: which body part solves it, the resolved
        // tip bone index on that part (-1 if unresolved), the world-space target position fed to
        // the solver, and whether the chain currently has a valid bound target (drives whether
        // the overlay should draw it). Parallel to editableChains(). Computed by the last
        // update()/scrub; pure read-back, no behavior change.
        struct IKOverlayInfo
        {
            int bodyPartIndex = -1;
            int resolvedTipIndex = -1;
            glm::vec3 targetPosition{0.0f};
            bool active = false;
        };
        IKOverlayInfo ikOverlayInfo(size_t chainIndex) const;

        // --- State / parameter control (pass-throughs) ----------------------
        // Force a state on a skeletal part's animator (state picker). No-op if the part
        // is static / out of range.
        bool forceState(size_t part, const std::string& stateName, float blendDuration = 0.25f);
        // Animator data for the state picker (graph.states); nullptr if static/out of range.
        const animator::AnimatorData* animatorData(size_t part) const;

        void setBool(size_t part, const std::string& name, bool value);
        void setFloat(size_t part, const std::string& name, float value);
        void setInt(size_t part, const std::string& name, int32_t value);
        void setTrigger(size_t part, const std::string& name);

        // Playback: paused parts hold their evaluated pose (evaluateRestPose) instead of
        // advancing time. Applies to every skeletal part.
        void play();
        void pause();
        bool isPaused() const { return paused; }

        // --- Frame-by-frame scrub (VK-1433, skeletal parts) -----------------
        // Advance ONE skeletal part's animator by frames * frameDt seconds (frameDt derived from
        // the part's current clip; ±frames step forward/back), even while the rig is paused, then
        // re-resolve attachments + IK so attached parts follow. No-op on static / out-of-range
        // parts. Play behavior is unaffected (this drives the same AnimationLayerStack::update).
        void stepFrame(size_t part, int frames);
        // Absolute seek of ONE skeletal part's animator to normalized [0,1] of its current state,
        // then re-resolve attachments + IK. No-op on static / out-of-range parts.
        void setNormalizedTime(size_t part, float t);
        // Current normalized time [0,1) of a skeletal part's base state (0 for static/out-of-range).
        float normalizedTime(size_t part) const;

        // --- Preview transform (VK-1433, EDITOR-TRANSIENT) ------------------
        // Per-part gizmo transform folded into the composed partWorld each update(), so editing a
        // parent moves its descendants too. NEVER serialized / written to the prefab/mesh/sockets;
        // it is reset to identity on rebuild and read back for the gizmo anchor. Root part's
        // preview transform moves the whole rig (it pre-multiplies rootModelMatrix).
        void setPartPreviewTransform(size_t part, const glm::mat4& m);
        const glm::mat4& partPreviewTransform(size_t part) const;
        // Resets every part's preview transform to identity (Reset Transform / rebuild / close).
        void resetPreviewTransforms();

        // Root (turntable) model matrix applied to root parts; propagates through the
        // attachment chain so a non-identity preview rotation still feeds IK correctly.
        void setRootModelMatrix(const glm::mat4& m) { rootModelMatrix = m; }
        const glm::mat4& rootModelMatrix_() const { return rootModelMatrix; }

    private:
        // Per-part state. SkeletonData is owned BY VALUE (a copy of the cache entry) so it
        // outlives `stack` (which holds &skeleton) and so editable sockets are independent
        // of the shared cache. retarget is owned per part and outlives `stack` too.
        struct Part
        {
            std::string meshPath;
            std::string animatorPath;
            std::string retargetPath;       // cached from the desc for structure-drift detection
            bool skeletal = false;

            resource::SkeletonData skeleton;                        // by value — outlives stack
            std::shared_ptr<animator::AnimatorData> animatorData;   // kept alive for the stack
            std::unique_ptr<animation::RetargetContext> retarget;   // null => native skeleton
            std::unique_ptr<animation::AnimationLayerStack> stack;  // built last, destroyed first

            std::vector<animator::SocketDefinition> sockets;        // editable authoring copy
            std::vector<animator::SocketDefinition> loadedSockets;  // as build() read them

            int parentIndex = -1;
            int parentSocketIndex = -1;                             // index into parent.sockets, -1 if absent
            std::string attachParentSocket;                         // cached from the desc for structure-drift detection
            glm::vec3 attachRotationDeg{0.0f};
            glm::vec3 attachScale{1.0f};

            // Accumulated local-to-prefab-root transform (authored TRS). Folded into a ROOT part's
            // partWorld so the preview reflects the prefab's rotation/scale like the viewport.
            glm::mat4 localTransform{1.0f};

            // Editor-transient gizmo transform (VK-1433). Folded into partWorld each update() so it
            // propagates to children. Default identity; reset on rebuild. NOT serialized.
            glm::mat4 previewTransform{1.0f};

            glm::mat4 partWorld{1.0f};

            // Identity bone set for parts without an animator (Layer B feeds this to the skinned pipeline).
            std::vector<glm::mat4> identityBones;
        };

        // One runtime state per IK chain, plus the resolved part/socket binding.
        struct Chain
        {
            int bodyPartIndex = -1;
            int targetPartIndex = -1;
            int targetSocketIndex = -1;                             // index into target part's sockets
            std::string targetSocketName;                           // cached source name, for re-resolving targetSocketIndex
            components::IKChainRuntimeState runtimeState;
        };

        void clear();
        void resolveTopologicalOrder();
        // Resolve the attachment chain (topological) then feed + apply IK. Shared by update() and
        // the frame-step / seek paths (which advance one animator, then re-resolve the rig).
        // IK bends the palettes in place, so they must hold the animators' own poses here.
        void resolveAttachmentsAndIK();
        // Outside update(): gives every part its animator's pose back, without the IK of the last resolve, then
        // resolves. Solving again on a bent pose reached further for the target than the chain's weight says.
        void resolveAgain();
        // Builds a RetargetContext for a skeletal part from a .vfretarget map path. Mirrors
        // RuntimeAnimatorSystem::makeRetargetContext. nullptr if unavailable/empty.
        std::unique_ptr<animation::RetargetContext> buildRetargetForPart(const Part& part,
                                                                         const std::string& retargetPath);

        // Cache MUST outlive every stack: it owns the skeleton/animation data the stacks
        // reference through the load callback. Declared FIRST so it is destroyed LAST.
        animation::AnimationDataCache dataCache;

        std::vector<Part> parts;
        std::vector<animator::ik::IKChainConfig> chainConfigs; // editable; parallel to `chains`
        std::vector<animator::ik::IKChainConfig> loadedChainConfigs; // as build() got them
        std::vector<Chain> chains;
        std::vector<size_t> topoOrder;                         // part indices, parents before children

        glm::mat4 rootModelMatrix{1.0f};
        bool built = false;
        bool paused = false;

        // Returned for out-of-range accessors so callers never dangle.
        std::vector<glm::mat4> emptyMatrices;
        std::vector<animator::SocketDefinition> emptySockets;
        resource::SkeletonData emptySkeleton;
    };
}
