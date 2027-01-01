#pragma once
#include "../../data/EntityHandle.hpp"
#include "types/PhysicsTypes.hpp"
#include "types/AudioTypes.hpp"
#include "types/RenderSettings.hpp"
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace scene
{
    class SceneGraphSystem;
    class Entity;
}

namespace events
{
    class EventDispatcher;
}

namespace events::scene
{
    struct StartupSceneResult;
}

namespace serialization
{
    struct IncrementalLoadState;
}

namespace services
{
    class EntityStateService;
    class StreamingZoneManager;

    // Wrapper that keeps nlohmann::json out of this header (defined in the .cpp,
    // mirroring how IncrementalLoadState is forward-declared above). Holds the
    // Play-time scene snapshot used by the Play/Stop in-memory restore (Phase 3).
    struct PieSnapshotState;

    class ScenePersistenceService
    {
    private:
        std::shared_ptr<scene::SceneGraphSystem> sceneGraph;
        EntityStateService* entityStateService;
        std::optional<std::string> pendingLoadPath;

        // The additive scenes are the entities with an AdditiveSceneComponent: there is no second list of them that could
        // outlive a clear, Stop, or a script that destroys the entity.
        EntityHandle activeAdditiveScene = EntityHandle::invalid(); // or the main scene is the active one

        // Additive loads that were accepted: update() does one per frame
        struct PendingAdditiveLoad
        {
            std::string scenePath;
            std::string sceneName;
        };
        std::deque<PendingAdditiveLoad> pendingAdditiveLoads;

        // Streaming zone manager
        std::unique_ptr<StreamingZoneManager> streamingZoneManager;

        // Frame-budgeted scene load (VK-1268). budget <= 0 keeps the original
        // single-frame (blocking) load; > 0 spreads entity spawning across frames
        // so a loading screen can animate. Runtime opts in; the editor stays 0.
        int incrementalLoadBudget = 0;
        bool incrementalActive = false;
        std::string incrementalFilePath;
        std::unique_ptr<serialization::IncrementalLoadState> incrementalState;

        // Play/Stop in-memory snapshot (Phase 3). captureSnapshot() stores the
        // pristine pre-play scene here; restoreSnapshot() arms pendingSnapshotRestore
        // so the heavy restore runs in update() (off the frame where the render
        // thread may be reading the registry), mirroring pendingLoadPath.
        std::unique_ptr<PieSnapshotState> pieSnapshot;
        bool pendingSnapshotRestore = false;

    public:
        explicit ScenePersistenceService(std::shared_ptr<scene::SceneGraphSystem> sceneGraph,
                                         EntityStateService* entityStateService);
        ~ScenePersistenceService();

        void registerEventHandlers(events::EventDispatcher& dispatcher);

        void update();

        // Entities spawned per frame during a deferred scene load. 0 (default)
        // = original synchronous one-frame load; > 0 = incremental load.
        void setIncrementalLoadBudget(int entitiesPerFrame);

        void cancelPendingLoads();

        // Play/Stop in-memory snapshot (Phase 3).
        bool captureSnapshot();   // capture current scene; false if nothing captured
        bool restoreSnapshot();   // arm a deferred restore; false if no snapshot held
        void discardSnapshot();   // drop the snapshot

        bool newScene();
        bool saveScene(const std::string& filePath, bool withWorld = true);
        bool loadScene(const std::string& filePath);

        // VK-1687: QueueStartupSceneCommand (declared with its result in ScenePersistenceEvents.hpp).
        events::scene::StartupSceneResult queueStartupScene();
        bool savePrefab(EntityHandle entity, const std::string& filePath);
        std::optional<EntityHandle> loadPrefab(const std::string& filePath,
                                               std::optional<EntityHandle> parent = std::nullopt);

        // Returns the source .vfPrefab path an entity was instantiated from (or saved
        // as), or "" if it has no PrefabInstanceComponent.
        std::string getPrefabSourcePath(EntityHandle entity) const;

        // Editor copy/paste of entity subtrees (prefab-format JSON, in-memory)
        std::string copyEntityToJson(EntityHandle entity) const;
        std::optional<EntityHandle> instantiateEntityFromJson(const std::string& jsonText,
                                                              std::optional<EntityHandle> parent,
                                                              bool restoresDeleted = false);
        std::vector<EntityHandle> instantiateEntitiesFromJson(const std::vector<std::string>& jsonTexts,
                                                              std::optional<EntityHandle> parent,
                                                              bool restoresDeleted = false);

        // Additive scene management
        bool loadSceneAdditive(const std::string& scenePath, const std::string& sceneName);
        bool unloadAdditiveScene(const std::string& sceneName);
        std::string getActiveScene() const;
        bool setActiveScene(const std::string& sceneName);
        std::vector<std::string> getLoadedScenes() const;
        bool isSceneLoaded(const std::string& sceneName, bool orWaiting = false) const;

        types::PhysicsSettings getPhysicsSettings() const;
        bool setPhysicsSettings(const types::PhysicsSettings& settings);

        types::AudioSettings getAudioSettings() const;
        bool setAudioSettings(const types::AudioSettings& settings);

        types::RenderSettings getRenderSettings() const;
        bool setRenderSettings(const types::RenderSettings& settings);

    private:
        // VK-1687: replaces the current scene with newScene() plus a "Sun" directional light and a
        // primary "Main Camera", then saves it to filePath (and its .vfSettings sidecar). On failure
        // it removes the files it wrote and leaves an empty new scene.
        bool createStarterScene(const std::string& filePath);
        void performDeferredLoad(const std::string& filePath);
        // Deferred Play/Stop snapshot restore (Phase 3). Runs the same prologue as
        // performDeferredLoad, deserializes the in-memory snapshot, then calls
        // finishLoad() so all post-load subsystem wiring fires identically.
        void performDeferredSnapshotRestore();
        // Post-deserialization finalization (completed notification + IBL/navmesh/
        // terrain/settings application + clears sceneTransitioning). Shared by the
        // synchronous and incremental load paths.
        void finishLoad(const std::string& filePath, bool success);
        void performDeferredAdditiveLoad(const PendingAdditiveLoad& load);
        std::optional<EntityHandle> findAdditiveScene(const std::string& sceneName) const;
        // The additive scenes, the loads that wait and the trigger zones belong to the scene that is open. Called where
        // a new scene, a load or Stop is accepted, not where the scene is cleared: what is asked in between is meant for
        // the next scene.
        void forgetAdditiveScenes();
        void acquireAndNotifyResources(scene::Entity& entity) const;
    };
}
