#include "ScenePersistenceService.hpp"
#include "StreamingZoneManager.hpp"
#include "EntityStateService.hpp"
#include "../SceneSubtreeUtils.hpp"
#include "../common/EditorPlayMode.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityReference.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/BillboardAnimation.hpp"
#include "components/Components.hpp"
#include "serialization/SceneSerialization.hpp"
#include "serialization/PrefabSerialization.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "resource/AssetLifecycleHelpers.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/project/SceneEvents.hpp"
#include "../../events/project/ApplicationEvents.hpp"
#include "../../events/scene/SceneManagementEvents.hpp"
#include "../../events/scene/StreamingZoneEvents.hpp"
#include "../../events/scene/SceneSettingsEvents.hpp"
#include "../../events/render/RenderEvents.hpp"
#include "../../events/terrain/TerrainEvents.hpp"
#include "../../events/terrain/OceanEvents.hpp"
#include "../../events/physics/PhysicsSettingsEvents.hpp"
#include "../../events/audio/AudioSettingsEvents.hpp"
#include "../../events/render/PostProcessEvents.hpp"
#include "../../events/render/AtmosphereEvents.hpp"
#include "../../events/render/CloudEvents.hpp"
#include "../../events/navmesh/NavmeshEvents.hpp"
#include "../../events/volumetric/VolumetricNavEvents.hpp"
#include "../../events/project/ProjectEvents.hpp"
#include "../../events/input/ActionMappingEvents.hpp"
#include "../../events/ui/UIAuthoringEvents.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include "atmosphere/AtmosphereSettings.hpp"
#include "atmosphere/SunEntitySync.hpp"
#include "launch/ProjectPathRules.hpp"
#include "launch/Utf8Path.hpp"
#include "threading/JobSystem.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <functional>
#include <fstream>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

namespace services
{
    // Defined here so nlohmann::json stays out of the header (mirrors how
    // IncrementalLoadState is hidden). Holds the Play-time scene snapshot.
    struct PieSnapshotState
    {
        nlohmann::json json;
        std::string scenePath; // the edited scene's file, "" when it was never saved
    };

    namespace
    {
        // VK-1659: UIListView item instances are engine-managed and never serialized, so an entity tree
        // instantiated from a prefab or from JSON arrives with empty lists. Rebuild them from their templates
        // right away (a scene load does the same on SceneLoadedNotification). Without a UI service (some
        // tests) there is no handler and the lists stay empty, as before. Any other failure only leaves items
        // unbuilt: the tree itself is complete, so the caller still gets its root.
        void reconcileUIListViews(EntityHandle root)
        {
            events::ui::ReconcileUIListViewsCommand command;
            command.root = root;
            try
            {
                events::EventDispatcher::instance().execute(command);
            }
            catch (const std::exception& error)
            {
                const std::string noHandler = "No handler registered for command: " + std::string(command.getName());
                if (noHandler != error.what())
                {
                    vfLogWarning("UIListView: the items of the lists under an instantiated entity were not all built: {}",
                                 error.what());
                }
            }
        }

        // A loop that lost its component never ends. An open prefab survives a clear of the scene, and so does its sound.
        void endSceneSounds(internal::SoundsToEnd which)
        {
            const auto& registry = scene::EntityRegistry::getRegistry();
            std::vector<EntityHandle> sources;
            const auto collect = [&](const auto& view)
            {
                for (const entt::entity entity : view)
                {
                    if (!scene::isInEditorSandbox(registry, entity))
                        sources.push_back(internal::toHandle(entity));
                }
            };
            collect(registry.view<const components::AudioSource2DComponent>());
            collect(registry.view<const components::AudioSource3DComponent>());
            internal::endSounds(sources, which);
        }

        // VK-1660: a new scene, or a scene read from disk, must not inherit the previous scene's navmesh; a loaded
        // scene brings its own back in finishLoad (root NavmeshComponent). A Play -> Stop snapshot restore keeps it.
        // Without a navmesh service (some tests) there is no handler.
        void clearNavmeshForSceneChange()
        {
            events::navmesh::ClearNavmeshCommand command;
            try
            {
                events::EventDispatcher::instance().execute(command);
            }
            catch (const std::exception& error)
            {
                const std::string noHandler = "No handler registered for command: " + std::string(command.getName());
                if (noHandler != error.what())
                {
                    vfLogWarning("ScenePersistenceService: the previous scene's navmesh was not cleared: {}", error.what());
                }
            }
        }

        // VK-1660: the same for the volumetric navigation grids (keyed by volume UUID): a new scene or a disk load
        // drops them, and finishLoad loads the ones the scene's VolumetricNavVolumes saved (bakedRef). A Play -> Stop
        // snapshot restore keeps the loaded grids. Without a volumetric service (some tests) there is no handler.
        template <typename Command>
        void executeVolumetricNav(Command command, std::string_view what)
        {
            try
            {
                events::EventDispatcher::instance().execute(command);
            }
            catch (const std::exception& error)
            {
                const std::string noHandler = "No handler registered for command: " + std::string(command.getName());
                if (noHandler != error.what())
                {
                    vfLogWarning("ScenePersistenceService: {}: {}", what, error.what());
                }
            }
        }

        void unloadVolumetricNavForSceneChange()
        {
            executeVolumetricNav(events::volumetric::UnloadVolumetricNavCommand{},
                                 "the previous scene's volumetric navigation was not unloaded");
        }

        void loadSceneVolumetricVolumes()
        {
            executeVolumetricNav(events::volumetric::LoadSceneVolumetricVolumesCommand{},
                                 "the scene's volumetric navigation volumes were not loaded");
        }


        // VK-1687: the .vfSettings sidecar SceneSerialization::saveScene writes beside a scene (the
        // same rule as its private getSettingsPathForScene).
        std::filesystem::path starterSceneSettingsPath(const std::filesystem::path& scenePath)
        {
            std::filesystem::path settingsPath = scenePath;
            settingsPath.replace_extension(".vfSettings");
            return settingsPath;
        }
    }

    ScenePersistenceService::ScenePersistenceService(std::shared_ptr<scene::SceneGraphSystem> sceneGraph,
                                                     EntityStateService* entityStateService)
        : sceneGraph(sceneGraph)
          , entityStateService(entityStateService)
          , streamingZoneManager(std::make_unique<StreamingZoneManager>())
    {
    }

    ScenePersistenceService::~ScenePersistenceService() = default;

    void ScenePersistenceService::registerEventHandlers(events::EventDispatcher& dispatcher)
    {
        dispatcher.registerCommandHandler<events::scene::NewSceneCommand>(
            [this](const events::scene::NewSceneCommand&)
            {
                return newScene();
            });

        dispatcher.registerCommandHandler<events::scene::SaveSceneCommand>(
            [this](const events::scene::SaveSceneCommand& cmd)
            {
                // The scene graph holds the running game in Play, and after Stop until update() has
                // restored the edited scene. Neither may replace the authored file.
                if (internal::isEditorInPlayMode())
                {
                    vfLogError("Cannot save the scene in Play mode: stop Play first.");
                    return false;
                }
                if (pendingSnapshotRestore)
                {
                    vfLogError("Cannot save the scene: the scene from before Play is still being restored.");
                    return false;
                }
                return saveScene(cmd.filePath, cmd.withWorld);
            });

        dispatcher.registerCommandHandler<events::scene::LoadSceneCommand>(
            [this](const events::scene::LoadSceneCommand& cmd)
            {
                return loadScene(cmd.filePath);
            });

        dispatcher.registerCommandHandler<events::scene::QueueStartupSceneCommand>(
            [this](const events::scene::QueueStartupSceneCommand&)
            {
                return queueStartupScene();
            });

        dispatcher.registerCommandHandler<events::scene::SavePrefabCommand>(
            [this](const events::scene::SavePrefabCommand& cmd)
            {
                return savePrefab(cmd.entity, cmd.filePath);
            });

        dispatcher.registerCommandHandler<events::scene::LoadPrefabCommand>(
            [this](const events::scene::LoadPrefabCommand& cmd)
            {
                return loadPrefab(cmd.filePath, cmd.parent);
            });

        dispatcher.registerQueryHandler<events::scene::GetPrefabSourcePathQuery>(
            [this](const events::scene::GetPrefabSourcePathQuery& query)
            {
                return getPrefabSourcePath(query.entity);
            });

        dispatcher.registerQueryHandler<events::scene::CopyEntityToJsonQuery>(
            [this](const events::scene::CopyEntityToJsonQuery& query)
            {
                return copyEntityToJson(query.entity);
            });

        dispatcher.registerCommandHandler<events::scene::InstantiateEntityFromJsonCommand>(
            [this](const events::scene::InstantiateEntityFromJsonCommand& cmd)
            {
                return instantiateEntityFromJson(cmd.jsonText, cmd.parent, cmd.restoresDeleted);
            });

        dispatcher.registerCommandHandler<events::scene::InstantiateEntitiesFromJsonCommand>(
            [this](const events::scene::InstantiateEntitiesFromJsonCommand& cmd)
            {
                return instantiateEntitiesFromJson(cmd.jsonTexts, cmd.parent);
            });

        dispatcher.registerQueryHandler<events::scene::GetPhysicsSettingsQuery>(
            [this](const events::scene::GetPhysicsSettingsQuery&)
            {
                return getPhysicsSettings();
            });

        dispatcher.registerCommandHandler<events::scene::SetPhysicsSettingsCommand>(
            [this](const events::scene::SetPhysicsSettingsCommand& cmd)
            {
                return setPhysicsSettings(cmd.settings);
            });

        dispatcher.registerQueryHandler<events::scene::GetAudioSettingsQuery>(
            [this](const events::scene::GetAudioSettingsQuery&)
            {
                return getAudioSettings();
            });

        dispatcher.registerCommandHandler<events::scene::SetAudioSettingsCommand>(
            [this](const events::scene::SetAudioSettingsCommand& cmd)
            {
                return setAudioSettings(cmd.settings);
            });

        dispatcher.registerQueryHandler<events::scene::GetRenderSettingsQuery>(
            [this](const events::scene::GetRenderSettingsQuery&)
            {
                return getRenderSettings();
            });

        dispatcher.registerCommandHandler<events::scene::SetRenderSettingsCommand>(
            [this](const events::scene::SetRenderSettingsCommand& cmd)
            {
                return setRenderSettings(cmd.settings);
            });

        // VK-1654: a scene load or Play->Stop snapshot restore is queued for update(), or an
        // incremental load is still stepping. Additive loads don't count: they keep the current
        // scene and its render settings.
        dispatcher.registerQueryHandler<events::scene::IsSceneLoadPendingQuery>(
            [this](const events::scene::IsSceneLoadPendingQuery&)
            {
                return pendingLoadPath.has_value() || incrementalActive || pendingSnapshotRestore;
            });

        // VK-1365: per-scene plugin enable overrides
        dispatcher.registerQueryHandler<events::scene::GetScenePluginSettingsQuery>(
            [this](const events::scene::GetScenePluginSettingsQuery&)
            {
                return sceneGraph ? sceneGraph->getPluginSettings() : std::map<std::string, bool>{};
            });

        dispatcher.registerCommandHandler<events::scene::SetScenePluginSettingsCommand>(
            [this](const events::scene::SetScenePluginSettingsCommand& cmd)
            {
                if (!sceneGraph) return false;
                sceneGraph->setPluginSettings(cmd.settings);
                return true;
            });

        // Additive scene management
        dispatcher.registerCommandHandler<events::scene::LoadSceneAdditiveCommand>(
            [this](const events::scene::LoadSceneAdditiveCommand& cmd)
            {
                return loadSceneAdditive(cmd.scenePath, cmd.sceneName);
            });

        dispatcher.registerCommandHandler<events::scene::UnloadAdditiveSceneCommand>(
            [this](const events::scene::UnloadAdditiveSceneCommand& cmd)
            {
                return unloadAdditiveScene(cmd.sceneName);
            });

        dispatcher.registerCommandHandler<events::scene::SetActiveSceneCommand>(
            [this](const events::scene::SetActiveSceneCommand& cmd)
            {
                return setActiveScene(cmd.sceneName);
            });

        dispatcher.registerQueryHandler<events::scene::GetActiveSceneQuery>(
            [this](const events::scene::GetActiveSceneQuery&)
            {
                return getActiveScene();
            });

        dispatcher.registerQueryHandler<events::scene::GetLoadedScenesQuery>(
            [this](const events::scene::GetLoadedScenesQuery&)
            {
                return getLoadedScenes();
            });

        dispatcher.registerQueryHandler<events::scene::IsSceneLoadedQuery>(
            [this](const events::scene::IsSceneLoadedQuery& q)
            {
                return isSceneLoaded(q.sceneName, q.orWaiting);
            });

        dispatcher.registerCommandHandler<events::scene::CancelPendingSceneLoadsCommand>(
            [this](const events::scene::CancelPendingSceneLoadsCommand&)
            {
                cancelPendingLoads();
                // Only Stop sends this, after every onDestroy, which may still use its sound or start one.
                endSceneSounds(internal::SoundsToEnd::All);
            });

        // Play/Stop in-memory snapshot (Phase 3)
        dispatcher.registerCommandHandler<events::scene::CaptureSceneSnapshotCommand>(
            [this](const events::scene::CaptureSceneSnapshotCommand&)
            {
                return captureSnapshot();
            });

        dispatcher.registerCommandHandler<events::scene::RestoreSceneSnapshotCommand>(
            [this](const events::scene::RestoreSceneSnapshotCommand&)
            {
                return restoreSnapshot();
            });

        dispatcher.registerCommandHandler<events::scene::DiscardSceneSnapshotCommand>(
            [this](const events::scene::DiscardSceneSnapshotCommand&)
            {
                discardSnapshot();
            });

        // Streaming zone events
        streamingZoneManager->registerEventHandlers(dispatcher);
    }

    void ScenePersistenceService::cancelPendingLoads()
    {
        pendingLoadPath.reset();
        pendingAdditiveLoads.clear();

        // Drop any armed-but-not-yet-serviced snapshot restore (Phase 3); the
        // snapshot itself is kept so an explicit RestoreSceneSnapshotCommand can
        // still re-arm it.
        pendingSnapshotRestore = false;

        // Abort an in-progress incremental load so the transition flag doesn't
        // stay stuck (already-spawned entities are left for the next load/newScene
        // to clear, same as cancelling any deferred load mid-way).
        if (incrementalActive)
        {
            incrementalActive = false;
            if (incrementalState)
            {
                *incrementalState = serialization::IncrementalLoadState{};
            }
            scene::EntityRegistry::setSceneTransitioning(false);
        }
    }

    bool ScenePersistenceService::captureSnapshot()
    {
        if (!sceneGraph)
        {
            vfLogError("SceneGraph is null, cannot capture scene snapshot.");
            return false;
        }

        // The snapshot has no ground, plants or surface mask in it, and neither has the scene file that Stop reads when
        // there is no snapshot.
        auto& dispatcher = events::EventDispatcher::instance();
        if (dispatcher.hasCommandHandler<events::terrain::KeepUnsavedTerrainCommand>())
            dispatcher.execute(events::terrain::KeepUnsavedTerrainCommand{});

        pieSnapshot = std::make_unique<PieSnapshotState>();
        // VK-1889: asked now, not at Stop: a scene a script loads in Play moves the tracked path to its own
        // file, and saving the restored scene would then overwrite that file.
        pieSnapshot->scenePath = dispatcher.query(events::scene::GetCurrentScenePathQuery{});
        pieSnapshot->json = serialization::SceneSerialization::createSnapshot(*sceneGraph);

        // createSnapshot returns an empty/null json on failure.
        if (pieSnapshot->json.is_null() || pieSnapshot->json.empty())
        {
            vfLogError("Failed to capture scene snapshot.");
            pieSnapshot.reset();
            return false;
        }

        return true;
    }

    bool ScenePersistenceService::restoreSnapshot()
    {
        if (!pieSnapshot)
        {
            vfLogWarning("No scene snapshot captured; nothing to restore.");
            return false;
        }

        // Defer the heavy restore to update() (mirrors pendingLoadPath) so the
        // registry isn't rebuilt while the render thread may be reading it.
        forgetAdditiveScenes();
        pendingSnapshotRestore = true;
        return true;
    }

    void ScenePersistenceService::discardSnapshot()
    {
        pieSnapshot.reset();
    }

    void ScenePersistenceService::performDeferredSnapshotRestore()
    {
        if (!pieSnapshot || !sceneGraph)
        {
            pieSnapshot.reset();
            return;
        }

        auto& dispatcher = events::EventDispatcher::instance();

        // A copy: finishLoad publishes, and a handler may drop the snapshot.
        const std::string scenePath = pieSnapshot->scenePath;

        // Same prologue as performDeferredLoad: block render preparation from
        // touching the registry, tear down IBL/terrain, clear the scene + selection,
        // and broadcast that the scene was cleared.
        scene::EntityRegistry::setSceneTransitioning(true);

        events::render::RemoveIBLCommand removeIblCmd;
        dispatcher.execute(removeIblCmd);

        events::terrain::TerrainDeletedNotification terrainNotif;
        dispatcher.publish(terrainNotif);

        sceneGraph->clearScene();

        if (entityStateService)
        {
            entityStateService->clearSelection();
        }

        events::scene::SceneClearedNotification clearedNotif;
        dispatcher.publish(clearedNotif);

        // Same captureless progress callback performDeferredLoad uses.
        auto progressCallback = [](const std::string& entityName, size_t loaded, size_t total)
        {
            events::scene::SceneLoadingProgressUpdatedNotification progressNotif;
            progressNotif.currentEntityName = entityName;
            progressNotif.progress = (total > 0) ? static_cast<float>(loaded) / static_cast<float>(total) : 0.0f;
            events::EventDispatcher::instance().publish(progressNotif);
        };

        bool ok = serialization::SceneSerialization::restoreFromSnapshot(
            pieSnapshot->json, *sceneGraph, progressCallback);

        // Re-use the exact post-load wiring (IBL, terrain, per-mesh notifications,
        // navmesh, Apply* settings, SceneLoadedNotification, clears transitioning).
        // The notification also points the editor's scene path tracking back at the edited scene.
        finishLoad(scenePath, ok);

        pieSnapshot.reset();
    }

    bool ScenePersistenceService::newScene()
    {
        if (!sceneGraph)
        {
            vfLogError("SceneGraph is null, cannot create new scene.");
            return false;
        }

        scene::EntityRegistry::setSceneTransitioning(true);

        forgetAdditiveScenes();

        auto& dispatcher = events::EventDispatcher::instance();

        events::render::RemoveIBLCommand removeIblCmd;
        dispatcher.execute(removeIblCmd);

        events::terrain::TerrainDeletedNotification terrainNotif;
        dispatcher.publish(terrainNotif);

        clearNavmeshForSceneChange();
        unloadVolumetricNavForSceneChange();

        endSceneSounds(internal::SoundsToEnd::Loops);
        sceneGraph->clearScene();

        // VK-1687: clearScene keeps the root entity, so without this a new scene saved to disk would
        // carry the root uuid of the scene loaded before it. The registry's update hook moves the
        // uuid lookup entry.
        sceneGraph->GetRoot().addOrReplaceComponent<components::UUIDComponent>();

        sceneGraph->setPhysicsSettings(types::PhysicsSettings::createDefault());
        events::physics::ApplyPhysicsSettingsCommand physicsCmd;
        physicsCmd.settings = sceneGraph->getPhysicsSettings();
        dispatcher.execute(physicsCmd);

        sceneGraph->setAudioSettings(types::AudioSettings::createDefault());
        events::audio::ApplyAudioSettingsCommand audioCmd;
        audioCmd.settings = sceneGraph->getAudioSettings();
        dispatcher.execute(audioCmd);

        sceneGraph->setRenderSettings(types::RenderSettings::createDefault());
        sceneGraph->setPluginSettings({}); // VK-1365: new scene has no plugin overrides

        events::postprocess::ApplyPostProcessSettingsCommand postProcessCmd;
        postProcessCmd.settings = sceneGraph->getRenderSettings().postProcess;
        dispatcher.execute(postProcessCmd);

        events::atmosphere::ApplyAtmosphereSettingsCommand atmosphereCmd;
        atmosphereCmd.settings = sceneGraph->getRenderSettings().atmosphere;
        dispatcher.execute(atmosphereCmd);

        events::cloud::ApplyCloudSettingsCommand cloudCmd;
        cloudCmd.settings = sceneGraph->getRenderSettings().cloud;
        dispatcher.execute(cloudCmd);

        // VK-1654: settings this service does not apply itself (GI, Editor-only) follow the new scene.
        events::scene::RenderSettingsChangedNotification settingsNotif;
        settingsNotif.section = events::scene::RenderSettingsSection::All;
        settingsNotif.sceneLoad = true;
        dispatcher.publish(settingsNotif);

        if (entityStateService)
        {
            entityStateService->clearSelection();
        }

        events::scene::SceneClearedNotification notification;
        dispatcher.publish(notification);

        scene::EntityRegistry::setSceneTransitioning(false);

        return true;
    }

    events::scene::StartupSceneResult ScenePersistenceService::queueStartupScene()
    {
        events::scene::StartupSceneResult result;
        try
        {
            auto& dispatcher = events::EventDispatcher::instance();
            const auto project = dispatcher.query(events::project::GetCurrentProjectQuery{});
            const auto projectFile = dispatcher.query(events::project::GetProjectPathQuery{});
            if (!project.has_value() || project->startupScene.empty() || !projectFile.has_value() ||
                projectFile->empty())
            {
                return result;
            }

            // Project paths are narrow strings (the process code page: UTF-8 under the VK-1684
            // manifest), joined the way EditorHandler and the Runtime have always joined them.
            const std::filesystem::path scenePath =
                (std::filesystem::path(project->workingDirectory) / project->startupScene).lexically_normal();
            result.scenePath = scenePath.string();
            const std::string sceneText = launch::pathToUtf8(scenePath);

            std::error_code ec;
            const bool sceneExists = std::filesystem::exists(scenePath, ec);
            if (ec)
            {
                // Unknown is not missing: never write over a file that could not be checked.
                result.warning = "its startup scene " + sceneText + " could not be checked (" + ec.message() + ")";
                vfLogWarning("Startup scene could not be checked: {}: {}", result.scenePath, ec.message());
                return result;
            }
            if (!sceneExists)
            {
                // Only a .vfScene inside the project's own folder is ever created: a stale absolute
                // working directory (a moved project) must not write into the folder it names.
                std::error_code absoluteError;
                const std::filesystem::path absoluteProjectFile =
                    std::filesystem::absolute(std::filesystem::path(*projectFile), absoluteError);
                if (absoluteError || !launch::starterSceneAllowed(absoluteProjectFile.parent_path(), scenePath))
                {
                    result.warning = "its startup scene " + sceneText +
                                     " was not found (it is not a .vfScene inside the project folder, so none was created)";
                    vfLogWarning("Startup scene not found and not created (outside the project): {}", result.scenePath);
                    return result;
                }

                // The settings sidecar a deleted scene left behind holds the user's tuned settings;
                // a new scene would overwrite it with defaults, so it is kept and nothing is created.
                const std::filesystem::path settingsPath = starterSceneSettingsPath(scenePath);
                const bool settingsExist = std::filesystem::exists(settingsPath, ec);
                if (settingsExist || ec)
                {
                    result.warning = "its startup scene " + sceneText + " is missing, but its settings file " +
                                     launch::pathToUtf8(settingsPath.filename()) +
                                     " is still there, so no new scene was created (move that file away to get one)";
                    vfLogWarning("Startup scene missing; not created because its settings file exists: {}",
                                 settingsPath.string());
                    return result;
                }

                if (!createStarterScene(result.scenePath))
                {
                    result.warning = "its startup scene " + sceneText + " was missing and could not be created";
                    vfLogWarning("Startup scene could not be created: {}", result.scenePath);
                    return result;
                }
                result.created = true;
                vfLogInfo("Startup scene created: {}", result.scenePath);
            }

            result.queued = loadScene(result.scenePath);
            if (!result.queued)
            {
                result.warning = "its startup scene " + sceneText + " could not be queued";
                vfLogWarning("Startup scene could not be queued: {}", result.scenePath);
            }
        }
        catch (const std::exception& e)
        {
            // Never throws: a broken startup scene must not fail the project load (VK-1682 exit 3).
            result.warning = std::string("its startup scene could not be prepared: ") + e.what();
            vfLogError("Startup scene could not be prepared: {}", e.what());
        }
        return result;
    }

    bool ScenePersistenceService::createStarterScene(const std::string& filePath)
    {
        if (!sceneGraph)
        {
            vfLogError("SceneGraph is null, cannot create a starter scene.");
            return false;
        }

        const std::filesystem::path scenePath(filePath);
        const std::filesystem::path settingsPath = starterSceneSettingsPath(scenePath);
        const std::filesystem::path settingsMetaPath = asset::AssetMetadataSerializer::getMetaPath(settingsPath);

        // A failed build removes only the files it wrote itself.
        const auto existedBefore = [](const std::filesystem::path& path)
        {
            std::error_code ec;
            const bool exists = std::filesystem::exists(path, ec);
            return exists || ec;
        };
        const bool sceneExisted = existedBefore(scenePath);
        const bool settingsExisted = existedBefore(settingsPath);
        const bool settingsMetaExisted = existedBefore(settingsMetaPath);

        bool saved = false;
        try
        {
            // Default settings, no entities and a fresh root uuid.
            if (newScene())
            {
                scene::Entity& root = sceneGraph->GetRoot();

                // The sun points where the default sky draws it (azimuth 0, elevation 45), so turning
                // the atmosphere on later lines the two up; that also keeps the editor from adding
                // its own auto-Sun (it only does so when no directional light exists).
                const ::render::atmosphere::AtmosphereSettings sky{};
                scene::Entity sun("Sun");
                sceneGraph->addChild(root, sun);
                sun.getComponent<components::TransformComponent>().rotation =
                    ::render::atmosphere::directionalLightEulerForSun(sky.sunAzimuth, sky.sunElevation);
                sun.addComponent<components::DirectionalLightComponent>();

                // 12 m behind the origin, 3 m up, looking along +Z at it.
                scene::Entity camera("Main Camera");
                sceneGraph->addChild(root, camera);
                auto& cameraTransform = camera.getComponent<components::TransformComponent>();
                cameraTransform.position = {0.0f, 3.0f, -12.0f};
                cameraTransform.rotation = {0.0f, 180.0f, 0.0f};
                camera.addComponent<components::CameraComponent>().isPrimary = true;

                // Written in the current format: the settings go to the .vfSettings sidecar beside
                // the scene (saveScene creates the folder). The caller then loads the file like any
                // other scene, which adds the billboards and wires the lights and the camera.
                saved = saveScene(filePath);
            }
        }
        catch (const std::exception& e)
        {
            vfLogError("Starter scene {} could not be built: {}", filePath, e.what());
            saved = false;
        }

        if (!saved)
        {
            // Leave neither a half-written scene nor its sidecar behind (a sidecar left here would
            // block the next try, see queueStartupScene), and no unsaved, never-loaded starter
            // entities in the editor.
            std::error_code ec;
            if (!sceneExisted)
            {
                std::filesystem::remove(scenePath, ec);
            }
            if (!settingsExisted)
            {
                std::filesystem::remove(settingsPath, ec);
            }
            if (!settingsMetaExisted)
            {
                std::filesystem::remove(settingsMetaPath, ec);
            }
            try
            {
                newScene();
            }
            catch (const std::exception& e)
            {
                vfLogError("The scene could not be cleared after a failed starter scene: {}", e.what());
            }
            // newScene() raises the transition flag and clears it only when it returns normally.
            scene::EntityRegistry::setSceneTransitioning(false);
        }
        return saved;
    }

    bool ScenePersistenceService::saveScene(const std::string& filePath, bool withWorld)
    {
        if (!sceneGraph)
        {
            vfLogError("SceneGraph is null, cannot save scene.");
            return false;
        }

        if (filePath.empty())
        {
            vfLogError("File path is empty, cannot save scene.");
            return false;
        }

        // VK-1950: the scene file goes first and holds every entity that no sector file holds as it is now. So wherever
        // this stops, each entity is in one of the files. Once the sectors are written, the scene file gives those
        // entities up.
        auto& dispatcher = events::EventDispatcher::instance();
        const bool hasWorldService = dispatcher.hasCommandHandler<events::world::PrepareSceneFileCommand>();
        std::unordered_set<uint64_t> leftOutRoots;
        if (hasWorldService)
            leftOutRoots = dispatcher.execute(events::world::PrepareSceneFileCommand{});
        if (!serialization::SceneSerialization::saveScene(*sceneGraph, filePath, leftOutRoots))
        {
            return false;
        }

        bool saved = true;
        if (hasWorldService && withWorld)
        {
            const auto world = dispatcher.execute(events::world::WriteWorldFilesCommand{});
            saved = world.saved;
            if (world.leftOutRoots != leftOutRoots &&
                !serialization::SceneSerialization::saveScene(*sceneGraph, filePath, world.leftOutRoots))
            {
                saved = false;
                if (world.saved)
                {
                    vfLogError("The world is saved, but the scene file '{}' could not be written again after it. It may "
                               "still hold entities that the sector files have by now; save again.", filePath);
                }
            }
        }

        events::scene::SceneSavedNotification notification;
        notification.scenePath = filePath;
        dispatcher.publish(notification);

        return saved;
    }

    void ScenePersistenceService::setIncrementalLoadBudget(int entitiesPerFrame)
    {
        incrementalLoadBudget = entitiesPerFrame;
    }

    void ScenePersistenceService::update()
    {
#if defined(DEBUG) || defined(VF_DEVELOPMENT)
        // VK-1820: main-thread-only. A load, clear, Play->Stop restore or incremental step creates and
        // destroys entities and EnTT pools, and EnTT has no locking. Both hosts call this from
        // FrameTaskGraph's exclusive "Scene" stage: the main thread, before any frame task starts. This
        // catches a caller that moves it back onto a worker. isMainThread() is true while the JobSystem is
        // not initialised (Tests.exe). Logged once.
        {
            static std::atomic<bool> offThreadReported{false};
            if (!threading::JobSystem::instance().isMainThread() &&
                !offThreadReported.exchange(true, std::memory_order_relaxed))
            {
                vfLogError("[ScenePersistence] update() ran OFF the main thread. It must run in the frame "
                           "graph's exclusive 'Scene' stage (FrameTaskGraph::addExclusiveStage), never as a "
                           "task: entity and EnTT pool changes here race every other frame task.");
            }
        }
#endif

        // Drive an in-progress incremental load before anything else; only one
        // scene load runs at a time, so hold off other work until it finishes.
        if (incrementalActive)
        {
            bool more = serialization::SceneSerialization::stepIncrementalLoad(
                *incrementalState, incrementalLoadBudget);
            if (!more)
            {
                incrementalActive = false;
                finishLoad(incrementalFilePath, incrementalState->success);
            }
            return;
        }

        // Play/Stop in-memory snapshot restore (Phase 3). Like a deferred load,
        // run it here (not mid-frame) so the render thread isn't reading the
        // registry while it is rebuilt; hold off other loads until it completes.
        if (pendingSnapshotRestore)
        {
            pendingSnapshotRestore = false;
            performDeferredSnapshotRestore();
            return;
        }

        if (pendingLoadPath.has_value())
        {
            std::string filePath = std::move(pendingLoadPath.value());
            pendingLoadPath.reset();
            performDeferredLoad(filePath);
            if (incrementalActive)
            {
                return; // incremental load just began; resume stepping next frame
            }
        }

        if (!pendingAdditiveLoads.empty())
        {
            PendingAdditiveLoad load = std::move(pendingAdditiveLoads.front());
            pendingAdditiveLoads.pop_front();
            performDeferredAdditiveLoad(load);
        }

        if (streamingZoneManager)
        {
            streamingZoneManager->update();
        }
    }

    bool ScenePersistenceService::loadScene(const std::string& filePath)
    {
        if (!sceneGraph)
        {
            vfLogError("SceneGraph is null, cannot load scene.");
            return false;
        }

        if (filePath.empty())
        {
            vfLogError("File path is empty, cannot load scene.");
            return false;
        }

        // NOTE: This only queues the load for the next frame (deferred loading).
        // A return value of true means the request was accepted, NOT that the scene
        // loaded successfully. Callers must subscribe to SceneLoadingCompletedNotification
        // to determine actual load success/failure.
        forgetAdditiveScenes();
        events::scene::SceneLoadingStartedNotification startNotif;
        startNotif.scenePath = filePath;
        events::EventDispatcher::instance().publish(startNotif);

        pendingLoadPath = filePath;

        return true;
    }

    void ScenePersistenceService::performDeferredLoad(const std::string& filePath)
    {
        // Block render preparation from accessing registry during scene load
        scene::EntityRegistry::setSceneTransitioning(true);

        auto& dispatcher = events::EventDispatcher::instance();

        events::render::RemoveIBLCommand removeIblCmd;
        dispatcher.execute(removeIblCmd);

        events::terrain::TerrainDeletedNotification terrainNotif;
        dispatcher.publish(terrainNotif);

        clearNavmeshForSceneChange();
        unloadVolumetricNavForSceneChange();

        endSceneSounds(internal::SoundsToEnd::Loops);
        sceneGraph->clearScene();

        if (entityStateService)
        {
            entityStateService->clearSelection();
        }

        events::scene::SceneClearedNotification clearedNotif;
        dispatcher.publish(clearedNotif);

        // Captureless so it can be safely stored and invoked across future frames
        // by the incremental loader (no dangling reference to a local dispatcher).
        auto progressCallback = [](const std::string& entityName, size_t loaded, size_t total)
        {
            events::scene::SceneLoadingProgressUpdatedNotification progressNotif;
            progressNotif.currentEntityName = entityName;
            progressNotif.progress = (total > 0) ? static_cast<float>(loaded) / static_cast<float>(total) : 0.0f;
            events::EventDispatcher::instance().publish(progressNotif);
        };

        if (incrementalLoadBudget > 0)
        {
            if (!incrementalState)
            {
                incrementalState = std::make_unique<serialization::IncrementalLoadState>();
            }
            bool stepping = serialization::SceneSerialization::beginIncrementalLoad(
                filePath, *sceneGraph, progressCallback, *incrementalState);
            if (stepping)
            {
                // Deserialization continues over the next frames in update();
                // finishLoad() runs when the work stack drains.
                incrementalActive = true;
                incrementalFilePath = filePath;
                return;
            }
            finishLoad(filePath, incrementalState->success);
            return;
        }

        bool success = serialization::SceneSerialization::loadSceneInto(filePath, *sceneGraph, progressCallback);
        finishLoad(filePath, success);
    }

    void ScenePersistenceService::finishLoad(const std::string& filePath, bool success)
    {
        auto& dispatcher = events::EventDispatcher::instance();

        events::scene::SceneLoadingCompletedNotification completeNotif;
        completeNotif.scenePath = filePath;
        completeNotif.success = success;
        if (!success)
        {
            completeNotif.errorMessage = "Failed to load scene file";
        }
        else
        {
            // An incremental load draws entities before it ends. Before the notification: a save slot sets its starts there.
            scene::resetBillboardAnimations(scene::EntityRegistry::getRegistry());
        }
        dispatcher.publish(completeNotif);

        if (!success)
        {
            scene::EntityRegistry::setSceneTransitioning(false);
            return;
        }

        {
            scene::Entity& root = sceneGraph->GetRoot();

            // VK-1574: apply persisted IBL knobs on load (editor + runtime).
            //
            // These live in RenderPassHandler and are uploaded into the shared CameraUBO every
            // frame, so they are process-global and survive a scene swap. They must therefore be
            // written on EVERY load, not only when the incoming scene has a valid IBL — otherwise a
            // scene with no IBLComponent inherits the previous scene's intensity/rotation/tint and
            // renders too bright, rotated and tinted, with nothing in its own data explaining why.
            // Defaulting from a fresh IBLComponent keeps the neutral values in sync with the
            // component's own declared defaults.
            const components::IBLComponent neutralIbl{};
            events::render::SetIBLParamsCommand paramsCmd;
            paramsCmd.intensity = neutralIbl.intensity;
            paramsCmd.rotationDeg = neutralIbl.rotationDeg;
            paramsCmd.tint = neutralIbl.tint;

            if (root.hasComponent<components::IBLComponent>())
            {
                const auto& ibl = root.getComponent<components::IBLComponent>();
                if (ibl.hdrRef.isValid())
                {
                    events::render::SetIBLCommand setIblCmd;
                    setIblCmd.hdrPath = ibl.hdrRef.resolve();
                    dispatcher.execute(setIblCmd);

                    paramsCmd.intensity = ibl.intensity;
                    paramsCmd.rotationDeg = ibl.rotationDeg;
                    paramsCmd.tint = ibl.tint;
                }
            }
            dispatcher.execute(paramsCmd);

            if (root.hasComponent<components::NavmeshComponent>())
            {
                const auto& navmeshComp = root.getComponent<components::NavmeshComponent>();
                if (navmeshComp.navmeshRef.isValid())
                {
                    const std::string& navmeshPath = navmeshComp.navmeshRef.resolve();
                    std::string ext = std::filesystem::path(navmeshPath).extension().string();
                    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

                    if (ext == ".vfnavindex")
                    {
                        // Tiled navmesh: the asset is the index file, tiles live beside it
                        events::navmesh::LoadNavmeshTiledCommand loadTiledCmd;
                        loadTiledCmd.directory = std::filesystem::path(navmeshPath).parent_path().string();
                        dispatcher.execute(loadTiledCmd);
                    }
                    else
                    {
                        events::navmesh::LoadNavmeshCommand loadNavCmd;
                        loadNavCmd.filePath = navmeshPath;
                        dispatcher.execute(loadNavCmd);
                    }
                }
            }

            // VK-1660: the volumetric navigation grids the scene's volumes saved (also on Play -> Stop: volumes whose
            // grid is still loaded keep it).
            loadSceneVolumetricVolumes();

            auto& registry = scene::EntityRegistry::getRegistry();
            auto meshView = registry.view<components::MeshComponent>();
            int meshCount = 0;
            for (auto entity : meshView)
            {
                const auto& meshComp = meshView.get<components::MeshComponent>(entity);
                if (meshComp.meshRef.isValid())
                {
                    meshCount++;
                    events::scene::MeshDataChangedNotification meshNotif;
                    meshNotif.entity = internal::toHandle(entity);
                    meshNotif.meshPath = meshComp.meshRef.resolve();
                    meshNotif.animatorPath = meshComp.animatorRef.resolve();
                    dispatcher.publish(meshNotif);
                }
            }

            {
                struct TerrainLoadRequest
                {
                    asset::AssetRef ref;
                    std::string path;
                };
                std::vector<TerrainLoadRequest> terrainRequests;
                std::vector<EntityHandle> terrainEntitiesToDelete;

                std::vector<EntityHandle> takenBack;
                if (dispatcher.hasCommandHandler<events::terrain::TakeBackUnsavedTerrainCommand>())
                    takenBack = dispatcher.execute(events::terrain::TakeBackUnsavedTerrainCommand{});

                auto terrainView = registry.view<components::TerrainComponent>();
                for (auto entity : terrainView)
                {
                    if (std::ranges::find(takenBack, internal::toHandle(entity)) != takenBack.end())
                        continue;
                    const auto& terrainComp = terrainView.get<components::TerrainComponent>(entity);
                    std::string path = terrainComp.terrainRef.isValid()
                                           ? terrainComp.terrainRef.resolve()
                                           : std::string{};
                    if (path.empty())
                        path = terrainComp.savePath;
                    if (!path.empty())
                    {
                        terrainRequests.push_back({terrainComp.terrainRef, std::move(path)});
                        terrainEntitiesToDelete.push_back(internal::toHandle(entity));
                    }
                }

                for (auto handle : terrainEntitiesToDelete)
                {
                    events::terrain::DeleteTerrainCommand delCmd;
                    delCmd.terrainEntity = handle;
                    dispatcher.execute(delCmd);
                }

                for (const auto& request : terrainRequests)
                {
                    events::terrain::LoadTerrainCommand loadCmd;
                    loadCmd.path = request.path;
                    loadCmd.terrainRef = request.ref;
                    dispatcher.execute(loadCmd);
                }
            }

            {
                events::ocean::RebuildOceanFromComponentsCommand rebuildOceanCmd;
                dispatcher.execute(rebuildOceanCmd);
            }

            events::physics::ApplyPhysicsSettingsCommand physicsCmd;
            physicsCmd.settings = sceneGraph->getPhysicsSettings();
            dispatcher.execute(physicsCmd);

            events::audio::ApplyAudioSettingsCommand audioCmd;
            audioCmd.settings = sceneGraph->getAudioSettings();
            dispatcher.execute(audioCmd);

            events::render::ApplyShadowSettingsCommand renderCmd;
            renderCmd.settings = sceneGraph->getRenderSettings();
            dispatcher.execute(renderCmd);

            // Apply the scene's display settings (VSync present mode) to the swapchain.
            events::application::ApplyDisplaySettingsNotification displayNotif;
            displayNotif.presentMode = sceneGraph->getRenderSettings().display.presentMode;
            displayNotif.msaa = sceneGraph->getRenderSettings().display.msaa;
            dispatcher.publish(displayNotif);

            events::postprocess::ApplyPostProcessSettingsCommand postProcessCmd;
            postProcessCmd.settings = sceneGraph->getRenderSettings().postProcess;
            dispatcher.execute(postProcessCmd);

            events::atmosphere::ApplyAtmosphereSettingsCommand atmosphereCmd;
            atmosphereCmd.settings = sceneGraph->getRenderSettings().atmosphere;
            dispatcher.execute(atmosphereCmd);

            events::cloud::ApplyCloudSettingsCommand cloudCmd;
            cloudCmd.settings = sceneGraph->getRenderSettings().cloud;
            dispatcher.execute(cloudCmd);

            // VK-1654: settings this service does not apply itself (GI, Editor-only) follow the
            // loaded scene. Also covers the Play->Stop snapshot restore, which ends here too.
            events::scene::RenderSettingsChangedNotification settingsNotif;
            settingsNotif.section = events::scene::RenderSettingsSection::All;
            settingsNotif.sceneLoad = true;
            dispatcher.publish(settingsNotif);

            const auto& sceneInputMapping = sceneGraph->getInputMappingPath();
            if (sceneInputMapping.has_value() && !sceneInputMapping->empty())
            {
                auto projectOpt = dispatcher.query(events::project::GetCurrentProjectQuery{});
                std::filesystem::path mappingPath = *sceneInputMapping;
                if (projectOpt.has_value() && !projectOpt->workingDirectory.empty() && mappingPath.is_relative())
                {
                    mappingPath = std::filesystem::path(projectOpt->workingDirectory) / mappingPath;
                }

                if (std::filesystem::exists(mappingPath))
                {
                    events::input::LoadActionBindingsCommand mappingCmd;
                    mappingCmd.filePath = mappingPath.string();
                    dispatcher.execute(mappingCmd);
                    vfLogInfo("Scene input mapping loaded: {}", mappingPath.string());
                }
                else
                {
                    vfLogWarning("Scene input mapping not found: {}", mappingPath.string());
                }
            }

            events::scene::SceneLoadedNotification notification;
            notification.scenePath = filePath;
            dispatcher.publish(notification);
        }

        // Re-allow render preparation to access registry
        scene::EntityRegistry::setSceneTransitioning(false);
    }

    bool ScenePersistenceService::savePrefab(EntityHandle entity, const std::string& filePath)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry))
        {
            return false;
        }

        scene::Entity& root = sceneGraph->GetRoot();
        if (internal::fromHandle(entity) == root.getHandle())
        {
            vfLogWarning("Cannot save root entity as prefab");
            return false;
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        bool success = serialization::PrefabSerialization::savePrefab(sceneEntity, filePath);

        if (success)
        {
            // Saving an entity as a prefab makes it an instance of that prefab —
            // link it so it immediately becomes "Update Prefab"-able.
            registry.emplace_or_replace<components::PrefabInstanceComponent>(
                internal::fromHandle(entity)).sourcePrefabPath = filePath;

            events::scene::PrefabCreatedNotification notification;
            notification.filePath = filePath;
            notification.sourceEntity = entity;
            events::EventDispatcher::instance().publish(notification);
        }

        return success;
    }

    std::optional<EntityHandle> ScenePersistenceService::loadPrefab(const std::string& filePath,
                                                                    std::optional<EntityHandle> parent)
    {
        scene::Entity parentEntity = sceneGraph->GetRoot();
        if (parent.has_value() && parent->isValid())
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            if (internal::isValidHandle(*parent, registry))
            {
                parentEntity = scene::Entity(internal::fromHandle(*parent));
            }
        }

        auto result = serialization::PrefabSerialization::loadPrefab(filePath, parentEntity, *sceneGraph);

        if (result.has_value())
        {
            auto handle = internal::toHandle(result->getHandle());
            auto& dispatcher = events::EventDispatcher::instance();

            // Link the instantiated root back to its source asset so the editor can
            // "Update Prefab" later. Root only — children are never self-linked.
            scene::EntityRegistry::getRegistry()
                .emplace_or_replace<components::PrefabInstanceComponent>(result->getHandle())
                .sourcePrefabPath = filePath;

            acquireAndNotifyResources(*result);
            reconcileUIListViews(handle);

            events::scene::PrefabInstantiatedNotification notification;
            notification.filePath = filePath;
            notification.rootEntity = handle;
            dispatcher.publish(notification);

            return handle;
        }

        return std::nullopt;
    }

    std::string ScenePersistenceService::getPrefabSourcePath(EntityHandle entity) const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(entity, registry))
        {
            return {};
        }

        entt::entity handle = internal::fromHandle(entity);
        if (const auto* link = registry.try_get<components::PrefabInstanceComponent>(handle))
        {
            return link->sourcePrefabPath;
        }

        return {};
    }

    void ScenePersistenceService::acquireAndNotifyResources(scene::Entity& entity) const
    {
        // Balance the per-entity releaseEntityAssets() that fires on delete —
        // without this, deleting the instantiated subtree drops refcounts to zero
        // and the GPU resources get released even if the subtree is re-added.
        resource::acquireEntityAssets(entity, resource::AssetLifecycleManager::instance());

        if (entity.hasComponent<components::MeshComponent>())
        {
            const auto& meshComp = entity.getComponent<components::MeshComponent>();
            if (meshComp.meshRef.isValid())
            {
                events::scene::MeshDataChangedNotification meshNotif;
                meshNotif.entity = internal::toHandle(entity.getHandle());
                meshNotif.meshPath = meshComp.meshRef.resolve();
                meshNotif.animatorPath = meshComp.animatorRef.resolve();
                events::EventDispatcher::instance().publish(meshNotif);
            }
        }

        for (auto& child : entity.getChildren())
        {
            acquireAndNotifyResources(child);
        }
    }

    std::string ScenePersistenceService::copyEntityToJson(EntityHandle entity) const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!sceneGraph || !internal::isValidHandle(entity, registry))
        {
            return {};
        }

        scene::Entity& root = sceneGraph->GetRoot();
        if (internal::fromHandle(entity) == root.getHandle())
        {
            vfLogWarning("Cannot copy the root entity");
            return {};
        }

        scene::Entity sceneEntity(internal::fromHandle(entity));
        return serialization::PrefabSerialization::serializeEntityTree(
            sceneEntity, serialization::PrefabSerialization::EntityIds::Keep).dump();
    }

    std::optional<EntityHandle> ScenePersistenceService::instantiateEntityFromJson(
        const std::string& jsonText, std::optional<EntityHandle> parent, bool restoresDeleted)
    {
        const std::vector<EntityHandle> roots = instantiateEntitiesFromJson({jsonText}, parent, restoresDeleted);
        return roots.empty() ? std::nullopt : std::optional(roots.front());
    }

    std::vector<EntityHandle> ScenePersistenceService::instantiateEntitiesFromJson(
        const std::vector<std::string>& jsonTexts, std::optional<EntityHandle> parent, bool restoresDeleted)
    {
        if (!sceneGraph)
        {
            return {};
        }

        std::vector<nlohmann::json> trees;
        trees.reserve(jsonTexts.size());
        for (const std::string& jsonText : jsonTexts)
        {
            nlohmann::json tree = nlohmann::json::parse(jsonText, nullptr, false);
            if (tree.is_object())
            {
                trees.push_back(std::move(tree));
            }
            else
            {
                vfLogError("Instantiate entities from JSON: a text is not the JSON of an entity");
            }
        }

        scene::Entity parentEntity = sceneGraph->GetRoot();
        if (parent.has_value() && parent->isValid())
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            if (internal::isValidHandle(*parent, registry))
            {
                parentEntity = scene::Entity(internal::fromHandle(*parent));
            }
        }

        using serialization::PrefabSerialization;
        std::vector<scene::Entity> roots = PrefabSerialization::deserializeEntityTrees(
            trees, parentEntity, *sceneGraph,
            restoresDeleted ? PrefabSerialization::EntityIds::Keep : PrefabSerialization::EntityIds::Drop);
        if (restoresDeleted)
        {
            serialization::SceneSerialization::resolveRenderTextureSourceNames();
            scene::relinkRestoredSockets(scene::EntityRegistry::getRegistry());
        }

        std::vector<EntityHandle> handles;
        for (scene::Entity& instantiated : roots)
        {
            acquireAndNotifyResources(instantiated);

            const EntityHandle handle = internal::toHandle(instantiated.getHandle());
            reconcileUIListViews(handle);
            handles.push_back(handle);

            // VK-1846: a paste or an undo re-creates entities without HierarchyService::createEntity, so nothing else
            // tells the world service that this root needs a sector.
            events::scene::EntityCreatedNotification created;
            created.entity = handle;
            created.name = instantiated.getName();
            created.parent = internal::toHandle(parentEntity.getHandle());
            events::EventDispatcher::instance().publish(created);
        }
        return handles;
    }

    bool ScenePersistenceService::loadSceneAdditive(const std::string& scenePath, const std::string& sceneName)
    {
        if (!sceneGraph)
        {
            vfLogError("SceneGraph is null, cannot load additive scene.");
            return false;
        }

        if (scenePath.empty() || sceneName.empty())
        {
            vfLogError("Scene path or name is empty, cannot load additive scene.");
            return false;
        }

        if (isSceneLoaded(sceneName))
        {
            vfLogWarning("Additive scene '{}' is already loaded.", sceneName);
            return false;
        }
        if (isSceneLoaded(sceneName, true))
        {
            vfLogWarning("Additive scene '{}' already waits to be loaded.", sceneName);
            return false;
        }

        // Queue for deferred loading
        pendingAdditiveLoads.push_back(PendingAdditiveLoad{scenePath, sceneName});
        return true;
    }

    void ScenePersistenceService::forgetAdditiveScenes()
    {
        activeAdditiveScene = EntityHandle::invalid();
        pendingAdditiveLoads.clear();
        streamingZoneManager->forgetZones();
    }

    std::optional<EntityHandle> ScenePersistenceService::findAdditiveScene(const std::string& sceneName) const
    {
        // Until an accepted load or Stop is performed the old scene is still there, but its names are free already.
        if (pendingLoadPath.has_value() || pendingSnapshotRestore)
            return std::nullopt;
        for (const auto [entity, additive] :
             scene::EntityRegistry::getRegistry().view<const components::AdditiveSceneComponent>().each())
        {
            if (additive.sceneName == sceneName)
                return internal::toHandle(entity);
        }
        return std::nullopt;
    }

    void ScenePersistenceService::performDeferredAdditiveLoad(const PendingAdditiveLoad& load)
    {
        if (isSceneLoaded(load.sceneName))
        {
            // Asked for together with the load of a save slot that holds it.
            vfLogWarning("Additive scene '{}' came with the scene, it is not loaded again.", load.sceneName);
            return;
        }

        auto& dispatcher = events::EventDispatcher::instance();

        // Create a container entity under the scene root
        scene::Entity& root = sceneGraph->GetRoot();
        scene::Entity container(load.sceneName);

        if (!container.isValid())
        {
            vfLogError("Failed to create container entity for additive scene '{}'", load.sceneName);
            return;
        }

        sceneGraph->addChild(root, container);

        // Tag the container with AdditiveSceneComponent
        container.addComponent<components::AdditiveSceneComponent>(
            components::AdditiveSceneComponent{load.sceneName, load.scenePath});

        auto progressCallback = [&dispatcher](const std::string& entityName, size_t loaded, size_t total)
        {
            events::scene::SceneLoadingProgressUpdatedNotification progressNotif;
            progressNotif.currentEntityName = entityName;
            progressNotif.progress = (total > 0) ? static_cast<float>(loaded) / static_cast<float>(total) : 0.0f;
            dispatcher.publish(progressNotif);
        };

        bool success = serialization::SceneSerialization::loadSceneAdditive(
            load.scenePath, *sceneGraph, container, progressCallback);

        if (!success)
        {
            vfLogError("Failed to load additive scene '{}' from '{}'", load.sceneName, load.scenePath);
            sceneGraph->removeEntity(container);
            return;
        }

        acquireAndNotifyResources(container);

        events::scene::AdditiveSceneLoadedNotification notification;
        notification.sceneName = load.sceneName;
        notification.scenePath = load.scenePath;
        notification.rootEntity = internal::toHandle(container.getHandle());
        dispatcher.publish(notification);
    }

    bool ScenePersistenceService::unloadAdditiveScene(const std::string& sceneName)
    {
        if (!sceneGraph)
        {
            vfLogError("SceneGraph is null, cannot unload additive scene.");
            return false;
        }

        const auto waiting = std::ranges::find(pendingAdditiveLoads, sceneName, &PendingAdditiveLoad::sceneName);
        if (waiting != pendingAdditiveLoads.end())
        {
            pendingAdditiveLoads.erase(waiting);
            return true;
        }

        const auto loaded = findAdditiveScene(sceneName);
        if (!loaded)
        {
            vfLogWarning("Additive scene '{}' is not loaded.", sceneName);
            return false;
        }

        // From here on its name is free and it is not loaded, also for its own scripts, which end now.
        scene::EntityRegistry::getRegistry().remove<components::AdditiveSceneComponent>(internal::fromHandle(*loaded));

        // A delete like any other: what Play started for the entities ends, and their assets are given back.
        auto& dispatcher = events::EventDispatcher::instance();
        events::scene::DeleteEntityCommand deletion;
        deletion.entity = *loaded;
        dispatcher.execute(deletion);

        events::scene::AdditiveSceneUnloadedNotification notification;
        notification.sceneName = sceneName;
        dispatcher.publish(notification);

        return true;
    }

    std::string ScenePersistenceService::getActiveScene() const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!internal::isValidHandle(activeAdditiveScene, registry))
            return "Main";
        const auto* additive =
            registry.try_get<components::AdditiveSceneComponent>(internal::fromHandle(activeAdditiveScene));
        return additive ? additive->sceneName : "Main"; // it has none any more while it is unloaded
    }

    bool ScenePersistenceService::setActiveScene(const std::string& sceneName)
    {
        const auto additive = findAdditiveScene(sceneName);
        if (sceneName == "Main" || additive)
        {
            activeAdditiveScene = additive.value_or(EntityHandle::invalid());
            return true;
        }

        vfLogWarning("Cannot set active scene to '{}': scene not loaded.", sceneName);
        return false;
    }

    std::vector<std::string> ScenePersistenceService::getLoadedScenes() const
    {
        std::vector<std::string> scenes;
        scenes.push_back("Main");
        for (const auto [entity, additive] :
             scene::EntityRegistry::getRegistry().view<const components::AdditiveSceneComponent>().each())
        {
            if (isSceneLoaded(additive.sceneName)) // not while a change of scene waits
                scenes.push_back(additive.sceneName);
        }
        return scenes;
    }

    bool ScenePersistenceService::isSceneLoaded(const std::string& sceneName, bool orWaiting) const
    {
        if (sceneName == "Main") return true;
        return findAdditiveScene(sceneName).has_value() ||
               (orWaiting && std::ranges::find(pendingAdditiveLoads, sceneName, &PendingAdditiveLoad::sceneName) !=
                                 pendingAdditiveLoads.end());
    }

    types::PhysicsSettings ScenePersistenceService::getPhysicsSettings() const
    {
        if (!sceneGraph)
        {
            return types::PhysicsSettings::createDefault();
        }
        return sceneGraph->getPhysicsSettings();
    }

    bool ScenePersistenceService::setPhysicsSettings(const types::PhysicsSettings& settings)
    {
        if (!sceneGraph)
        {
            return false;
        }
        sceneGraph->setPhysicsSettings(settings);
        return true;
    }

    types::AudioSettings ScenePersistenceService::getAudioSettings() const
    {
        if (!sceneGraph)
        {
            return types::AudioSettings::createDefault();
        }
        return sceneGraph->getAudioSettings();
    }

    bool ScenePersistenceService::setAudioSettings(const types::AudioSettings& settings)
    {
        if (!sceneGraph)
        {
            return false;
        }
        sceneGraph->setAudioSettings(settings);
        return true;
    }

    types::RenderSettings ScenePersistenceService::getRenderSettings() const
    {
        if (!sceneGraph)
        {
            return types::RenderSettings::createDefault();
        }
        return sceneGraph->getRenderSettings();
    }

    bool ScenePersistenceService::setRenderSettings(const types::RenderSettings& settings)
    {
        if (!sceneGraph)
        {
            return false;
        }
        sceneGraph->setRenderSettings(settings);
        return true;
    }
}
