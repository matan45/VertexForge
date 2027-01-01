#pragma once
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <string>
#include <vector>
#include <map>
#include <cstdint>
#include <entt/entt.hpp>
#include "../uuid/UUID.hpp"
#include "../asset/AssetRef.hpp"
#include "../rendertexture/RenderTextureTypes.hpp"
#include "../material/MaterialTypes.hpp"

namespace components
{
    struct WorldTransformComponent
    {
        // Identity until SceneGraphSystem computes the real world transform.
        // Leaving this uninitialized lets same-frame consumers (notably the
        // multi-selection gizmo) decompose indeterminate values into NaNs.
        glm::mat4 worldMatrix{1.0f};
    };

    struct ParentComponent
    {
        entt::entity parent = entt::null;
    };

    struct ChildrenComponent
    {
        std::vector<entt::entity> children;
    };

    struct NameComponent
    {
        std::string name;
        bool isActive = true;
    };

    struct UUIDComponent
    {
        uuid::UUID id;

        UUIDComponent() : id()
        {
        }

        explicit UUIDComponent(uuid::UUID existingId) : id(existingId)
        {
        }

        explicit UUIDComponent(uint64_t existingId) : id(existingId)
        {
        }
    };

    struct IBLComponent
    {
        asset::AssetRef hdrRef;
        // VK-1574: global IBL knobs applied live in the ambient block (no re-bake).
        float intensity = 1.0f;    // multiplies ambient irradiance + specular
        float rotationDeg = 0.0f;  // Y-rotation of the environment sample direction
        glm::vec3 tint{1.0f};      // per-channel ambient tint
    };

    struct WorldSectorComponent
    {
        struct OpenSector
        {
            uint8_t gridIndex = 0;
            int32_t x = 0;
            int32_t z = 0;
        };

        // Empty: the scene has no world, and none is looked for beside the scene file (VK-1947).
        std::string worldFilePath;
        // VK-1950: the sectors that were loaded at the last save. The editor loads them again with the scene, whose
        // file does not hold their entities. Play and a shipped game ignore them.
        std::vector<OpenSector> openSectors;
    };

    // VK-1597: UE5 World Partition's "Is Spatially Loaded", per entity. false keeps the entity out
    // of every World Sector, so it lives in the scene file and survives any sector unload - the
    // same path the type skip-list (terrain / ocean / IBL / camera) has always used.
    //
    // ABSENT MEANS spatiallyLoaded == true. Only an entity the user has deliberately pinned carries
    // the component, so nothing about existing scenes or .vfsector payloads changes.
    //
    // Engine infrastructure, deliberately not a plugin component: the sector bucketer in Services
    // has to see it with no plugin loaded.
    struct StreamingPolicyComponent
    {
        bool spatiallyLoaded = true;

        // VK-1599: which named runtime grid this entity streams on. 0 is the primary grid, which
        // every world has and which drives terrain, ocean, navmesh and HLOD; higher indices are
        // the world's extra grids, each with its own cell size and radii. Serialized only when
        // non-zero, so a scene that never touched grids is byte-identical.
        uint8_t gridIndex = 0;
    };

    struct HLODProxyComponent
    {
        int32_t cellX = 0;
        int32_t cellZ = 0;
        uint8_t tier = 0;

        // VK-1594: 0 = fully visible, 1 = fully faded out. Written every frame by
        // HLODProxyManager::update while a tier handoff is in flight and read by
        // FramePreparationSystem, which forwards it to the GPU dither crossfade. Not serialized -
        // proxy entities are runtime-only and are rebuilt on every load.
        float crossfadeAlpha = 0.0f;

        HLODProxyComponent() = default;
        HLODProxyComponent(int32_t x, int32_t z, uint8_t t) : cellX(x), cellZ(z), tier(t) {}
    };

    struct AdditiveSceneComponent
    {
        std::string sceneName;
        std::string scenePath;
    };

    // Records the source .vfPrefab a scene entity was instantiated from, so the
    // editor can re-save ("Update Prefab") edits back onto that asset. Set on the
    // instance root only; scene-serialized so the link survives save/load.
    struct PrefabInstanceComponent
    {
        std::string sourcePrefabPath;
    };

    struct TransformComponent
    {
        glm::vec3 position{0.0f};
        glm::vec3 rotation{0.0f};
        glm::vec3 scale{1.0f};
        bool isDirty = true;
        bool isStatic = true;

        glm::mat4 getMatrix() const
        {
            auto transform = glm::mat4(1.0f);
            transform = glm::translate(transform, position);
            transform = glm::rotate(transform, glm::radians(rotation.x), glm::vec3(1, 0, 0));
            transform = glm::rotate(transform, glm::radians(rotation.y), glm::vec3(0, 1, 0));
            transform = glm::rotate(transform, glm::radians(rotation.z), glm::vec3(0, 0, 1));
            transform = glm::scale(transform, scale);
            return transform;
        }
    };

    struct CameraComponent
    {
        glm::mat4 projectionMatrix{1.0f};
        glm::mat4 viewMatrix{1.0f};
        bool isPerspective = true;
        bool isPrimary = false;
        bool showFrustum = false;
        float fieldOfView = 90.0f;
        float orthoSize = 10.0f;
        float nearPlane = 0.1f;
        float farPlane = 2000.0f;
        float aspectRatio = 1.778f;

        uint32_t cameraId = 0;
        bool enableOcclusionCulling = true;
        bool isRegistered = false;

        // VK-1416: when true, a script owns the camera's view (and projection) matrices and the
        // engine's per-frame recompute is skipped (set by lookAt / setViewMatrix / setProjectionMatrix).
        bool viewMatrixOverride = false;

        // VK-1415: per-camera render-visibility mask. A mesh on render layer L is visible to this
        // camera only if bit L is set here. Default 0xFFFFFFFF = render all layers (legacy behavior).
        uint32_t cullingMask = 0xFFFFFFFFu;

        static inline uint32_t nextCameraId = 0;

        static uint32_t generateCameraId()
        {
            return nextCameraId++;
        }

        CameraComponent()
        {
            cameraId = generateCameraId();
            updateProjectionMatrix();
            viewMatrix = glm::lookAt(glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 0.0f, -1.0f),
                                     glm::vec3(0.0f, 1.0f, 0.0f));
        }

        void updateProjectionMatrix()
        {
            if (isPerspective)
            {
                projectionMatrix = glm::perspective(
                    glm::radians(fieldOfView),
                    aspectRatio,
                    nearPlane,
                    farPlane
                );
            }
            else
            {
                float orthoHalfWidth = orthoSize * aspectRatio;
                projectionMatrix = glm::ortho(
                    -orthoHalfWidth,
                    orthoHalfWidth,
                    -orthoSize,
                    orthoSize,
                    nearPlane,
                    farPlane
                );
            }

            projectionMatrix[1][1] *= -1;
        }

        void updateViewMatrix(const glm::vec3& position, const glm::vec3& rotation)
        {
            glm::mat4 model = glm::mat4(1.0f);
            model = glm::translate(model, position);
            model = glm::rotate(model, glm::radians(rotation.y), glm::vec3(0, 1, 0));
            model = glm::rotate(model, glm::radians(rotation.x), glm::vec3(1, 0, 0));
            model = glm::rotate(model, glm::radians(rotation.z), glm::vec3(0, 0, 1));

            viewMatrix = glm::inverse(model);
        }

        void updateViewMatrixFromWorld(const glm::mat4& worldMatrix)
        {
            viewMatrix = glm::inverse(worldMatrix);
        }

        // Build the camera view from the entity's world transform while interpreting the camera's
        // OWN rotation in camera (Y·X·Z) order. Two traps this avoids (VK-1350):
        //   * Inverting worldMatrix directly bakes in TransformComponent::getMatrix()'s object
        //     X·Y·Z order, whose fixed-pitch vertical look is cos(yaw)·sin(pitch) — it zeroes at
        //     yaw=±90° and flips sign past it (the sky-flip).
        //   * Decomposing worldMatrix to Euler goes through extractEulerAngleXYZ, whose gimbal
        //     singularity is on the middle (yaw) axis at ±90°, producing the same flip.
        // Instead, strip the local object-order rotation back out of the world matrix (recovering
        // the parent's world transform exactly) and re-apply the local rotation in camera order.
        // This keeps a rotating parent's orientation (child/vehicle cameras) and never extracts an
        // Euler angle, so there is no singularity. For a root camera the parent term is identity and
        // this reduces to a plain camera-order local view.
        void updateViewMatrixFromWorldEye(const glm::mat4& worldMatrix, const TransformComponent& localTransform)
        {
            glm::mat4 parentWorld = worldMatrix * glm::inverse(localTransform.getMatrix());

            glm::mat4 localCamera = glm::translate(glm::mat4(1.0f), localTransform.position);
            localCamera = glm::rotate(localCamera, glm::radians(localTransform.rotation.y), glm::vec3(0, 1, 0));
            localCamera = glm::rotate(localCamera, glm::radians(localTransform.rotation.x), glm::vec3(1, 0, 0));
            localCamera = glm::rotate(localCamera, glm::radians(localTransform.rotation.z), glm::vec3(0, 0, 1));
            localCamera = glm::scale(localCamera, localTransform.scale);

            viewMatrix = glm::inverse(parentWorld * localCamera);
        }
    };

    struct RenderTextureComponent
    {
        rendertexture::RenderTextureId textureId = rendertexture::INVALID_RENDER_TEXTURE_ID;
        uint32_t width = 512;
        uint32_t height = 512;
        rendertexture::UpdateMode updateMode = rendertexture::UpdateMode::EveryFrame;
        float fixedIntervalSeconds = 1.0f / 30.0f;
        glm::vec4 clearColor{0.0f, 0.0f, 0.0f, 1.0f};
        uint32_t priority = 0;
        bool enabled = true;
        bool renderShadows = false; // false = flat-lit (e.g. minimap); true = sample shadows
        bool tonemap = true; // true = match main viewport (tonemap/gamma); false = raw HDR (e.g. minimap)
        bool needsRender = true;
        float timeSinceLastRender = 0.0f;

        // VK-1414: pull the RTT view from a SEPARATE camera entity (security cam / portal) instead
        // of requiring a CameraComponent on this same entity. entt::null (default) preserves the
        // legacy RTT-is-camera behavior. An entity reference, see scene/EntityReference.hpp.
        entt::entity sourceCamera = entt::null;
        std::string sourceCameraName;
        uint64_t sourceCameraUUID = 0;
    };

    struct MeshComponent
    {
        asset::AssetRef meshRef;
        asset::AssetRef animatorRef;
        // Optional .vfretarget binding (VK-910). When valid, the animator's clips are
        // retargeted from their authored (source) skeleton onto this mesh's skeleton.
        asset::AssetRef retargetRef;
        bool showBoundingBox = false;
        bool applyRootMotion = false;
        float maxDrawDistance = 0.0f; // 0 = use category default from render config
        int32_t submeshIndex = -1; // -1 = render all, >= 0 = render only this submesh
        // VK-1415: render-layer index 0-31. Packed into GPUObjectData.flags and matched against a
        // camera's cullingMask in the GPU cull shader. Default 0 = visible to any default-mask camera.
        uint32_t renderLayer = 0;
    };

    struct MaterialComponent
    {
        asset::AssetRef defaultMaterialRef;
        std::map<std::string, asset::AssetRef> subMeshMaterials;
        // Per-entity runtime overrides of the material's named parameters (typed —
        // scalar/vec2/vec3/vec4). Applied on top of instance overrides at extraction.
        std::map<std::string, material::ParameterValue> parameterOverrides;

        // VK-1418: per-entity binding of a material texture slot to a live RTT. Key = slot name
        // ("albedo" | "emission"). An entity reference, see scene/EntityReference.hpp.
        struct RenderTextureSlotBinding
        {
            std::string sourceName;
            entt::entity source = entt::null;
            uint64_t sourceUUID = 0;
        };
        std::map<std::string, RenderTextureSlotBinding> renderTextureSlotBindings;

        void setSubMeshMaterial(const std::string& submeshName, const asset::AssetRef& matRef)
        {
            subMeshMaterials[submeshName] = matRef;
        }

        void setDefaultMaterial(const asset::AssetRef& matRef)
        {
            defaultMaterialRef = matRef;
        }

        asset::AssetRef getMaterialForSubmesh(const std::string& submeshName) const
        {
            auto it = subMeshMaterials.find(submeshName);
            if (it != subMeshMaterials.end())
            {
                return it->second;
            }
            return defaultMaterialRef;
        }
    };
}
