# VertexForge Plugin SDK

Develop engine plugins outside the source tree — only this SDK folder and the
engine binaries (Editor.exe) are needed. Plugins never link the engine: all
access goes through the `plugin::PluginContext*` vtable handed over at load
time (same idea as Godot's GDExtension function table).

## Quick start
1. Copy `template/` somewhere, rename `MyPlugin` everywhere (premake5.lua,
   .vfplugin, your .cpp class).
2. Set env vars: `VERTEXFORGE_SDK` (this folder), `VERTEXFORGE_PATH` (engine
   root containing `plugins/`), `VULKAN_SDK`.
3. `premake5 vs2022`, then build. The postbuild step deploys the DLL +
   `.vfplugin` into the engine's `plugins/<Name>/` — start the editor and the
   PluginManager picks it up.

An INSTALLED engine (`%LOCALAPPDATA%\VertexForge Engine`) is different: its
installer deletes that whole folder on every upgrade and uninstall, so never
deploy into its `plugins/`. Use the editor's Plugin Manager > New Plugin...
instead: it scaffolds a ready-to-build project (premake5.lua pointing at this
SDK, the .cpp and the .vfplugin) into `Documents\VertexForge\Plugins\<Name>`,
where the build puts the DLL beside the .vfplugin and the installed editor
loads it from (VK-1732). Build the configuration the dialog names (Release).

## ABI requirements (must match the engine build)
- MSVC toolset v145 (VS2026), x64, C++20, /MD runtime, `/utf-8`
- `apiVersion` in the `.vfplugin` must equal the engine's
  `VF_PLUGIN_API_VERSION` (`include/VFEngine/plugin/api/PluginVersion.hpp`)
- Asset importers that write engine binary assets (`.vfImage`, `.vfMesh`, ...)
  must stamp `AssetFormatVersion` (`include/VFEngine/utilities/config/Config.hpp`),
  never `Version`: `Version` is the engine (product) version, and files stamped
  with it are rejected after the next engine version bump.
- Never write a file with `std::ofstream`, which empties the old one first. Use
  `ctx->writeFileAtomically(path, bytes, error)`, and inside an `AssetImporter`
  `context.writeOutput(path, bytes)`. `resource::AtomicFileWriter` does not link
  in a plugin.
- Plugins must NOT call Vulkan directly (no dispatcher in plugin DLLs) — use
  the custom render pipeline API (`createCustomPipeline`/`uploadCustomMesh`/
  `drawCustomMesh`) instead.
- For editor ImGui windows: `links { "imgui" }` (in `lib/`), call
  `ImGui::SetCurrentContext(ctx->getImGuiContext())` in `onInitialize`, then
  `ctx->registerEditorWindow(window, "Title")`.
- For mType script natives (scripting capability): register an `MTypeNativeFn`
  via `ctx->registerScriptFunction(name, fn, userData)` and manipulate values
  through the `MTypePluginHost` vtable from `ctx->getScriptHost()` — the
  standard mType plugin C ABI (`deps/mType/plugin/PluginHostApi.h`): makeInt/
  getFloat/getString, arrayLen/arrayGet/arraySet/makeArray, objGet/objSet/
  makeObject, raiseError, reentrant callFunction/callMethod. MTypeValue*
  lifetimes are per-call (copy scalars out to retain). Functions
  auto-unregister on plugin unload.

Regenerate this SDK after engine API changes: `premake5 export-sdk` in the
engine repo (re-run a Debug/Release build first so `lib/` is current).
