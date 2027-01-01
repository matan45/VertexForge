#pragma once
#include "../EventTypes.hpp"
#include "../../data/EntityHandle.hpp"
#include <map>
#include <optional>
#include <string>

namespace events::scene {

    // ============================================
    // Scene Management Commands
    // ============================================

    struct NewSceneCommand : ICommand<bool> {
        std::string_view getName() const override { return "NewScene"; }
    };

    // False when a file could not be written. With a world open it writes the world too, unless told not to: the scene file
    // then holds what the sector files miss (VK-1950).
    struct SaveSceneCommand : ICommand<bool> {
        std::string filePath;
        bool withWorld = true;

        std::string_view getName() const override { return "SaveScene"; }
    };

    struct LoadSceneCommand : ICommand<bool> {
        std::string filePath;

        std::string_view getName() const override { return "LoadScene"; }
    };

    // VK-1687: what QueueStartupSceneCommand did with the current project's startup scene.
    struct StartupSceneResult {
        bool queued = false;    // a LoadSceneCommand for scenePath was accepted
        bool created = false;   // the file was missing and the editor built and saved it first
        std::string scenePath;  // <workingDirectory>/<startupScene>; empty when the project names none
        std::string warning;    // why the scene is not queued (or was not created); empty otherwise
    };

    // VK-1687: queues the current project's startup scene. When the file is missing and is a
    // .vfScene inside the project folder (outside .vertexforge), it is first built with newScene()
    // plus a "Sun" directional light and a primary "Main Camera", and saved in the current format.
    // Editor only (EditorHandler::loadProject, MCP project_open): the Runtime never creates scenes.
    // Never throws; an error is reported in `warning`.
    struct QueueStartupSceneCommand : ICommand<StartupSceneResult> {
        std::string_view getName() const override { return "QueueStartupScene"; }
    };

    struct CancelPendingSceneLoadsCommand : ICommand<void> {
        std::string_view getName() const override { return "CancelPendingSceneLoads"; }
    };

    // Play/Stop in-memory snapshot (Phase 3). On Play the editor captures the
    // pristine, possibly-unsaved scene into an in-memory snapshot; on Stop it
    // restores from that snapshot instead of re-reading the .vfScene from disk —
    // faster, and it preserves unsaved editor edits that a disk reload would drop.
    struct CaptureSceneSnapshotCommand : ICommand<bool> {
        std::string_view getName() const override { return "CaptureSceneSnapshot"; }
    };

    // Returns true if a snapshot was armed for restore; false if none was held, so
    // the caller can fall back to a disk reload instead of leaving the scene live.
    struct RestoreSceneSnapshotCommand : ICommand<bool> {
        std::string_view getName() const override { return "RestoreSceneSnapshot"; }
    };

    struct DiscardSceneSnapshotCommand : ICommand<void> {
        std::string_view getName() const override { return "DiscardSceneSnapshot"; }
    };

    struct SavePrefabCommand : ICommand<bool> {
        services::EntityHandle entity;
        std::string filePath;

        std::string_view getName() const override { return "SavePrefab"; }
    };

    struct LoadPrefabCommand : ICommand<std::optional<services::EntityHandle>> {
        std::string filePath;
        std::optional<services::EntityHandle> parent;  // nullopt = add to scene root

        std::string_view getName() const override { return "LoadPrefab"; }
    };

    // "Update Prefab": returns the source .vfPrefab an entity was instantiated from
    // (or saved as), or "" if the entity is not a prefab instance.
    struct GetPrefabSourcePathQuery : IQuery<std::string> {
        services::EntityHandle entity;

        std::string_view getName() const override { return "GetPrefabSourcePath"; }
    };

    // Editor copy/paste: serialize an entity subtree to prefab-format JSON text.
    // Returns an empty string for invalid entities or the scene root.
    struct CopyEntityToJsonQuery : IQuery<std::string> {
        services::EntityHandle entity;

        std::string_view getName() const override { return "CopyEntityToJson"; }
    };

    // Editor copy/paste: instantiate an entity subtree from prefab-format JSON text
    // (fresh UUIDs, assets acquired — same post-load path as prefab instantiation).
    struct InstantiateEntityFromJsonCommand : ICommand<std::optional<services::EntityHandle>> {
        std::string jsonText;
        std::optional<services::EntityHandle> parent;  // nullopt = add to scene root
        // VK-1963: the undo of a delete. The entities get their UUIDs back, unless a living one has it, so everything
        // that named one of them finds it again. Not for a paste: the original may be in an unloaded sector.
        bool restoresDeleted = false;

        std::string_view getName() const override { return "InstantiateEntityFromJson"; }
    };

    // The same for several subtrees, as one group (VK-1963): references between them point at the new entities. A text
    // that is no entity is logged and left out. Returns the new roots.
    struct InstantiateEntitiesFromJsonCommand : ICommand<std::vector<services::EntityHandle>> {
        std::vector<std::string> jsonTexts;
        std::optional<services::EntityHandle> parent;  // nullopt = add to scene root

        std::string_view getName() const override { return "InstantiateEntitiesFromJson"; }
    };

    // ============================================
    // Scene Queries
    // ============================================

    struct GetCurrentScenePathQuery : IQuery<std::string> {
        std::string_view getName() const override { return "GetCurrentScenePath"; }
    };

    // VK-1365: per-scene plugin enable overrides (plugin name -> enabled).
    // Only explicit overrides are present; unlisted plugins inherit the global
    // .vfplugin flag. Persisted in the scene's .vfSettings on SaveScene.
    struct GetScenePluginSettingsQuery : IQuery<std::map<std::string, bool>> {
        std::string_view getName() const override { return "GetScenePluginSettings"; }
    };

    struct SetScenePluginSettingsCommand : ICommand<bool> {
        std::map<std::string, bool> settings;

        std::string_view getName() const override { return "SetScenePluginSettings"; }
    };

    // ============================================
    // Scene Notifications
    // ============================================

    struct SceneLoadedNotification : INotification {
        std::string scenePath;

        std::string_view getName() const override { return "SceneLoaded"; }
    };

    struct SceneClearedNotification : INotification {
        std::string_view getName() const override { return "SceneCleared"; }
    };

    // VK-1597: published only on a SUCCESSFUL save. World Sector streaming needs it because an
    // always-loaded entity is persisted by the scene file, not by Save World - so this is the only
    // signal that tells the editor its "Save Scene still owed" warning can be cleared.
    struct SceneSavedNotification : INotification {
        std::string scenePath;

        std::string_view getName() const override { return "SceneSaved"; }
    };

    struct SceneLoadingStartedNotification : INotification {
        std::string scenePath;

        std::string_view getName() const override { return "SceneLoadingStarted"; }
    };

    struct SceneLoadingProgressUpdatedNotification : INotification {
        std::string currentEntityName;
        float progress;  // 0.0 - 1.0

        std::string_view getName() const override { return "SceneLoadingProgressUpdated"; }
    };

    struct SceneLoadingCompletedNotification : INotification {
        std::string scenePath;
        bool success;
        std::string errorMessage;  // Only set if success is false

        std::string_view getName() const override { return "SceneLoadingCompleted"; }
    };

    struct PrefabCreatedNotification : INotification {
        std::string filePath;
        services::EntityHandle sourceEntity;

        std::string_view getName() const override { return "PrefabCreated"; }
    };

    struct PrefabInstantiatedNotification : INotification {
        std::string filePath;
        services::EntityHandle rootEntity;

        std::string_view getName() const override { return "PrefabInstantiated"; }
    };

}
