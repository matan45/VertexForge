#include "SaveService.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "serialization/SceneSerialization.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/save/SaveEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/project/ProjectEvents.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/scripting/ScriptingEvents.hpp"
#include "../../providers/scripting/IScriptingProvider.hpp"
#include "print/Log.hpp"
#include "resource/AtomicFileWriter.hpp"
#include "resource/VFSHelpers.hpp"
#include "time/Timer.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <filesystem>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

namespace services
{
    using json = nlohmann::json;
    namespace fs = std::filesystem;

    namespace
    {
        // The shader clock starts at 0 in every process, so a slot holds how long an animation has run (VK-1932).
        json writeBillboardAges()
        {
            json ages = json::array();
            auto view = scene::EntityRegistry::getRegistry()
                            .view<const components::BillboardComponent, const components::UUIDComponent>();
            for (auto [entity, billboard, uuid] : view.each())
            {
                if (!billboard.animStartTime) continue;
                json age;
                age["entityUUID"] = uuid.id.getValue();
                // The start is a rounded float, so it can lie just after the double it came from.
                age["elapsed"] = std::max(0.0, engineTime::Timer::getShaderTime() - *billboard.animStartTime);
                ages.push_back(std::move(age));
            }
            return ages;
        }

        std::vector<std::pair<uint64_t, double>> readBillboardAges(const json& scriptStates)
        {
            std::vector<std::pair<uint64_t, double>> ages;
            const auto saved = scriptStates.find("billboards");
            if (saved == scriptStates.end() || !saved->is_array()) return ages;

            for (const json& age : *saved)
            {
                if (!age.is_object()) continue;
                const auto uuid = age.find("entityUUID");
                const auto elapsed = age.find("elapsed");
                if (uuid == age.end() || !uuid->is_number_unsigned() || elapsed == age.end() || !elapsed->is_number())
                    continue;
                const uint64_t id = uuid->get<uint64_t>();
                const double seconds = elapsed->get<double>();
                if (id == 0 || !std::isfinite(seconds) || seconds < 0.0) continue;
                ages.emplace_back(id, seconds);
            }
            return ages;
        }

        void applyBillboardAges(const std::vector<std::pair<uint64_t, double>>& ages)
        {
            auto& registry = scene::EntityRegistry::getRegistry();
            for (const auto& [uuid, elapsed] : ages)
            {
                const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
                if (!registry.valid(entity)) continue;
                if (auto* billboard = registry.try_get<components::BillboardComponent>(entity))
                {
                    billboard->animStartTime = static_cast<float>(engineTime::Timer::getShaderTime() - elapsed);
                }
            }
        }

        constexpr std::string_view dataFolderPrefix = "data";

        // "data" and a number: the name comes from a file and becomes part of a path.
        bool isDataFolderName(std::string_view name)
        {
            if (!name.starts_with(dataFolderPrefix)) return false;
            const std::string_view number = name.substr(dataFolderPrefix.size());
            return !number.empty() && std::ranges::all_of(number, [](char c) { return c >= '0' && c <= '9'; });
        }
    }

    SaveService::SaveService(std::shared_ptr<scene::SceneGraphSystem> sceneGraph,
                             IScriptingProvider* scriptingProvider,
                             std::filesystem::path stateFolder,
                             std::filesystem::path noProjectFolder)
        : sceneGraph(sceneGraph)
        , scriptingProvider(scriptingProvider)
        , stateFolder(std::move(stateFolder))
        , noProjectFolder(std::move(noProjectFolder))
    {
    }

    SaveService::~SaveService()
    {
        // The subscriptions unsubscribe themselves. The handlers capture `this`: unregister them, but only when this
        // instance registered them (the dispatcher keys handlers by type, and an instance that never registered must
        // not remove another one's).
        if (handlersRegistered)
        {
            auto& dispatcher = ::events::EventDispatcher::instance();
            dispatcher.unregisterCommandHandler<::events::save::CreateSaveSlotCommand>();
            dispatcher.unregisterCommandHandler<::events::save::SaveGameCommand>();
            dispatcher.unregisterCommandHandler<::events::save::LoadGameCommand>();
            dispatcher.unregisterCommandHandler<::events::save::DeleteSaveSlotCommand>();
            dispatcher.unregisterQueryHandler<::events::save::ListSaveSlotsQuery>();
            dispatcher.unregisterQueryHandler<::events::save::GetSaveMetadataQuery>();
        }
    }

    void SaveService::registerEventHandlers(::events::EventDispatcher& dispatcher)
    {
        dispatcher.registerCommandHandler<::events::save::CreateSaveSlotCommand>(
            [this](const ::events::save::CreateSaveSlotCommand& cmd)
            {
                return createSlot(cmd.slotName);
            });

        dispatcher.registerCommandHandler<::events::save::SaveGameCommand>(
            [this](const ::events::save::SaveGameCommand& cmd)
            {
                return saveGame(cmd.slotName);
            });

        dispatcher.registerCommandHandler<::events::save::LoadGameCommand>(
            [this](const ::events::save::LoadGameCommand& cmd)
            {
                return loadGame(cmd.slotName);
            });

        dispatcher.registerCommandHandler<::events::save::DeleteSaveSlotCommand>(
            [this](const ::events::save::DeleteSaveSlotCommand& cmd)
            {
                return deleteSlot(cmd.slotName);
            });

        dispatcher.registerQueryHandler<::events::save::ListSaveSlotsQuery>(
            [this](const ::events::save::ListSaveSlotsQuery&)
            {
                return listSlots();
            });

        dispatcher.registerQueryHandler<::events::save::GetSaveMetadataQuery>(
            [this](const ::events::save::GetSaveMetadataQuery& q)
            {
                return getMetadata(q.slotName);
            });

        handlersRegistered = true;
        subscribeToRestoreEvents(dispatcher);
    }

    void SaveService::subscribeToRestoreEvents(::events::EventDispatcher& dispatcher)
    {
        loadingStartedSubscription = ::events::ScopedSubscription(
            dispatcher.subscribe<::events::scene::SceneLoadingStartedNotification>(
                [this](const ::events::scene::SceneLoadingStartedNotification& n)
                {
                    onSceneLoadingStarted(n.scenePath);
                }));

        sceneClearedSubscription = ::events::ScopedSubscription(
            dispatcher.subscribe<::events::scene::SceneClearedNotification>(
                [this](const ::events::scene::SceneClearedNotification&)
                {
                    onSceneCleared();
                }));

        loadingCompletedSubscription = ::events::ScopedSubscription(
            dispatcher.subscribe<::events::scene::SceneLoadingCompletedNotification>(
                [this](const ::events::scene::SceneLoadingCompletedNotification& n)
                {
                    onSceneLoadingCompleted(n.scenePath, n.success);
                }));

        instanceCreatedSubscription = ::events::ScopedSubscription(
            dispatcher.subscribe<::events::scripting::ScriptInstanceCreatedNotification>(
                [this](const ::events::scripting::ScriptInstanceCreatedNotification& n)
                {
                    onScriptInstanceCreated(n.instanceId, n.entityUUID, n.className);
                }));

        modeChangedSubscription = ::events::ScopedSubscription(
            dispatcher.subscribe<::events::editor::EditorModeChangedNotification>(
                [this](const ::events::editor::EditorModeChangedNotification& n)
                {
                    if (n.previousMode == EditorMode::Play && n.currentMode != EditorMode::Play)
                    {
                        onPlayModeEnded();
                    }
                }));
    }

    bool SaveService::isValidSlotName(const std::string& slotName)
    {
        if (slotName.empty()) return false;
        if (slotName.find("..") != std::string::npos) return false;
        if (slotName.find('/') != std::string::npos) return false;
        if (slotName.find('\\') != std::string::npos) return false;
        if (slotName.find(':') != std::string::npos) return false;
        return true;
    }

    bool SaveService::createSlot(const std::string& slotName)
    {
        if (!isValidSlotName(slotName))
        {
            vfLogError("[SaveService] Invalid slot name: '{}'", slotName);
            return false;
        }

        std::string slotDir = getSlotDirectory(slotName);
        try
        {
            fs::create_directories(slotDir);
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("[SaveService] Failed to create save slot '{}': {}", slotName, e.what());
            return false;
        }
    }

    bool SaveService::saveGame(const std::string& slotName)
    {
        if (!isValidSlotName(slotName))
        {
            vfLogError("[SaveService] Invalid slot name: '{}'", slotName);
            return false;
        }

        if (!sceneGraph || !scriptingProvider)
        {
            vfLogError("[SaveService] Cannot save: missing sceneGraph or scriptingProvider");
            return false;
        }

        ::events::save::SaveGameCompletedNotification notif;
        notif.slotName = slotName;
        notif.success = writeSave(slotName, notif.errorMessage);
        if (notif.success)
        {
            vfLogInfo("[SaveService] Game saved to slot '{}'", slotName);
        }
        else
        {
            vfLogError("[SaveService] Game not saved to slot '{}': {}", slotName, notif.errorMessage);
        }
        ::events::EventDispatcher::instance().publish(notif);
        return notif.success;
    }

    bool SaveService::writeSave(const std::string& slotName, std::string& error)
    {
        const std::string slotDir = getSlotDirectory(slotName);
        std::error_code folderError;
        std::string dataFolder;
        for (int number = 1; dataFolder.empty(); ++number)
        {
            std::string name = std::string(dataFolderPrefix) + std::to_string(number);
            if (fs::create_directories(slotDir + "/" + name, folderError))
            {
                dataFolder = std::move(name);
            }
            else if (folderError)
            {
                error = "the folder " + slotDir + "/" + name + " could not be created: " + folderError.message();
                return false;
            }
        }

        const std::string dataDir = slotDir + "/" + dataFolder;
        bool saved = serialization::SceneSerialization::saveScene(*sceneGraph, dataDir + "/scene.vfScene");
        if (!saved)
        {
            error = "the scene could not be written (the log says why)";
        }
        saved = saved && saveScriptStates(dataDir, error) && commitMetadata(slotDir, slotName, dataFolder, error);
        if (!saved)
        {
            fs::remove_all(dataDir, folderError);
            return false;
        }

        removeOldData(slotDir, dataFolder);
        return true;
    }

    void SaveService::removeOldData(const std::string& slotDir, const std::string& dataFolder) const
    {
        std::vector<fs::path> old;
        try
        {
            for (const auto& entry : fs::directory_iterator(slotDir))
            {
                const std::string name = entry.path().filename().string();
                if (name != dataFolder && isDataFolderName(name) && entry.is_directory())
                {
                    old.push_back(entry.path());
                }
            }
        }
        catch (const std::exception& e)
        {
            vfLogWarning("[SaveService] Old save data in {} was not looked for: {}", slotDir, e.what());
        }

        const bool sceneStillNeeded = pendingRestore && (pendingRestore->phase == PendingRestore::Phase::Queued ||
                                                         pendingRestore->phase == PendingRestore::Phase::Loading);
        for (const fs::path& folder : old)
        {
            // The folder of the load, also when the slot is spelled with other capitals now. Kept when that is unknown.
            std::error_code unknown;
            if (sceneStillNeeded &&
                (fs::equivalent(fs::path(pendingRestore->scenePath).parent_path(), folder, unknown) || unknown))
            {
                continue;
            }
            // What cannot be removed now goes with the next save.
            std::error_code ignored;
            fs::remove_all(folder, ignored);
        }
    }

    bool SaveService::loadGame(const std::string& slotName)
    {
        if (!isValidSlotName(slotName))
        {
            vfLogError("[SaveService] Invalid slot name: '{}'", slotName);
            return false;
        }

        const std::string slotDir = getSlotDirectory(slotName);
        std::string error;
        const std::optional<std::string> dataFolder = currentDataFolder(slotDir, error);
        if (!dataFolder)
        {
            vfLogError("[SaveService] Save slot '{}' cannot be loaded: {}", slotName, error);
            return false;
        }

        const std::string dataDir = slotDir + "/" + *dataFolder;
        const std::string scenePath = dataDir + "/scene.vfScene";
        std::error_code existsError;
        if (!fs::exists(scenePath, existsError))
        {
            vfLogError("[SaveService] Save slot '{}' cannot be loaded: {} is missing", slotName, scenePath);
            return false;
        }

        // Read the saved script states first: an unreadable scripts.json refuses the load before the current scene
        // is replaced.
        PendingRestore restore;
        restore.slotName = slotName;
        restore.scenePath = scenePath;
        if (!readScriptStates(dataDir, restore))
        {
            return false;
        }

        // A load still in flight is replaced by this one; leftovers of a finished one are dropped.
        if (pendingRestore && pendingRestore->phase != PendingRestore::Phase::Live)
        {
            failPendingRestore("replaced by loading slot '" + slotName + "'");
        }
        passCompletedSubscription.unsubscribe();
        pendingRestore = std::move(restore);

        // Deferred: the scene loads over the next frames (SceneLoadingStarted is published from inside this call,
        // for this scene's path).
        ::events::scene::LoadSceneCommand loadCmd;
        loadCmd.filePath = scenePath;
        bool accepted = false;
        try
        {
            accepted = ::events::EventDispatcher::instance().execute(loadCmd);
        }
        catch (...)
        {
            pendingRestore.reset();
            throw;
        }
        if (!accepted)
        {
            pendingRestore.reset();
            vfLogError("[SaveService] The scene of save slot '{}' could not be queued for loading", slotName);
            return false;
        }
        return true;
    }

    void SaveService::onSceneLoadingStarted(const std::string& scenePath)
    {
        if (!pendingRestore)
        {
            return;
        }
        switch (pendingRestore->phase)
        {
        case PendingRestore::Phase::Queued:
        case PendingRestore::Phase::Loading:
            if (scenePath != pendingRestore->scenePath)
            {
                failPendingRestore("another scene load ('" + scenePath + "') replaced it");
            }
            break;
        case PendingRestore::Phase::AwaitingScripts:
            // A new load before the script pass: report what was applied so far.
            finishPendingRestore(false);
            break;
        case PendingRestore::Phase::Live:
            pendingRestore.reset();
            break;
        }
    }

    void SaveService::onSceneCleared()
    {
        if (!pendingRestore)
        {
            return;
        }
        switch (pendingRestore->phase)
        {
        case PendingRestore::Phase::Queued:
            // The slot's load cleared the old scene: from here on, a new instance belongs to the slot's scene (an old
            // instance created before the clear would carry the same entity UUIDs).
            pendingRestore->phase = PendingRestore::Phase::Loading;
            break;
        case PendingRestore::Phase::Loading:
            break;
        case PendingRestore::Phase::AwaitingScripts:
            finishPendingRestore(false);
            break;
        case PendingRestore::Phase::Live:
            pendingRestore.reset();
            break;
        }
    }

    void SaveService::onSceneLoadingCompleted(const std::string& scenePath, bool success)
    {
        if (!pendingRestore || scenePath != pendingRestore->scenePath)
        {
            return;
        }
        const PendingRestore::Phase phase = pendingRestore->phase;
        if (phase != PendingRestore::Phase::Queued && phase != PendingRestore::Phase::Loading)
        {
            return;
        }
        if (!success)
        {
            failPendingRestore("the slot's scene could not be loaded");
            return;
        }

        applyBillboardAges(pendingRestore->billboardAges);

        pendingRestore->phase = PendingRestore::Phase::AwaitingScripts;
        passCompletedSubscription = ::events::ScopedSubscription(
            ::events::EventDispatcher::instance().subscribe<::events::scripting::ScriptUpdatePassCompletedNotification>(
                [this](const ::events::scripting::ScriptUpdatePassCompletedNotification&)
                {
                    if (pendingRestore && pendingRestore->phase == PendingRestore::Phase::AwaitingScripts)
                    {
                        finishPendingRestore(true);
                    }
                }));
    }

    void SaveService::onScriptInstanceCreated(uint64_t instanceId, uint64_t entityUUID, const std::string& className)
    {
        if (!pendingRestore || pendingRestore->phase == PendingRestore::Phase::Queued || !scriptingProvider)
        {
            return;
        }

        auto& states = pendingRestore->states;
        const auto it = states.find({entityUUID, className});
        if (it == states.end())
        {
            return;
        }

        const std::string state = std::move(it->second.front());
        it->second.pop_front();
        if (it->second.empty())
        {
            states.erase(it);
        }

        if (scriptingProvider->setInstanceState(instanceId, state))
        {
            ++pendingRestore->appliedCount;
        }
        else
        {
            vfLogWarning("[SaveService] Slot '{}': the saved state of {} could not be applied", pendingRestore->slotName,
                         className);
        }

        if (pendingRestore->phase == PendingRestore::Phase::Live && states.empty())
        {
            pendingRestore.reset();
        }
    }

    void SaveService::onPlayModeEnded()
    {
        if (!pendingRestore)
        {
            return;
        }
        if (pendingRestore->phase == PendingRestore::Phase::Live)
        {
            pendingRestore.reset();
            return;
        }
        failPendingRestore("Play mode ended before the load finished");
    }

    void SaveService::failPendingRestore(const std::string& reason)
    {
        if (!pendingRestore)
        {
            return;
        }
        const bool reported = pendingRestore->phase == PendingRestore::Phase::Live;
        ::events::save::LoadGameCompletedNotification notif;
        notif.slotName = pendingRestore->slotName;
        notif.success = false;
        notif.errorMessage = reason;

        passCompletedSubscription.unsubscribe();
        pendingRestore.reset();

        if (!reported)
        {
            vfLogError("[SaveService] Loading slot '{}' failed: {}", notif.slotName, reason);
            ::events::EventDispatcher::instance().publish(notif);
        }
    }

    void SaveService::finishPendingRestore(bool keepLeftovers)
    {
        if (!pendingRestore)
        {
            return;
        }

        std::size_t leftover = 0;
        for (const auto& [key, states] : pendingRestore->states)
        {
            leftover += states.size();
        }
        const std::size_t saved = pendingRestore->savedCount;
        const std::size_t applied = pendingRestore->appliedCount;

        ::events::save::LoadGameCompletedNotification notif;
        notif.slotName = pendingRestore->slotName;
        notif.success = saved == 0 || applied > 0;
        if (!notif.success)
        {
            notif.errorMessage = "none of the " + std::to_string(saved) +
                                 " saved script states matched a script in the loaded scene";
        }

        passCompletedSubscription.unsubscribe();
        if (keepLeftovers && leftover > 0)
        {
            pendingRestore->phase = PendingRestore::Phase::Live;
        }
        else
        {
            pendingRestore.reset();
        }

        if (!notif.success)
        {
            vfLogError("[SaveService] Loading slot '{}' failed: {}", notif.slotName, notif.errorMessage);
        }
        else
        {
            if (leftover > 0)
            {
                vfLogWarning("[SaveService] Slot '{}': {} of {} saved script states matched no script yet{}",
                             notif.slotName, leftover, saved,
                             keepLeftovers ? " (they go to matching scripts that start later in this scene)" : "");
            }
            vfLogInfo("[SaveService] Game loaded from slot '{}'", notif.slotName);
        }
        // Last: a subscriber may start another load.
        ::events::EventDispatcher::instance().publish(notif);
    }

    bool SaveService::deleteSlot(const std::string& slotName)
    {
        if (!isValidSlotName(slotName))
        {
            vfLogError("[SaveService] Invalid slot name: '{}'", slotName);
            return false;
        }

        std::string slotDir = getSlotDirectory(slotName);
        try
        {
            if (fs::exists(slotDir))
            {
                fs::remove_all(slotDir);
            }
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("[SaveService] Failed to delete save slot '{}': {}", slotName, e.what());
            return false;
        }
    }

    std::vector<std::string> SaveService::listSlots() const
    {
        std::vector<std::string> slots;
        std::string savesDir = getSavesDirectory();

        if (!fs::exists(savesDir)) return slots;

        try
        {
            for (const auto& entry : fs::directory_iterator(savesDir))
            {
                if (entry.is_directory())
                {
                    slots.push_back(entry.path().filename().string());
                }
            }
        }
        catch (const std::exception& e)
        {
            vfLogError("[SaveService] Failed to list save slots: {}", e.what());
        }

        return slots;
    }

    SaveSlotMetadata SaveService::getMetadata(const std::string& slotName) const
    {
        SaveSlotMetadata metadata;
        metadata.slotName = slotName;

        if (!isValidSlotName(slotName)) return metadata;

        std::string metaPath = getSlotDirectory(slotName) + "/metadata.json";
        if (!fs::exists(metaPath)) return metadata;

        try
        {
            json j = resource::readJsonFile(metaPath);

            if (j.contains("timestamp")) metadata.timestamp = j["timestamp"].get<std::string>();
            if (j.contains("playtimeSeconds")) metadata.playtimeSeconds = j["playtimeSeconds"].get<float>();
            if (j.contains("customData")) metadata.customData = j["customData"].get<std::string>();
        }
        catch (const std::exception& e)
        {
            vfLogWarning("[SaveService] Failed to read metadata for slot '{}': {}", slotName, e.what());
        }

        return metadata;
    }

    std::string SaveService::getSavesDirectory() const
    {
        // VK-1726: an absolute state folder (the Runtime's) holds the saves whether a project is open or not.
        if (stateFolder.is_absolute())
        {
            return (stateFolder / "saves").string();
        }

        auto& dispatcher = ::events::EventDispatcher::instance();
        ::events::project::GetProjectPathQuery pathQuery;
        auto projectPath = dispatcher.query(pathQuery);

        if (projectPath.has_value() && !projectPath->empty())
        {
            // The query answers the .vfproj FILE path (as AssetDatabase reads it): saves/ lives in
            // its folder, under stateFolder.
            fs::path folder = fs::path(*projectPath).parent_path();
            if (!stateFolder.empty())
            {
                folder /= stateFolder;
            }
            return (folder / "saves").string();
        }
        // No project: the per-user folder an installed editor gave (VK-1732), else the working directory's.
        if (!noProjectFolder.empty())
        {
            return noProjectFolder.string();
        }
        return "saves";
    }

    std::string SaveService::getSlotDirectory(const std::string& slotName) const
    {
        return getSavesDirectory() + "/" + slotName;
    }

    bool SaveService::saveScriptStates(const std::string& dataDir, std::string& error)
    {
        try
        {
            json scriptStates;
            scriptStates["version"] = 1;
            json instancesArray = json::array();

            auto allIds = scriptingProvider->getAllInstanceIds();
            auto& registry = scene::EntityRegistry::getRegistry();

            for (uint64_t instanceId : allIds)
            {
                if (!scriptingProvider->isSaveableInstance(instanceId))
                    continue;

                auto entityHandle = scriptingProvider->getInstanceEntity(instanceId);
                std::string className = scriptingProvider->getInstanceClassName(instanceId);
                std::string scriptPath = scriptingProvider->getInstanceScriptPath(instanceId);
                std::string state = scriptingProvider->getInstanceState(instanceId);

                // Get entity UUID for stable matching on load
                uint64_t entityUUID = 0;
                if (entityHandle.isValid() && internal::isValidHandle(entityHandle, registry))
                {
                    auto entity = internal::fromHandle(entityHandle);
                    if (registry.all_of<components::UUIDComponent>(entity))
                    {
                        entityUUID = registry.get<components::UUIDComponent>(entity).id.getValue();
                    }
                }

                json instance;
                instance["entityUUID"] = entityUUID;
                instance["className"] = className;
                instance["scriptPath"] = scriptPath;
                instance["state"] = state;
                instancesArray.push_back(instance);
            }

            scriptStates["instances"] = instancesArray;
            scriptStates["billboards"] = writeBillboardAges();

            return ::resource::writeTextFileAtomically(dataDir + "/scripts.json", scriptStates.dump(2), error);
        }
        catch (const std::exception& e)
        {
            error = std::string("the script states could not be collected: ") + e.what();
            return false;
        }
    }

    bool SaveService::readScriptStates(const std::string& dataDir, PendingRestore& restore)
    {
        const std::string scriptsPath = dataDir + "/scripts.json";
        try
        {
            json scriptStates = resource::readJsonFile(scriptsPath);

            if (!scriptStates.is_object())
            {
                vfLogError("[SaveService] Save slot '{}' has an unreadable {}: it holds no JSON object", restore.slotName,
                           scriptsPath);
                return false;
            }
            restore.billboardAges = readBillboardAges(scriptStates);

            if (!scriptStates.contains("instances") || !scriptStates["instances"].is_array())
            {
                return true;
            }

            for (const auto& savedInstance : scriptStates["instances"])
            {
                if (!savedInstance.is_object()) continue;

                uint64_t savedUUID = savedInstance.value("entityUUID", uint64_t(0));
                std::string savedClassName = savedInstance.value("className", "");
                std::string savedState = savedInstance.value("state", "{}");

                if (savedClassName.empty() || savedUUID == 0) continue;

                restore.states[{savedUUID, std::move(savedClassName)}].push_back(std::move(savedState));
                ++restore.savedCount;
            }

            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("[SaveService] Save slot '{}' has an unreadable {}: {}", restore.slotName, scriptsPath, e.what());
            return false;
        }
    }

    std::optional<std::string> SaveService::currentDataFolder(const std::string& slotDir, std::string& error)
    {
        const std::string metaPath = slotDir + "/metadata.json";
        std::error_code existsError;
        if (!fs::exists(metaPath, existsError))
        {
            error = "it holds no complete save";
            return std::nullopt;
        }

        try
        {
            const json metadata = resource::readJsonFile(metaPath);
            const auto data = metadata.find("data");
            if (metadata.is_object() && data == metadata.end())
            {
                error = "an older version of the game saved it, and this version cannot read that save. Save the game "
                        "into the slot again";
                return std::nullopt;
            }
            if (metadata.is_object() && data->is_string() && isDataFolderName(data->get_ref<const std::string&>()))
            {
                return data->get<std::string>();
            }
            error = metaPath + " names no data folder";
        }
        catch (const std::exception& e)
        {
            error = metaPath + " could not be read: " + e.what();
        }
        return std::nullopt;
    }

    bool SaveService::commitMetadata(const std::string& slotDir, const std::string& slotName,
                                     const std::string& dataFolder, std::string& error)
    {
        try
        {
            auto now = std::chrono::system_clock::now();
            auto timeT = std::chrono::system_clock::to_time_t(now);
            std::tm tm{};
            localtime_s(&tm, &timeT); // Windows-only; use localtime_r on POSIX

            std::ostringstream oss;
            oss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S");

            json metadata;
            metadata["slotName"] = slotName;
            metadata["timestamp"] = oss.str();
            metadata["playtimeSeconds"] = 0.0f;
            metadata["data"] = dataFolder;
            return ::resource::writeTextFileAtomically(slotDir + "/metadata.json", metadata.dump(2), error);
        }
        catch (const std::exception& e)
        {
            error = std::string("metadata.json could not be written: ") + e.what();
            return false;
        }
    }
}
