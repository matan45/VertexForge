#pragma once
#include <memory>
#include <string>
#include <string_view>
#include <any>
#include <utility>
#include <vector>
#include <functional>
#include <entt/entt.hpp>
#include <nlohmann/json.hpp>
#include <glm/glm.hpp>
#include "../../services/data/RenderHookTypes.hpp"
#include "../../services/data/CustomPipelineTypes.hpp"
#include "../../services/data/PostProcessEffectTypes.hpp"
#include "../../services/data/PluginTextureTypes.hpp"
#include "../../services/events/EventTypes.hpp"
#include "../../services/interfaces/audio/IAudioService.hpp"
#include "../../services/interfaces/physics/IPhysicsService.hpp"
#include "../../utilities/terrain/TerrainHitResult.hpp"
#include "../../utilities/terrain/TerrainHeightAtResult.hpp"
#include "../../utilities/navigation/NavmeshData.hpp"
#include "../../services/data/VFXTypes.hpp"
#include "FieldAttributes.hpp"
#include "PluginAssetType.hpp"      // VK-1449: PluginAssetTypeDesc / PluginAssetTypeHandle
#include "PluginMcpTool.hpp"        // VK-1652: PluginMcpToolDesc / PluginMcpToolResult

#include <plugin/PluginHostApi.h>   // mType plugin C ABI (MTypeNativeFn, MTypePluginHost)

struct ImGuiContext;

namespace events {
    class EventDispatcher;
}

namespace controllers::imguiHandler {
    class ImguiWindow;
}

namespace pipeline {
    class PipelineStage;
}

namespace import {
    class AssetImporter;
}

namespace plugin {

    // Type-erased bridge for accessing plugin-defined native components from the engine.
    // Lambdas are instantiated in the plugin DLL (correct type_index) but stored engine-side.
    struct MetaComponentBridge {
        entt::id_type typeId = 0;
        // Owning copy — was previously `const char*`, but the engine stores bridges
        // by value in a static cache that outlives the plugin DLL's string storage.
        // A raw pointer would dangle on plugin unload. std::string deep-copies.
        std::string name;
        std::string pluginName;
        entt::meta_type metaType;  // Resolved from plugin DLL's meta context
        std::function<void*(entt::registry&, entt::entity)> tryGet;
        std::function<void(entt::registry&, entt::entity)> emplace;
        std::function<void(entt::registry&, entt::entity)> remove;
        std::function<bool(entt::registry&, entt::entity)> has;
        // Collect all entities holding this component (view<T> instantiated in the plugin DLL).
        std::function<std::vector<entt::entity>(entt::registry&)> findAll;
    };

    namespace capability {
        constexpr std::string_view editor   = "editor";
        constexpr std::string_view audio    = "audio";
        constexpr std::string_view physics  = "physics";
        constexpr std::string_view import_  = "import";
        constexpr std::string_view scripting = "scripting";
        constexpr std::string_view graphics = "graphics";
        constexpr std::string_view terrain  = "terrain";
        constexpr std::string_view input    = "input";
        constexpr std::string_view navmesh  = "navmesh";
        constexpr std::string_view vfx      = "vfx";
    }

    class PluginContext
    {
    public:
        virtual ~PluginContext() = default;

        // === Event System Access ===

        // Returns the global EventDispatcher singleton.
        virtual events::EventDispatcher& getEventDispatcher() = 0;

        // Track an EventDispatcher subscription (getEventDispatcher().subscribe<T>) for automatic
        // cleanup when the plugin is unloaded. Returns the same token passed in.
        // Not for subscribeEvent tokens: those are already tracked, and are ignored here (VK-1855).
        virtual events::SubscriptionToken managedSubscribe(events::SubscriptionToken token) = 0;

        // === Editor Window Registration ===
        // Only available when hasCapability(capability::editor) is true.
        // With a non-empty title, the window appears in the editor's "Plugins"
        // main-menu dropdown and can be opened/closed there (starts visible).
        // With an empty title it is always drawn (legacy behavior).
        virtual void registerEditorWindow(std::shared_ptr<controllers::imguiHandler::ImguiWindow> window,
                                          const std::string& title = "") = 0;

        // === MCP Tools (API v22) ===
        // Only available when hasCapability(capability::editor) is true.
        // Contributes a tool to the Editor's MCP server so an AI agent can call it
        // next to the built-in tools. The agent sees it as "<plugin>_<name>" (plugin
        // name lower-cased, other characters replaced by '_', at most 48 chars).
        // The handler always runs on the editor main thread. Returns false (and logs)
        // when the tool is invalid (name not [a-z0-9_]{1,32}, empty handler,
        // inputSchema.type != "object") or its qualified name collides with another
        // plugin's tool; re-registering the same name replaces this plugin's tool.
        // Tools are hidden while the plugin is inactive and dropped on unload.
        virtual bool registerMcpTool(PluginMcpToolDesc tool) = 0;
        virtual void unregisterMcpTool(const std::string& name) = 0;

        // === Import Pipeline Extension ===
        // Only available when hasCapability(capability::import_) is true.
        virtual void registerImportStage(std::unique_ptr<pipeline::PipelineStage> stage) = 0;

        // === Asset Importer Registration (API v12) ===
        // Register a full custom asset importer (detection + processing +
        // output format + declarative import-dialog options) — it behaves like
        // a built-in: appears in the import dialog's file filters and its
        // chosen options arrive in ImportConfig::customOptions. Implement
        // import::AssetImporter (sdk include/VFEngine/import). Register only
        // during onInitialize; auto-unregistered (after draining in-flight
        // imports) before the plugin unloads.
        // Only available when hasCapability(capability::import_) is true.
        virtual void registerAssetImporter(std::unique_ptr<import::AssetImporter> importer) = 0;

        // === Script Native Functions (API v10 — mType plugin C ABI) ===
        // Register a native function callable from mType scripts, using mType's
        // standard plugin ABI (sdk/deps/mType/plugin/PluginHostApi.h). The
        // function receives an MTypeContext* plus MTypeValue* args and talks to
        // the interpreter exclusively through the MTypePluginHost vtable from
        // getScriptHost() — makeInt/getFloat, arrayLen/arrayGet/arraySet/
        // makeArray, objGet/objSet/makeObject, raiseError, even reentrant
        // callFunction/callMethod. All value manipulation executes engine-side;
        // MTypeValue* lifetimes are per-call (copy scalars out to retain).
        // Only available when hasCapability(capability::scripting) is true.
        // Auto-unregistered on plugin unload.
        virtual void registerScriptFunction(const std::string& name, MTypeNativeFn fn, void* userData) = 0;

        // The process-stable mType host vtable used inside registered natives.
        // Null when the scripting capability is unavailable.
        virtual const MTypePluginHost* getScriptHost() = 0;

        // === Graphics Render Hooks ===
        // Only available when hasCapability(capability::graphics) is true.
        // Register a callback at a specific render pass injection point.
        virtual RenderHookHandle registerRenderPassHook(
            RenderPassHookPoint hookPoint,
            RenderHookCallback callback) = 0;

        // Unregister a previously registered render hook. Also cleaned up automatically on unload.
        virtual void unregisterRenderPassHook(RenderHookHandle handle) = 0;

        // === Custom Render Pipelines ===
        // Only available when hasCapability(capability::graphics) is true.
        // Handle-based custom shader rendering: the engine compiles the GLSL, owns all
        // Vulkan objects, and records the draws inside the scene pass (depth-tested
        // against scene geometry). No Vulkan calls ever cross the plugin DLL boundary.
        // All handles are cleaned up automatically on plugin unload.

        // Compile a custom shader and create a pipeline against the scene formats.
        // Returns an invalid handle on compile/creation failure (error is logged).
        virtual CustomPipelineHandle createCustomPipeline(const CustomPipelineDesc& desc) = 0;

        // Upload geometry to device-local GPU memory. Call at init time, not per frame.
        virtual CustomMeshHandle uploadCustomMesh(CustomMeshData data) = 0;

        // Enqueue one draw for the current frame (call each frame from onUpdate).
        // pushConstants must match the pipeline's pushConstantSize (may be empty if 0).
        virtual void drawCustomMesh(CustomPipelineHandle pipeline, CustomMeshHandle mesh,
                                    const glm::mat4& model,
                                    const std::vector<std::byte>& pushConstants = {}) = 0;

        virtual void destroyCustomPipeline(CustomPipelineHandle handle) = 0;
        virtual void destroyCustomMesh(CustomMeshHandle handle) = 0;

        // === Custom Post-Process Effects (API v13) ===
        // Only available when hasCapability(capability::graphics) is true.
        // Register a full-screen read-modify-write post-process effect: the plugin
        // supplies a fragment shader that samples the scene HDR color and an analytic
        // params block (<= MAX_POSTPROCESS_PARAMS_SIZE bytes). The engine prepends its
        // own fullscreen-triangle vertex stage, owns the scene-color sampler, the
        // ping-pong targets, every layout transition, and the chain ordering. No
        // Vulkan object crosses the DLL boundary. The effect is ordered relative to the
        // built-in tonemap via PostProcessEffectDesc::order (or customPriority). All
        // handles are cleaned up automatically on plugin unload, and the effect is
        // suppressed while the plugin is soft-disabled per-scene.
        //
        // The fragment shader must declare (see PostProcessEffectTypes.hpp):
        //   layout(location = 0) in  vec2 texCoord;
        //   layout(location = 0) out vec4 outColor;
        //   layout(set = 0, binding = 0) uniform sampler2D inputTexture;
        //   layout(push_constant) uniform PC { ... } pc;   // paramsSize bytes, optional
        virtual PostProcessEffectHandle registerPostProcessEffect(const PostProcessEffectDesc& desc) = 0;

        // Update the effect's analytic params (call each frame from onUpdate). `size`
        // must not exceed the desc's paramsSize; extra bytes are ignored.
        virtual void updatePostProcessEffectParams(PostProcessEffectHandle handle,
                                                   const void* params, size_t size) = 0;

        // Toggle the effect without unregistering (cheap; no shader recompile).
        virtual void setPostProcessEffectEnabled(PostProcessEffectHandle handle, bool enabled) = 0;

        virtual void unregisterPostProcessEffect(PostProcessEffectHandle handle) = 0;

        // === Plugin Textures ===
        // Only available when hasCapability(capability::graphics) is true.
        // Plugin-owned 2D GPU textures with per-frame CPU upload. The engine owns all
        // Vulkan objects; plugins only see opaque handles. All handles are cleaned up
        // automatically on plugin unload.

        // Create a 2D texture (R8 or RGBA8), zero-initialized. Call at init time.
        // Returns an invalid handle on failure (error is logged).
        virtual PluginTextureHandle createTexture2D(uint32_t width, uint32_t height,
                                                    TextureFormat format) = 0;

        // Stream CPU data to the texture (safe to call every frame). data must contain
        // exactly width * height * bytesPerPixel(format) tightly packed bytes; mismatched
        // sizes are rejected with a logged error. The upload lands before the next frame
        // is rendered.
        virtual void updateTexture2D(PluginTextureHandle handle, const void* data, size_t size) = 0;

        virtual void destroyTexture2D(PluginTextureHandle handle) = 0;

        // === UI texture source (VK-1488) ===
        // Expose a plugin texture as a generic UI image source. Returns a stable key
        // string to assign to a UIImage's external texture — set it on the target entity
        // via the _native_ui_setImageExternalTexture script native (or the UI service).
        // The engine repoints the texture into the UI bindless table every frame, so the
        // image updates live. Returns "" if the handle is unknown or graphics is
        // unavailable. Idempotent; requires the "graphics" capability. Auto-unregistered
        // on destroyTexture2D and on plugin unload.
        virtual std::string registerUITexture(PluginTextureHandle handle) = 0;
        virtual void unregisterUITexture(PluginTextureHandle handle) = 0;

        // === World-Space Mask ===
        // Designate one texture as a world-space mask, XZ-projected over
        // [worldMin.xz, worldMax.xz]. The mask's red channel modulates the scene per
        // WorldMaskParams: terrain albedo dims (albedo *= mix(terrainDimMin, 1, mask))
        // and entity fragments discard where mask < entityDiscardBelow. Fragments
        // outside the bounds are unaffected. One mask may be bound at a time; binding
        // again replaces it. The first bind compiles the mask sampling into the scene
        // shaders (one-time pipeline recreate); unbinding and toggling params.enabled
        // are free (no recreate).
        virtual void bindWorldMask(PluginTextureHandle handle,
                                   const glm::vec3& worldMin, const glm::vec3& worldMax,
                                   const WorldMaskParams& params) = 0;

        virtual void unbindWorldMask() = 0;

        // Update the bound mask's behavior (enabled / dim / discard) — UBO write only.
        virtual void setWorldMaskParams(const WorldMaskParams& params) = 0;

        // === Plugin Events ===
        // Dynamic event system for plugin-to-plugin and plugin-to-engine communication.
        // Uses string event names + JSON payloads (safe across DLL boundaries).

        // Publish a fire-and-forget notification. All subscribers receive it.
        virtual void publishEvent(const std::string& eventName, const nlohmann::json& data = {}) = 0;

        // Subscribe to a named event. Returns a subscription token (auto-cleaned on plugin unload).
        virtual events::SubscriptionToken subscribeEvent(const std::string& eventName,
                                                          std::function<void(const nlohmann::json&)> handler) = 0;

        // === ECS Registry Access ===
        // Returns the global EnTT entity registry.
        // Use this for direct component manipulation (add, get, view, emplace, etc.).
        // EnTT type IDs are shared across DLL boundaries via ECSRegistry DLL.
        // VK-1825: the first non-const view/get/storage/emplace of a type creates its pool, and a pool created while
        // frame tasks or the render thread run can corrupt the registry. Components registered through
        // registerNativeComponent get their pool at registration; for any other type a plugin uses, call
        // getRegistry().storage<T>() in onInitialize.
        virtual entt::registry& getRegistry() = 0;

        // === Capability Queries ===
        // Check if an engine capability is available. Use plugin::capability constants.
        virtual bool hasCapability(const std::string& capability) const = 0;

        // === ImGui Context ===
        // Plugins must call ImGui::SetCurrentContext() with this in onInitialize.
        virtual ImGuiContext* getImGuiContext() = 0;

        // === Plugin Data Directory ===
        // Returns a persistent directory path for this plugin's data storage.
        // An installed engine keeps it per user, in
        // %USERPROFILE%\.vertexforge\editor\plugin-data\<Name>; the dev tree in plugins/data/<Name>.
        virtual std::string getPluginDataPath() const = 0;

        // === Plugin Config Persistence ===
        // Save plugin settings to a JSON file in the plugin's data directory.
        // Creates the directory if it doesn't exist.
        virtual void saveConfig(const nlohmann::json& config) = 0;

        // Load plugin settings from the data directory.
        // Returns an empty JSON object if no config file exists or if it cannot be read. In the second case the next
        // saveConfig() first copies it to config.unreadable.json.
        virtual nlohmann::json loadConfig() = 0;

        // === Logging ===
        virtual void logInfo(const std::string& message) = 0;
        virtual void logWarning(const std::string& message) = 0;
        virtual void logError(const std::string& message) = 0;

        // === Audio API ===
        // Only available when hasCapability(capability::audio) is true.

        // Play a spatialized 3D sound at a world position. Returns a handle for controlling playback.
        virtual services::AudioHandle playSound3D(const std::string& path, glm::vec3 position,
                                                  const services::AudioParams& params = {}) = 0;
        // Play a streaming (non-3D) sound. Returns a handle for controlling playback.
        virtual services::AudioHandle playStreamingSound(const std::string& path,
                                                         const services::AudioParams& params = {}) = 0;
        virtual void stopSound(services::AudioHandle handle) = 0;
        virtual void pauseSound(services::AudioHandle handle) = 0;
        virtual void resumeSound(services::AudioHandle handle) = 0;
        virtual void setSoundVolume(services::AudioHandle handle, float volume) = 0;
        virtual void setSoundPitch(services::AudioHandle handle, float pitch) = 0;
        virtual bool isSoundPlaying(services::AudioHandle handle) = 0;
        virtual void setBusVolume(const std::string& busName, float volume) = 0;
        virtual float getBusVolume(const std::string& busName) = 0;

        // === Physics API ===
        // Only available when hasCapability(capability::physics) is true.

        // Cast a ray and return the first hit. Check hit.hit to see if anything was hit.
        virtual services::RaycastHit raycast(glm::vec3 origin, glm::vec3 direction,
                                             float maxDistance, uint16_t layerMask = 0xFFFF) = 0;
        // Cast a ray and return all hits along the ray.
        virtual std::vector<services::RaycastHit> raycastAll(glm::vec3 origin, glm::vec3 direction,
                                                              float maxDistance, uint16_t layerMask = 0xFFFF) = 0;
        virtual void applyForce(entt::entity entity, glm::vec3 force) = 0;
        virtual void applyImpulse(entt::entity entity, glm::vec3 impulse) = 0;
        virtual void setLinearVelocity(entt::entity entity, glm::vec3 velocity) = 0;
        virtual glm::vec3 getLinearVelocity(entt::entity entity) = 0;
        virtual glm::vec3 getAngularVelocity(entt::entity entity) = 0;
        virtual bool isGrounded(entt::entity entity) = 0;
        virtual bool hasRigidBody(entt::entity entity) = 0;
        virtual glm::vec3 getPhysicsPosition(entt::entity entity) = 0;

        // === Runtime Physics Body Creation ===
        // Only available when hasCapability(capability::physics) is true.

        // Build a real Jolt body for an entity from its Transform + Collider (+ optional
        // RigidBody) components — attach those via getRegistry() first. Supported shapes
        // (components::ColliderComponent::shape): Box, Sphere, Capsule, ConvexMesh,
        // TriangleMesh. Without a RigidBodyComponent the body is Static.
        // rebuild=true tears down an existing body first. Returns false on failure.
        virtual bool createPhysicsBody(entt::entity entity, bool rebuild = false) = 0;

        // Tear down the entity's physics body (its ECS components are left untouched).
        virtual bool destroyPhysicsBody(entt::entity entity) = 0;

        // Create a static Jolt height-field body from raw samples: a row-major
        // sampleCount x sampleCount grid of absolute Y heights, cell size vertexSpacing,
        // placed at worldOrigin. tileX/tileZ key multiple fields under one entity.
        // Destroyed automatically on plugin unload.
        virtual bool createHeightFieldBody(entt::entity entity, int32_t tileX, int32_t tileZ,
                                           std::vector<float> heightSamples, uint32_t sampleCount,
                                           glm::vec3 worldOrigin, float vertexSpacing,
                                           float friction = 0.5f, float restitution = 0.0f) = 0;

        virtual void destroyHeightFieldBody(entt::entity entity, int32_t tileX, int32_t tileZ) = 0;

        // === Terrain API ===
        // Only available when hasCapability(capability::terrain) is true.

        // Query terrain height at a world position. Check result.valid before using result.height.
        virtual terrain::TerrainHeightAtResult getTerrainHeightAt(float worldX, float worldZ) = 0;
        // Get the current terrain cursor raycast hit (from editor viewport).
        virtual terrain::TerrainHitResult getTerrainHit() = 0;
        virtual bool hasTerrainComponent(entt::entity entity) = 0;

        // === Input API ===
        // Only available when hasCapability(capability::input) is true.

        virtual bool isKeyDown(int keyCode) = 0;
        virtual bool isKeyPressed(int keyCode) = 0;
        virtual bool isMouseButtonDown(int button) = 0;
        virtual glm::vec2 getMousePosition() = 0;
        virtual glm::vec2 getMouseDelta() = 0;
        // Action-based input (uses registered action mappings).
        virtual bool isActionDown(const std::string& actionName) = 0;
        virtual bool isActionPressed(const std::string& actionName) = 0;
        virtual float getAxis1DValue(const std::string& axisName) = 0;
        virtual glm::vec2 getAxis2DValue(const std::string& axisName) = 0;

        // Mouse position relative to the active game viewport: the play-mode panel
        // inside the editor (panel offset subtracted), or the full window in the
        // standalone runtime. This is the coordinate space screenToWorldRay expects —
        // getMousePosition() returns raw window coordinates and will be offset by the
        // editor panel position.
        virtual glm::vec2 getViewportMousePosition() = 0;

        // Screen pixel -> world-space picking ray via the primary camera + active
        // viewport. Pass getViewportMousePosition() (viewport-relative), NOT
        // getMousePosition(). Returns false when no camera/viewport is available.
        virtual bool screenToWorldRay(glm::vec2 screenPos, glm::vec3& outOrigin, glm::vec3& outDirection) = 0;

        // === NavMesh API ===
        // Only available when hasCapability(capability::navmesh) is true.

        virtual void setAgentDestination(entt::entity entity, glm::vec3 target) = 0;
        virtual void stopAgent(entt::entity entity) = 0;
        virtual glm::vec3 getAgentVelocity(entt::entity entity) = 0;
        virtual float getAgentSpeed(entt::entity entity) = 0;
        // Find a path between two world positions. Check result.isValid before using waypoints.
        virtual navigation::NavPath findPath(glm::vec3 start, glm::vec3 end) = 0;
        virtual glm::vec3 getClosestPointOnNavmesh(glm::vec3 point, float searchRadius = 5.0f) = 0;
        virtual bool isPointOnNavmesh(glm::vec3 point, float tolerance = 0.5f) = 0;
        virtual bool hasNavmesh() = 0;

        // === VFX API ===
        // Only available when hasCapability(capability::vfx) is true.

        // Create a VFX instance from an asset path. Returns instance ID for controlling it.
        virtual services::VFXInstanceId createVFXInstance(const services::VFXRuntimeParams& params) = 0;
        virtual void destroyVFXInstance(services::VFXInstanceId instanceId) = 0;
        virtual void setVFXInstanceTransform(services::VFXInstanceId instanceId, const glm::mat4& worldTransform) = 0;
        virtual void playVFXInstance(services::VFXInstanceId instanceId) = 0;
        virtual void stopVFXInstance(services::VFXInstanceId instanceId) = 0;
        virtual bool isVFXInstancePlaying(services::VFXInstanceId instanceId) = 0;

        // === Native Component Registration ===
        // Register native C++ component types so the engine can discover, inspect, and manage them.
        // Uses type-erased bridges — no shared type IDs needed across DLL boundaries.

        // Register a type-erased component bridge for engine-side access (inspector, Add Component UI).
        virtual void registerComponentBridge(MetaComponentBridge bridge) = 0;

        // Attach per-field inspector metadata to a registered component field (API v14).
        // `component` / `field` are the names passed to registerNativeComponent / .data<>().
        // The attributes are deep-copied and stored engine-side (the fixed char arrays own
        // all string data), so nothing dangles when the plugin DLL unloads. Optional:
        // fields with no attributes draw exactly as before. Call during onInitialize.
        virtual void setFieldAttributes(const char* component, const char* field,
                                        const inspector::FieldAttributes& attrs) = 0;

        // Template helper — registers a native component with a bridge + meta reflection.
        // Instantiated in the plugin DLL so type_index is correct for that DLL.
        // Returns entt::meta_factory<T> for chaining .data<>() calls (used by auto-inspector).
        //
        // Usage:
        //   ctx->registerNativeComponent<Health>("Health")
        //       .data<&Health::maxHP>("maxHP")
        //       .data<&Health::currentHP>("currentHP");
        template<typename T>
        auto registerNativeComponent(const char* name)
        {
            entt::id_type id = entt::hashed_string::value(name);

            MetaComponentBridge bridge;
            bridge.typeId = id;
            bridge.name = name;
            bridge.tryGet = [](entt::registry& r, entt::entity e) -> void* {
                return r.try_get<T>(e);
            };
            bridge.emplace = [](entt::registry& r, entt::entity e) {
                if (!r.all_of<T>(e)) r.emplace<T>(e);
            };
            bridge.remove = [](entt::registry& r, entt::entity e) {
                if (r.all_of<T>(e)) r.remove<T>(e);
            };
            bridge.has = [](entt::registry& r, entt::entity e) -> bool {
                return r.all_of<T>(e);
            };
            bridge.findAll = [](entt::registry& r) -> std::vector<entt::entity> {
                std::vector<entt::entity> out;
                for (auto e : r.view<T>())
                    out.push_back(e);
                return out;
            };
            // Register meta type in plugin DLL's local context
            auto factory = entt::meta_factory<T>().type(id, name);
            bridge.metaType = entt::resolve<T>();
            registerComponentBridge(std::move(bridge));

            return factory;
        }

        // === Plugin Asset Type Registration (API v15 — VK-1449) ===
        // Declare a custom asset type (extension(s), Content Browser metadata,
        // Create-menu entry, dependency-scan opt-in, export inclusion) without
        // editing the engine's hardcoded asset tables. Register during
        // onInitialize; auto-unregistered on plugin unload. Returns an invalid
        // handle (operator bool == false) if the typeId or any extension
        // collides with a built-in or an already-registered type (first wins).
        // Double-click open-routing arrives as the "vf.asset.open" plugin event
        // ({typeId, path}); subscribe via subscribeEvent to open your editor.
        virtual PluginAssetTypeHandle registerAssetType(const PluginAssetTypeDesc& desc) = 0;
        virtual void unregisterAssetType(PluginAssetTypeHandle handle) = 0;

        // Resolve an asset GUID (hex string, e.g. asset::AssetRef::toHexString())
        // to its current file path via the engine asset database. Returns "" if
        // unknown. Lets a plugin USE the assets dragged into its AssetRef
        // component fields at runtime without linking the asset database.
        virtual std::string resolveAssetPath(const std::string& assetGuidHex) const = 0;

        // Resolve a project-relative asset path (e.g. "assets/gas/x.vfAbility")
        // to an absolute path using the loaded project's root, so a plugin can
        // load assets it references by path regardless of the process working
        // directory. Absolute inputs are returned normalized; with no project
        // loaded the input is normalized as-is.
        virtual std::string resolveProjectPath(const std::string& projectRelativePath) const = 0;

        // Return currently-known, resolved asset paths whose file extension
        // matches the supplied extension (case-insensitive, with or without a
        // leading dot). The result comes from the engine asset database;
        // plugins must treat it as a snapshot and rebuild their own indexes
        // after cache invalidation.
        virtual std::vector<std::string> findAssetPathsByExtension(const std::string& extension) const = 0;

        // === Writing Files (API v30 — VK-1938) ===
        // Replaces the file at `path` with `bytes`, or leaves it as it was: a full disk, a crash or a program that
        // holds the file never leaves half of it. Do not write files with std::ofstream, which empties the old file
        // first. `path` is absolute (see resolveProjectPath) and its folder must exist. False: `error` is a text for
        // the user. Any thread; waits up to a second for a program that has the file open. An AssetImporter uses
        // pipeline::ImportContext::writeOutput instead.
        [[nodiscard]] virtual bool writeFileAtomically(const std::string& path, std::string_view bytes,
                                                       std::string& error) const = 0;
    };

}
