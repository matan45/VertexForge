# Runtime (CLAUDE.md)

Rules for the standalone game runtime's frame and shutdown. Split out of the repo-root `CLAUDE.md`, which still applies. Paths are written as there: module folders (`utilities/`, `services/`, `graphics/`, ...) lie under `VFEngine/`, other paths are relative to the repo root, and a few are shortened to their own module.

The state folders of a shipped game are in `VFEngine/utilities/launch/CLAUDE.md`, the frame-graph stages and tasks in `VFEngine/services/impl/threading/CLAUDE.md`.

**Runtime frame** (VK-1673, pinned by `test_runtime_present_index`): the Runtime renders the scene in `preRenderCallback`, after the acquire, into the image that frame presents; before, it rendered on the main thread into the previous frame's index.
- Render DATA is still prepared on the main thread and must be finished before the Render handoff. `getViewportTexture()` never renders.
- A prepared frame is rendered at most once (`PreparedFrameGate`). Custom draws a plugin queued for a frame that was never rendered are dropped at the top of the next one.
- The offscreen image ends the frame in `eShaderReadOnlyOptimal`. A minimized Runtime sleeps 10 ms per frame.

**Runtime shutdown** (VK-1839, pinned by `test_runtime_shutdown_order`):
- `RuntimeHandler::cleanUp` first calls `RuntimeBootstrap::stopRenderThread()`, as `EditorHandler::cleanUp` does after the MCP shutdown: the last frame callback's Render handoff may still have the render thread walking EnTT.
- Plugin unload, the Play->Edit publish and the service resets then run with the render thread joined and the GPU idle. `RenderController::cleanUp` stops it again, which only waits for the GPU.
- Without a render thread (before `init()`, after the stop) `RenderController::render/beginFrame/reSize` return at once (VK-1854): the hosts' resize and display-settings subscriptions outlive the stop until `cleanupEventSubscriptions()`. `reSize` skips the whole recreate, not only the wait.
- The destruction service is still dropped before the Play->Edit publish (VK-1828), which only skips its pointless shutdown reset.
