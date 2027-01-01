# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Working Precision (make no mistakes)

Default to maximum precision and self-verification on every task:
- Verify facts, file contents, symbols, and API signatures against the source before acting — don't rely on memory or assumption.
- Mentally test code and re-derive any calculation before committing to it.
- State uncertainty explicitly rather than guessing; prefer accuracy over speed.
- Preserve behavior exactly when refactoring unless a change is the explicit goal.

## Subsystem rules

The detailed rules live beside the code, in a `CLAUDE.md` per subsystem, and bind as much as this file. Claude Code loads such a file by itself only when it reads something in that folder, so **read the file named here first** when the work reaches its topic from somewhere else (a service, a component, a test, an MCP tool, an editor window). Add a new rule to the matching file, not here.

| File | Read it before you touch |
|---|---|
| `tools/CLAUDE.md` | `engine.json`, `premake5 package-release`, the MSI and its uninstaller, code signing, exe version resources, the exported game's exe |
| `VFEngine/utilities/launch/CLAUDE.md` | the editor's command line, exit codes, `--launch-status`, `editor.lock`, UTF-8 paths, `.vfproj` loading and saving, the engine stamp, where the editor and a shipped game keep logs, saves and config, LoadGame |
| `launcher/CLAUDE.md` | the launcher (Java), `assets/templates/`, how `assets/scripts/lib` is shipped, or anything the launcher reads (`engine.json`, `--launch-status`, the exit codes, the lock, the `.vfproj` version stamps) |
| `VFEngine/services/impl/threading/CLAUDE.md` | frame tasks and their order, exclusive stages, `RegistryAccess`, EnTT pool creation |
| `VFEngine/graphics/CLAUDE.md` | per-frame GPU buffers and descriptors, render textures, previews, async compute, `Timer::getShaderTime()` |
| `VFEngine/graphics/render/upscaling/CLAUDE.md` | DLSS, motion vectors, jitter, exposure, Reflex and PCL markers, Streamline, swapchain creation, the validation layer, the Vulkan loader |
| `VFEngine/graphics/animation/CLAUDE.md` | animators, clips, root motion, animation events and LOD, bone palettes, ragdolls, sockets, IK, `.vfAnimator` |
| `VFEngine/graphics/render/water/CLAUDE.md` | the ocean, water bodies, `OceanService` |
| `VFEngine/services/impl/vfx/CLAUDE.md` | VFX instances and overrides, the VFX tick, the edit preview |
| `VFEngine/services/impl/ai/CLAUDE.md` | behavior trees, navmesh, routes, EQS, volumetric navigation, large debug-draw overlays |
| `VFEngine/services/impl/world/CLAUDE.md` | World Mode: sectors, streaming, Save World, Play and Stop with a world, HLOD |
| `VFEngine/services/impl/destruction/CLAUDE.md` | destructibles, fragments, debris |
| `VFEngine/services/impl/scripting/CLAUDE.md` | script hooks and their errors, `App::quit` |
| `VFEngine/runtime/CLAUDE.md` | the Runtime's frame and shutdown order |
| `VFEngine/utilities/ui/CLAUDE.md` | UI rects, layout, widgets, list views |
| `VFEngine/import/CLAUDE.md` | importers, reimport and asset reload, fracture geometry, `.vfmeta` and other sidecars |
| `VFEngine/mcp/CLAUDE.md` | the MCP server and every tool; also terrain authoring, environment, fog, GI, weather, render settings, stats, profiler, memory, logs |
| `plugins/CLAUDE.md` | plugin DLLs, `PluginManager`, plugin roots and export |

Rules that reach beyond one folder:

- `EventDispatcher`, the `ResourceManager` caches and `engineTime::Timer` exist once per BINARY. Code in a SharedLib never sees the EXE's: forward from the EXE side instead. The log is the exception: a line from any DLL or plugin reaches the EXE's Console, `logs_read` and log file through the exported `vfLogHost` (VK-1959, `print/LogHost.hpp`, `test_log_host`). A new executable includes that header in its main file and calls `util::installLogHost()` first.
- Every `FrameTaskGraph::addTask` states its `RegistryAccess`, and a frame task must never throw (it would end the process).
- Never keep a component reference across `publish()` or `execute()`.
- The string that `AssetRef::resolve()` returns is never freed or changed. After a move, a later call gives the new path, but only from the AssetLifecycle stage on (VK-1970). A path may name another asset then. A cache that is keyed by a path drops an entry on `AssetReloadedNotification` (mesh, clip, texture, HDR), `AssetSavedNotification` (what the editor writes) and `AssetReleaseReadyNotification`: they also come for a path that a moved asset took over, and the last one for its old path. New code keys by GUID.
- A prefab or UI layer that is open in an editor window lives in the scene's registry, outside the scene's tree, and only its root has the tag. A loop over a component view that acts on the world asks `scene::isActiveInScene` (the parents' active flags and the tag). A pass that runs once when Play starts, and a lookup, ask `scene::isInEditorSandbox`: nothing repeats that pass when an entity is switched on. What starts something for each entity in Play uses `PlayArrivals` instead (`VFEngine/services/impl/world/CLAUDE.md`) (VK-1967, VK-1968, `test_editor_sandbox_play`, `test_prefab_components`). Its root has no parent, like the scene's root, so no cycle check protects them: move entities only through `SceneGraphSystem::moveEntity`, which refuses both.
- The game's camera comes from `scene::findGameCamera` only.
- Two frames are in flight: never rewrite a mapped buffer or a descriptor set that the GPU or the render thread may still read.
- A `std::string` path is UTF-8. Write assets, `.vfmeta` and other authored files with `resource::AtomicFileWriter` or `resource::writeFileAtomically` (JSON text: `writeTextFileAtomically`, which keeps the CRLF line ends), never with a `std::ofstream` on the target (a plugin: `ctx->writeFileAtomically`). Pinned by `test_authored_file_writers`. Files that belong together (a scene and its `.vfSettings`) are first all prepared with `prepareCommit()` and replaced only when every one accepted (VK-1991, `test_scene_settings`).
- Never link the Vulkan loader library: every Vulkan entry point starts from `core::vulkanInstanceProcAddr()`.
- An SDK-exported struct that crosses the plugin boundary by value cannot gain a field without a plugin API bump.

## Build Commands

```bash
# Generate Visual Studio 2022 solution
premake5 vs2022

# Build from command line (after generating solution)
msbuild VFEngine/VertexForge.sln /p:Configuration=Development /p:Platform=x64
msbuild VFEngine/VertexForge.sln /p:Configuration=Debug /p:Platform=x64
msbuild VFEngine/VertexForge.sln /p:Configuration=Release /p:Platform=x64

# Build a single project (faster iteration)
msbuild VFEngine/VertexForge.sln /t:Editor /p:Configuration=Development /p:Platform=x64
msbuild VFEngine/VertexForge.sln /t:Tests  /p:Configuration=Debug /p:Platform=x64
```

**Configurations** (`vfStandardConfigs` in `premake5.lua`):
- **Debug** — `DEBUG`, symbols, no optimization. Adds `JPH_ENABLE_ASSERTS` (Jolt) and `VF_ENABLE_VALIDATION` (Vulkan validation layers).
- **Development** — the day-to-day play-test build. Optimized (`/O2`, `NDEBUG`) **with** debug symbols, plus `VF_DEVELOPMENT` for editor-only niceties. Vulkan validation stays ON (user preference; see the `Development` filter on Graphics) but Jolt asserts are OFF.
- **Release** — `NDEBUG`, optimized, no validation, no asserts.

Note the Editor stays a `ConsoleApp` in all three configs (console logs always visible — user preference). Shipped games are built by GameExport from Runtime, not by switching the Editor config.

**Prerequisites**: Vulkan SDK installed with `VULKAN_SDK` environment variable set.

**Toolchain**: C++20, MSVC toolset `v145` (VS2026), latest Windows SDK. Global flags `/utf-8 /MP /bigobj` (`/bigobj` because some TUs — e.g. `HierarchyService.cpp`, Tests — exceed the default COFF section limit instantiating templates over the full component inventory). Engine-wide defines: `VULKAN_HPP_DISPATCH_LOADER_DYNAMIC=1`, `GLM_FORCE_DEPTH_ZERO_TO_ONE` (Vulkan [0,1] depth range).

**Output**: Executables in `bin/Editor/<Config>/x64/`, `bin/Runtime/<Config>/x64/`, `bin/Tests/<Config>/x64/`. Each SharedLib subsystem also lands in `bin/<Subsystem>/<Config>/x64/` and is copied into Editor/Runtime/Tests output dirs via `postbuildcommands`.

**Engine version** (VK-1680, `tools/engine_version.lua`; `engine.json` and packaging: `tools/CLAUDE.md`):
- The repo-root `VERSION` file (`MAJOR.MINOR.PATCH`) is the ONLY engine version source. Every premake run writes `VFEngine/utilities/config/EngineVersion.generated.hpp` from it (gitignored; its `sdk/include` copy is tracked), and `Config.hpp`'s `Version` reads it (`Version::text` "1.0.0", `Version::displayName` "VertexForge 1.0.0"). After editing VERSION, re-run `premake5 vs2022` and rebuild. `test_engine_version` fails on a stale generation.
- Don't bump VERSION casually: every editor open stamps the `.vfproj` `engineVersion` (and `assetFormatVersion`, VK-1690), and the launcher then treats older engines as unable to open it.

## Tests

The `Tests` project (`VFEngine/tests/`) is a doctest-based CPU-only unit test runner — no rendering dependencies. Each `test_*.cpp` registers its own `TEST_CASE`s.

```bash
# Run the full suite
bin/Tests/Debug/x64/Tests.exe

# List / filter (doctest CLI)
bin/Tests/Debug/x64/Tests.exe --list-test-cases
bin/Tests/Debug/x64/Tests.exe --test-case="*terrain*"
bin/Tests/Debug/x64/Tests.exe --source-file="*test_terrain*"
bin/Tests/Debug/x64/Tests.exe --subcase="boundary stitching"
```

Add new tests by dropping a `test_<feature>.cpp` into `VFEngine/tests/` — premake globs it automatically. `main.cpp` is the doctest entry point; do not add a second.

## Architecture

### Module Dependency Graph

```
Editor   ──> Services, Import, Core, Plugin, Mcp, ProceduralGen, ImageProcessing, GameExport, ECSRegistry (ONLY)
Import   ──> Utilities (SharedLib/DLL, requires CMake-built libs: assimp, freetype, libogg, libvorbis)
Runtime  ──> Services, Core (ONLY)
Services ──> Utilities, Terrain, Serialization, World, Window
Core     ──> Graphics, Audio, Physics, Animation, mType, jolt, recast
Graphics ──> Window, VFX, imgui
Plugin   ──> Services, Utilities (engine-side plugin SDK + loader)
Mcp      ──> Services, Import, Utilities (MCP server for AI agents; NO Core/Graphics/ImGui)
```

**Premake groups**: `Engine` (Editor, Runtime, Core, Graphics, Window, Import, Services, Plugin, Mcp, Utilities), `Subsystems` (extracted modules — see table below), `libs` (vendored third-party), `Plugins` (sample/external plugin DLLs under `plugins/`).

Module kinds: Editor/Runtime/Tests are `ConsoleApp`. Most modules are `StaticLib`. `SharedLib/DLL`: Import, Audio, Animation, Terrain, World, Serialization, ProceduralGen, ImageProcessing, GameExport, ECSRegistry, jolt, meshoptimizer, and external plugins.

### Subsystem Extraction

Large modules are split into separately compiled subsystem projects using `removefiles` in the parent and dedicated projects for each subsystem. This reduces compile times and clarifies boundaries.

| Subsystem | Extracted From | Compiles | Kind |
|-----------|---------------|----------|------|
| Audio | Core | `core/audio/**` | SharedLib (`VF_AUDIO_BUILD_DLL`) |
| Physics | Core | `core/physics/**` | StaticLib |
| Animation | Graphics + Utilities | `graphics/animation/**` (except `AnimationComputePipeline`, kept in Graphics) + `utilities/animator/**` | SharedLib (`VF_ANIMATION_BUILD_DLL`) |
| VFX | Graphics + Utilities | `graphics/render/vfx/**` + `utilities/vfx/**` | StaticLib |
| Terrain | Utilities | `utilities/terrain/**` | SharedLib (`VF_TERRAIN_BUILD_DLL`) |
| Serialization | Utilities | `utilities/serialization/**` + `utilities/world/{WorldDefinition,WorldSector,HLOD}Serialization.*` | SharedLib (`VF_SERIALIZATION_BUILD_DLL`) |
| World | Utilities | `utilities/world/**` (excluding serialization files) | SharedLib (`VF_WORLD_BUILD_DLL`) |
| Memory | Utilities | `utilities/memory/**` | StaticLib |
| Weather | Utilities | `utilities/weather/**` | StaticLib |
| Destruction | Utilities | `utilities/destruction/**` (uses v-hacd) | StaticLib |
| DataTypes | Services | `services/data/**` (header-only, `kind "None"`) | None |
| ProceduralGen | Utilities | `utilities/procedural/**` | SharedLib (`VF_PROCEDURAL_BUILD_DLL`) |
| ImageProcessing | Utilities | `utilities/imageprocessing/**` | SharedLib |
| GameExport | Utilities | `utilities/export/**` + `utilities/archive/VFPakWriter.*` (shader pre-compilation, `.vfpak`) | SharedLib (`VF_GAMEEXPORT_BUILD_DLL`) |
| ECSRegistry | Utilities | `utilities/scene/EntityRegistry.*` (the EnTT registry singleton) | SharedLib (`VF_ECSREGISTRY_BUILD_DLL`) |

**ECSRegistry rule**: any DLL that touches `EntityRegistry` (Audio, Serialization, World, Terrain, Animation, Tests, etc.) must link `ECSRegistry` so the singleton resolves to one instance across the process. Adding a new SharedLib that uses entities? Add `links { "ECSRegistry" }` and a postbuild copy.

**Key constraints**:
- Editor accesses rendering/scene/input through Services layer APIs (never directly include Core or Graphics)
- Editor calls Import directly for asset import operations (no service wrapper needed)
- Runtime accesses engine functionality only through Services layer APIs

### Key Patterns

- **Provider Interfaces** (in `services/providers/`): Abstract interfaces that define engine capabilities. Core implements these via adapters.
- **Adapters** (in `core/adapters/`): Implement provider interfaces by wrapping Core/Graphics controllers. Enable dependency inversion.
- **Bootstrap** (in `core/bootstrap/`): Initialize Core/Graphics and create adapters. `EditorBootstrap` and `RuntimeBootstrap` encapsulate startup.
- **Controllers** (in `*/controllers/`): Internal facade interfaces within Core/Graphics. Not exposed to Editor/Runtime.
- **Handlers**: Internal orchestrators that coordinate subsystems within a module.
- **ECS**: EnTT-based. Entities wrap `entt::entity` handles; components defined in `utilities/components/Components.hpp`.
- **Async Resources**: `ResourceManager` loads assets via `std::async`, returns futures. A finished load starts the next waiting one on its own thread (VK-1817, `ResourceLoadScheduler::onLoadFinished`, pinned by `test_load_finished_dispatch`), so a caller may block on a queued load. It then waits for the loads before it: pass `LoadImportance::Critical` when the caller blocks. Never wait for a load while holding the scheduler's mutex, and reach the scheduler from a job only through its `FinishLink`, which outlives it at exit. Only one finished load at a time waits there to dispatch (`dispatchWaiting`), for all that end before it polls: if every one waited, a main thread that keeps the scheduler busy would block all JobSystem workers. A load in flight is one `PendingLoad` with a promise per caller (`utilities/resource/PendingLoads.hpp`, VK-1939, VK-1942, `test_pending_loads`, `test_resource_load_sharing`): a joiner can poll its future, a Critical joiner pulls the load forward, and a load the scheduler drops answers null and can be started again. A caller that cancels gives up only its own wait. Never call the scheduler or set a promise with `cacheMutex` held. `EditorHandler::cleanUp` stops the scheduler before `Import::shutdown()` stops the JobSystem, or the whole queue would run first (`test_runtime_shutdown_order`).
- **Event System**: `EventDispatcher` singleton for decoupled communication via CQRS pattern (see Services Layer below).

### Entry Points

| Target | Entry | Description |
|--------|-------|-------------|
| Editor | `VFEngine/editor/run/Main.cpp` | ImGui-based editor |
| Runtime | `VFEngine/runtime/run/Main.cpp` | Standalone game runtime |

## Project Structure

```
VFEngine/
├── core/                    # Engine core - lifecycle, bootstrapping, adapters
│   ├── adapters/            # Provider implementations (OffScreenAdapter, PreviewAdapter, etc.)
│   ├── bootstrap/           # EditorBootstrap, RuntimeBootstrap - initialization orchestration
│   ├── controllers/         # Internal facades (CoreInterface, OffScreen, EditorTextureController)
│   ├── core/                # MainLoop
│   └── handlers/            # GraphicsHandler, WindowHandler
├── graphics/                # Vulkan rendering
│   └── controllers/         # MaterialPreviewController, MeshPreviewController, etc.
├── window/                  # GLFW window, input handling
├── utilities/               # ECS components, scene graph, resource loading, serialization
│   ├── procedural/          # ProceduralGen DLL - heightmap noise generation
│   └── imageprocessing/     # ImageProcessing DLL - background removal
├── import/                  # Asset import pipeline (mesh, texture, audio, animation)
├── services/                # Service layer - abstraction for Editor/Runtime
│   ├── providers/           # Provider interfaces (IOffScreenProvider, IPreviewProvider, etc.)
│   ├── interfaces/          # Service interfaces (IRenderService, IPreviewService, etc.)
│   ├── impl/                # Service implementations
│   ├── events/              # CQRS events (Commands, Queries, Notifications)
│   └── data/                # DTOs, EntityHandle
├── editor/                  # Editor application
│   ├── handlers/            # EditorHandler, WindowImguiHandler
│   ├── windows/             # ImGui panels (MaterialEditorWindow, MeshPreviewWindow, etc.)
│   │   ├── procedural/      # Heightmap generator tool window
│   │   └── imageprocessing/ # Background removal tool window
│   └── run/                 # Main.cpp entry point
├── runtime/                 # Standalone game runtime
│   ├── handlers/            # RuntimeHandler
│   └── run/                 # Main.cpp entry point
├── plugin/                  # Engine-side plugin SDK + loader (links into Editor)
│   ├── api/                 # IPlugin, PluginContext, PluginDescriptor, PluginExport, PluginVersion
│   └── core/                # PluginManager, DynamicLibrary, PluginContextImpl, PluginEventBus
├── mcp/                     # MCP server StaticLib (links into Editor + Tests) — see `VFEngine/mcp/CLAUDE.md`
│   ├── protocol/            # JsonRpc, McpServer (lifecycle + tools/*), ToolRegistry, ArgReader
│   ├── transport/           # HttpMessage parser, loopback HttpServer (winsock), SecurityPolicy
│   ├── dispatch/            # MainThreadQueue (connection thread -> editor main thread)
│   └── tools/               # Tool groups (EditorTools, SceneTools, ...) + CoreTools registration
└── tests/                   # doctest-based unit tests (Tests.exe)
    ├── main.cpp             # doctest entry point — do not duplicate
    └── test_*.cpp           # one TU per feature area; auto-globbed by premake
```

External plugins live outside `VFEngine/` under `plugins/<PluginName>/` (e.g. `plugins/PluginAPITest/`, `plugins/HexTerrain/`). Each plugin folder is self-contained:
- carries its own `premake5.lua` (one line: `vfPluginProject("<Name>")` — shared setup in `plugins/plugin_sdk.lua`) — auto-discovered by the root `premake5.lua` under `group "Plugins"`, no root edits needed
- compiles against the exported SDK headers in `sdk/` (NOT engine source) — `premake5 vs2022` auto-refreshes `sdk/` on every run, so **after editing engine headers re-run premake before building plugins**
- ships a `<PluginName>.vfplugin` descriptor (JSON) alongside the DLL
- copies its DLL back into `plugins/<PluginName>/` via postbuild, where `PluginManager` discovers it at runtime
- out-of-tree development: `premake5 export-sdk` packages `sdk/` (headers + imgui.lib + project template); see `sdk/README.md`

### Services Layer

The `services/` module provides decoupled communication via CQRS pattern:

```cpp
// Commands - execute actions, may return results
events::EventDispatcher::instance().execute(SomeCommand{args});

// Queries - read-only data retrieval
auto result = events::EventDispatcher::instance().query(SomeQuery{});

// Notifications - fire-and-forget broadcasts (pub/sub). A subscriber that throws does not stop the others;
// publish() logs its failures 1, 2, 4, 8...
events::EventDispatcher::instance().publish(SomeNotification{data});

// Subscribe to notifications
auto token = dispatcher.subscribe<SomeNotification>([](const auto& n) { ... });
dispatcher.unsubscribe(token);
```

Event types are defined in `services/events/` (e.g., `ResourceEvents.hpp`, `SceneEvents.hpp`, `PreviewEvents.hpp`).

### Provider/Adapter Pattern

Services define **provider interfaces** that abstract engine capabilities:

```cpp
// In services/providers/IPreviewProvider.hpp
class IPreviewProvider {
    virtual void initMaterialPreview(void* instanceId) = 0;
    virtual void* renderMaterialPreview(void* instanceId) = 0;
    // ...
};
```

Core implements these via **adapters** that wrap internal controllers:

```cpp
// In core/adapters/PreviewAdapter.hpp
class PreviewAdapter : public services::IPreviewProvider {
    std::unordered_map<void*, std::unique_ptr<MaterialPreviewController>> materialControllers;
    // Implements interface by delegating to controllers
};
```

**Multi-instance support**: Preview services use `void* instanceId` (typically `this` pointer of window) to manage independent controller instances per editor window.

### Bootstrap Pattern

Editor and Runtime use bootstrap classes to initialize the engine:

```cpp
// Editor initialization flow
EditorHandler::init() {
    bootstrap = std::make_unique<EditorBootstrap>();
    bootstrap->init();  // Creates Core, Graphics, Adapters

    // Get providers from bootstrap, pass to services
    auto previewService = std::make_shared<PreviewServiceImpl>(bootstrap->getPreviewProvider());
    previewService->registerEventHandlers();
}
```

This encapsulates all Core/Graphics dependencies within bootstrap, keeping Editor/Runtime clean.

### Rotations and world transforms (VK-1890, VK-1893)

`utilities/math/TransformUtils.hpp`, pinned by `test_euler_rotation_order` and `test_drawn_direction`.

- An entity is drawn with `Rx * Ry * Rz` (`TransformComponent::getMatrix`). `math::quatFromEulerDegrees` and `math::eulerDegreesFromQuat(rotation, previousDegrees)` are the ONLY way between its angles and a quaternion. A source guard refuses `glm::quat(vec3)`, `glm::eulerAngles` and ImGuizmo's matrix functions. `decomposeMatrix` works at any scale (`glm::decompose` alone fails below 0.005).
- Where an entity stands or points comes from its WORLD matrix: `scene::composeWorldMatrix`, `math::forwardFromWorldMatrix`, `math::eulerDegreesOnSurface`. `forwardFromEulerDegrees` is only for a camera's own angles, which turn by yaw first (VK-1350). The audio listener's up is the camera's own up axis.
- Sockets have one formula, `animator/SocketMath.hpp`: the offset is in the bone's own axes, without the bone's scale. An attached entity's rotation and scale are offsets from the socket. `SocketAttachmentUpdater::placeOnSocket` writes only its local position, and its children follow; `releaseInPlace` before a detach turns the whole local transform into the drawn pose. `setWorldTransform` on an attached entity stores the offset from the socket. Pinned by `test_socket_bone_rotation`.

## Naming Conventions

- **Classes/Files**: PascalCase, matching names (`CoreInterface.hpp` contains `class CoreInterface`)
- **Variables**: camelCase
- **Namespaces**: lowercase (`core::`, `controllers::`, `components::`, `scene::`, `resource::`, `services::`)
- **Suffixes**:
  - `*Controller` - Internal facade within module
  - `*Handler` - Orchestrator coordinating subsystems
  - `*Adapter` - Implements provider interface, wraps controllers
  - `*Provider` - Interface prefix (`I*Provider`)
  - `*Service` - Interface prefix (`I*Service`)
  - `*ServiceImpl` - Service implementation
  - `*Bootstrap` - Initialization orchestrator
  - `*Manager`, `*System`, `*Component`, `*Generator` - Other common patterns

## Custom Asset Formats

`.vfImage`, `.vfHdr`, `.vfMesh`, `.vfAudio`, `.vfAnim`, `.vfImposter`, `.vfWorld` - Binary formats for engine-processed assets.

The shared header of `.vfImage`/`.vfHdr`/`.vfMesh`/`.vfAnim`/`.vfAudio` carries `AssetFormatVersion` (`Config.hpp`, 1.0.0, exact match via `AssetFormatVersion::matches`), never the engine `Version` (VK-1680). Writers, plugin importers included, stamp `AssetFormatVersion::*`. Bump it ONLY when that binary layout changes: a bump invalidates every asset on disk. `test_asset_format_version` loads hand-built 1.0.0 files and scans `VFEngine/` + `plugins/` so that only the tests read `Version::major/minor/patch`. Each mip of a `.vfImage` or `.vfHdr` must have the size that the header gives (halved per level) and all the bytes that its format needs, or the readers refuse the file (`resource::TextureMipLayout`, VK-1973, `test_texture_reload`). Fonts, terrain, sectors etc. own their own format versions.

## Adding New Features

### New ECS Component
1. Add struct to `utilities/components/Components.hpp`
2. Add it to `components::AllEngineComponents` there, so its pool exists at startup (`test_component_pool_warmup` fails otherwise)
3. Serialize authored data twice: `SceneSerializeDispatch*.cpp` (scene, exported scene, sector, Play and Stop) and `PrefabSerialization.cpp` (prefab, paste, undo of a delete). `test_prefab_components` fails when a key is in only one of them; its list `sceneOnly` holds the exceptions
4. A component that refers to another entity stores handle, uuid and name, and is handled in `scene/EntityReference.hpp` (VK-1963, `test_entity_references`). In a World Mode scene a uuid that nobody has is waited for, never replaced by an entity with the same name (`mayGuessByName`). A copy (duplicate, paste, prefab, additive scene) then points references inside the group at the copies; copies that belong together go through ONE `DuplicateEntitiesCommand` / `InstantiateEntitiesFromJsonCommand`. New entities have new uuids, with two exceptions, both only where no living entity has the uuid: the undo of a delete gives the old ones back (`InstantiateEntityFromJsonCommand::restoresDeleted`, `test_undo_entity_references`), and an additive scene without a world open has those of its file, by which a save slot finds its scripts. A prefab file has names only, so its ids go into `dropEntityIds`. Look a name up with `scene::findNearestNamed`, never with the first match of a view. Of equal names the topmost in the hierarchy wins, for scripts too (`scene::sortByHierarchy`, `test_find_by_name_order`), never the lowest index, which changes with every load; in World Mode the sectors append their entities as they load, so equal names in different sectors have no fixed order. Store what a client picked with `scene::setReference`
5. Use via `Entity::addComponent<T>()` / `Entity::getComponent<T>()`

### New Asset Type
1. Create loader in `import/types/`
2. Add pipeline stage in `import/pipeline/stages/`
3. Define resource type in `utilities/resource/Types.hpp`

### New Editor Window
1. Create class in `editor/windows/`
2. Register in `WindowImguiHandler`
3. Use `EventDispatcher` to access engine functionality (never include Core/Graphics directly)

### New Editor Tool (DLL-backed, e.g., ProceduralGen, ImageProcessing)
1. Create DLL subsystem under `utilities/<toolname>/` with export header (`VF_<NAME>_BUILD_DLL` / `VF_<NAME>_API`)
2. Add SharedLib project to `premake5.lua` in "Subsystems" group, add `removefiles` to Utilities, link from Editor
3. Postbuild: copy DLL to `bin/Editor/{Debug,Release}/x64/`
4. Create editor window in `editor/windows/<toolname>/` — member of `MainImguiWindow`, toggled via `show()` from `MainMenuBar`
5. Add to `handleToolsMenu()` in `MainMenuBar.cpp`
6. Wire into `MainImguiWindow.hpp/cpp`: include, member, setter, `draw()` call
7. For async work: use `std::async` + `std::future`, poll in `draw()`. Wait for futures in destructor to avoid dangling pointers
8. For GPU preview: use `LoadEditorTextureFromDataCommand` / `ReleaseEditorTextureCommand`. Update preview BEFORE `ImGui::Image()` (not after) to avoid invalid descriptor sets
9. Export via `nfd::FileDialog::saveFileDialog()` + `.vfmeta` sidecar via `AssetMetadataSerializer`

### New Service
1. Create interface in `services/interfaces/I<Name>Service.hpp`
2. Create provider interface in `services/providers/I<Name>Provider.hpp`
3. Create implementation in `services/impl/<Name>ServiceImpl.hpp/cpp`
4. Create events in `services/events/<Name>Events.hpp`
5. Create adapter in `core/adapters/<Name>Adapter.hpp/cpp`
6. Wire up in bootstrap classes (`EditorBootstrap`, `RuntimeBootstrap`)

### New External Plugin
See `plugins/CLAUDE.md`.

### New Unit Test
1. Drop `test_<feature>.cpp` into `VFEngine/tests/` — no premake edit needed (glob)
2. Use `TEST_CASE("...")` / `SUBCASE("...")`; CPU-only (no Vulkan device, no GLFW window)
3. Re-run with `Tests.exe --test-case="<feature>*"` while iterating

### Exposing Graphics Functionality to Editor
1. Add method to appropriate provider interface (e.g., `IPreviewProvider`)
2. Implement in corresponding adapter (e.g., `PreviewAdapter`)
3. Add service method in interface and implementation
4. Create Command/Query event type
5. Register handler in `registerEventHandlers()`
6. Use via `EventDispatcher` in Editor code

## Third-Party Libraries

| Library | Purpose |
|---------|---------|
| Vulkan + shaderc | Graphics rendering, runtime shader compilation |
| GLFW | Window/input |
| ImGui + ImGuizmo + imgui-node-editor | Editor UI |
| IconFontCppHeaders | Icon font rendering for UI |
| EnTT | Entity Component System |
| Assimp | 3D model importing (requires CMake build) |
| OpenAL + libogg + libvorbis | Audio playback and Ogg Vorbis codec (requires CMake build) |
| JoltPhysics | Physics simulation (SharedLib) |
| v-hacd | Convex mesh decomposition for physics colliders |
| recastnavigation | Navigation mesh generation and AI pathfinding |
| mType + asmjit | Scripting language interpreter with JIT compilation |
| enkiTS | Parallel task scheduling |
| meshoptimizer | Mesh/meshlet optimization and LOD generation (SharedLib) |
| ispc_texcomp + bcdec | BC7/BC6H texture compression / decompression |
| freetype | Font rasterization (requires CMake build) |
| msdfgen | Core-only MTSDF glyph generation for imported font atlases |
| NVIDIA Streamline 2.14.16 | DLSS / DLSS-G frame generation / Reflex (`VF_STREAMLINE_ENABLED`, Graphics module; every configuration copies the development DLLs) |
| LZ4 | Compression for `.vfpak` game archives |
| nlohmann/json | JSON serialization for scenes/assets/config |
| spdlog | Logging |
| GLM | Mathematics |
| stb, tinyexr, dr_libs | Image/audio file loading |

## graphify

This project has a knowledge graph at graphify-out/ with god nodes, community structure, and cross-file relationships.

Rules:
- For codebase questions, first run `graphify query "<question>"` when graphify-out/graph.json exists. Use `graphify path "<A>" "<B>"` for relationships and `graphify explain "<concept>"` for focused concepts. These return a scoped subgraph, usually much smaller than GRAPH_REPORT.md or raw grep output.
- If graphify-out/wiki/index.md exists, use it for broad navigation instead of raw source browsing.
- Read graphify-out/GRAPH_REPORT.md only for broad architecture review or when query/path/explain do not surface enough context.
- After modifying code, run `graphify update .` to keep the graph current (AST-only, no API cost).
