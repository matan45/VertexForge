#include "SceneSerialization.hpp"
#include "BinarySceneSerialization.hpp"
#include "../print/Log.hpp"
#include "JsonConverters.hpp"
#include "../scene/EntityReference.hpp"
#include "../scene/SceneGraphSystem.hpp"
#include "../components/Components.hpp"
#include "../resource/AtomicFileWriter.hpp"
#include "../threading/JobSystem.hpp"
#include "SerializationFileAccess.hpp"
#include <algorithm>

namespace serialization
{
    namespace
    {
        // Below an entity, but no content of the scene: list-view items (rebuilt from the item template on load, so
        // baking them would duplicate items), the prefab or UI layer that an editor window has open (VK-1435), and HLOD
        // proxies. A proxy came back from a scene file as an ordinary mesh that nobody removed (VK-1950).
        bool isEngineMade(const scene::Entity& child)
        {
            return child.hasComponent<components::UIListItemComponent>() ||
                   child.hasComponent<components::UIPreviewTagComponent>() ||
                   child.hasComponent<components::PreviewSandboxTagComponent>() ||
                   child.hasComponent<components::HLODProxyComponent>();
        }

        void addCopy(LoadedCopies& copies, scene::Entity& entity, const json& entityJson)
        {
            copies.created.push_back(entity.getHandle());
            const auto uuidJson = entityJson.find("uuid");
            if (uuidJson == entityJson.end() || !uuidJson->is_number_unsigned())
                return;
            const uint64_t uuid = uuidJson->get<uint64_t>();
            if (uuid == 0)
                return;
            copies.byFileUUID.emplace(uuid, entity.getHandle());
            if (copies.takeFreeUUIDs && scene::entityWithUUID(scene::EntityRegistry::getRegistry(), uuid) == entt::null)
                entity.addOrReplaceComponent<components::UUIDComponent>(uuid);
        }
    }

    json SceneSerialization::serializeEntity(scene::Entity& entity)
    {
        return serializeEntityImpl(entity, false, {});
    }

    json SceneSerialization::serializeEntityImpl(scene::Entity& entity, bool parallelChildren,
                                                 std::string_view sourceFilename,
                                                 const std::unordered_set<uint64_t>& leftOutChildren)
    {
        json entityJson;

        entityJson["uuid"] = entity.getUUID().getValue();
        entityJson["name"] = entity.getName();

        if (entity.hasComponent<components::NameComponent>())
        {
            entityJson["isActive"] = entity.getComponent<components::NameComponent>().isActive;
        }

        if (entity.hasComponent<components::TransformComponent>())
        {
            entityJson["transform"] = serializeTransform(entity.getComponent<components::TransformComponent>());
        }

        entityJson["components"] = serializeEntityComponents(entity, sourceFilename);

        auto children = entity.getChildren();
        json childrenJson = json::array();
        const auto isLeftOut = [&leftOutChildren](const scene::Entity& child)
        {
            return isEngineMade(child) ||
                   (!leftOutChildren.empty() && leftOutChildren.contains(child.getUUID().getValue()));
        };

        if (parallelChildren && children.size() > 1)
        {
            // Each child subtree is disjoint and serialization is read-only (no structural
            // registry mutation). Serialize subtrees concurrently and collect in child order
            // so the result is byte-identical to the serial path. Subtrees are serialized
            // serially inside each job (no nested submission -> no worker-thread deadlock).
            std::vector<std::future<json>> futures;
            futures.reserve(children.size());
            for (auto& child : children)
            {
                if (isLeftOut(child))
                    continue;
                futures.push_back(threading::JobSystem::instance().submit(
                    [child, sourceFilename]() mutable -> json {
                        return serializeEntityImpl(child, false, sourceFilename);
                    },
                    threading::JobPriority::NORMAL));
            }
            for (auto& f : futures)
                childrenJson.push_back(f.get());
        }
        else
        {
            for (auto& child : children)
            {
                if (isLeftOut(child))
                    continue;
                childrenJson.push_back(serializeEntityImpl(child, false, sourceFilename));
            }
        }

        entityJson["children"] = childrenJson;

        return entityJson;
    }

    void SceneSerialization::deserializeChildren(const json& childrenJson, scene::Entity& parent,
                                                 DeserializeEntityContext& ctx)
    {
        for (const auto& childJson : childrenJson)
        {
            if (!childJson.is_object())
            {
                vfLogWarning("Skipping invalid child entry in scene file (not an object)");
                continue;
            }

            std::string childName = childJson.value("name", "Unnamed");

            scene::Entity child(childName);

            if (!child.isValid())
            {
                vfLogError("Failed to create child entity '{}' during scene load", childName);
                continue;
            }

            if (ctx.copies)
            {
                addCopy(*ctx.copies, child, childJson);
            }
            else if (childJson.contains("uuid") && childJson["uuid"].is_number_unsigned())
            {
                uint64_t uuidValue = childJson["uuid"].get<uint64_t>();
                child.addOrReplaceComponent<components::UUIDComponent>(uuidValue);
            }

            ctx.sceneGraph.addChild(parent, child);

            DeserializeEntityContext childCtx{ctx.sceneGraph, false, ctx.progressCallback, ctx.entitiesLoaded,
                                              ctx.totalEntities, ctx.sourceFilename, ctx.copies};
            deserializeEntity(childJson, child, childCtx);
        }
    }

    void SceneSerialization::deserializeAdditive(const json& rootJson, scene::SceneGraphSystem& sceneGraph,
                                                 scene::Entity& container, std::string_view filename,
                                                 SceneLoadProgressCallback progressCallback)
    {
        LoadedCopies copies;
        copies.takeFreeUUIDs = !scene::hasWorld(scene::EntityRegistry::getRegistry());
        if (rootJson.contains("children") && rootJson["children"].is_array())
        {
            size_t entitiesLoaded = 0;
            DeserializeEntityContext ctx{sceneGraph, false, std::move(progressCallback), entitiesLoaded,
                                         countEntities(rootJson) - 1, filename, &copies};
            deserializeChildren(rootJson["children"], container, ctx);
        }

        // The settings of the file belong to the main scene. The components of its root (IBL, camera) do not.
        if (rootJson.contains("components"))
            deserializeEntityComponents(rootJson["components"], container, filename);

        addCopy(copies, container, rootJson);
        scene::relinkCopies(scene::EntityRegistry::getRegistry(), copies.created, copies.byFileUUID);
        resolveRenderTextureSourceNames();
    }

    void SceneSerialization::deserializeEntitySelf(const json& entityJson, scene::Entity& entity,
                                                   DeserializeEntityContext& ctx)
    {
        std::string entityName = "Unnamed";
        if (entityJson.contains("name"))
        {
            entityName = entityJson["name"].get<std::string>();
            entity.setName(entityName);
        }

        if (entityJson.contains("isActive") && entityJson["isActive"].is_boolean())
        {
            if (entity.hasComponent<components::NameComponent>())
            {
                entity.getComponent<components::NameComponent>().isActive = entityJson["isActive"].get<bool>();
            }
        }

        if (ctx.progressCallback)
        {
            ctx.progressCallback(entityName, ctx.entitiesLoaded, ctx.totalEntities);
        }
        ++ctx.entitiesLoaded;

        if (ctx.isRoot && entityJson.contains("uuid"))
        {
            uint64_t uuidValue = entityJson["uuid"].get<uint64_t>();
            entity.addOrReplaceComponent<components::UUIDComponent>(uuidValue);
        }

        if (entityJson.contains("transform"))
        {
            auto& transform = entity.getComponent<components::TransformComponent>();
            deserializeTransform(entityJson["transform"], transform);
        }

        if (entityJson.contains("components"))
        {
            deserializeEntityComponents(entityJson["components"], entity, ctx.sourceFilename);
        }
    }

    void SceneSerialization::deserializeEntity(const json& entityJson, scene::Entity& entity,
                                               DeserializeEntityContext& ctx)
    {
        deserializeEntitySelf(entityJson, entity, ctx);

        if (entityJson.contains("children") && entityJson["children"].is_array())
        {
            deserializeChildren(entityJson["children"], entity, ctx);
        }
    }

    scene::SceneGraphSystem SceneSerialization::loadScene(std::string_view filename)
    {
        scene::SceneGraphSystem sceneGraph;
        loadSceneInto(filename, sceneGraph);
        return sceneGraph;
    }

    size_t SceneSerialization::countEntities(const json& entityJson)
    {
        size_t count = 1;
        if (entityJson.contains("children") && entityJson["children"].is_array())
        {
            for (const auto& child : entityJson["children"])
            {
                count += countEntities(child);
            }
        }
        return count;
    }

    bool SceneSerialization::loadSceneInto(std::string_view filename, scene::SceneGraphSystem& sceneGraph,
                                           SceneLoadProgressCallback progressCallback)
    {
        // Auto-detect binary scene format
        auto rawData = readSerializationFileBytes(std::string(filename));
        if (BinarySceneSerialization::isBinaryScene(rawData))
        {
            return BinarySceneSerialization::loadBinarySceneInto(rawData, sceneGraph, filename, progressCallback);
        }

        json sceneJson;
        json settingsJson;

        try
        {
            if (!rawData.empty())
            {
                sceneJson = json::parse(rawData.begin(), rawData.end());
            }

            if (sceneJson.is_null())
            {
                vfLogError("Failed to open file for reading: {}", filename);
                return false;
            }

            if (!sceneJson.is_object())
            {
                vfLogError("Invalid scene file: root is not a JSON object");
                return false;
            }

            if (!sceneJson.contains("root") || !sceneJson["root"].is_object())
            {
                vfLogError("Invalid scene file: missing or invalid 'root' object");
                return false;
            }

            if (!readLinkedSceneSettings(sceneJson, filename, settingsJson))
            {
                return false;
            }
        }
        catch (const json::parse_error& e)
        {
            vfLogError("JSON parse error while loading scene: {}", e.what());
            return false;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to read scene file: {}", e.what());
            return false;
        }

        try
        {
            size_t totalEntities = countEntities(sceneJson["root"]);
            size_t entitiesLoaded = 0;

            sceneGraph.clearScene();
            if (!deserializeSceneSettings(settingsJson, sceneGraph))
            {
                vfLogError("Failed to deserialize linked scene settings: {}", filename);
                sceneGraph.clearScene();
                return false;
            }

            scene::Entity& root = sceneGraph.GetRoot();
            DeserializeEntityContext ctx{sceneGraph, true, progressCallback, entitiesLoaded,
                                         totalEntities, filename};
            deserializeEntity(sceneJson["root"], root, ctx);

            resolveRenderTextureSourceNames();

            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to deserialize scene: {}", e.what());
            sceneGraph.clearScene();
            return false;
        }
    }

    namespace
    {
        // Enqueue an entity's children in reverse so the work stack pops them in
        // original array order -> identical DFS pre-order to the recursive loader.
        void pushChildrenReversed(IncrementalLoadState& state, const scene::Entity& parent,
                                  const json& parentJson)
        {
            if (!parentJson.contains("children") || !parentJson["children"].is_array())
            {
                return;
            }
            const json& children = parentJson["children"];
            for (auto it = children.rbegin(); it != children.rend(); ++it)
            {
                state.stack.push_back(IncrementalLoadState::WorkItem{parent, &(*it)});
            }
        }
    }

    bool SceneSerialization::beginIncrementalLoad(std::string_view filename,
                                                  scene::SceneGraphSystem& sceneGraph,
                                                  SceneLoadProgressCallback progressCallback,
                                                  IncrementalLoadState& state)
    {
        state = IncrementalLoadState{};
        state.sceneGraph = &sceneGraph;
        state.progressCallback = progressCallback;
        state.sourceFilename = filename;

        auto rawData = readSerializationFileBytes(std::string(filename));

        json settingsJson;
        try
        {
            // VK-1538: a binary scene decodes to the same snapshot DOM, then runs
            // the identical DFS-stack path below — so binary scenes are now
            // frame-budgeted too (the monolithic msgpack decode still happens up
            // front, exactly as json::parse does for the text path).
            if (BinarySceneSerialization::isBinaryScene(rawData))
            {
                state.sceneJson = BinarySceneSerialization::decodePayload(rawData);
            }
            else if (!rawData.empty())
            {
                state.sceneJson = json::parse(rawData.begin(), rawData.end());
            }

            if (state.sceneJson.is_null() || !state.sceneJson.is_object() ||
                !state.sceneJson.contains("root") || !state.sceneJson["root"].is_object())
            {
                vfLogError("Invalid scene file (incremental load): {}", filename);
                state.finished = true;
                return false;
            }

            if (!readLinkedSceneSettings(state.sceneJson, filename, settingsJson))
            {
                state.finished = true;
                return false;
            }
        }
        catch (const std::exception& e)
        {
            vfLogError("JSON parse error during incremental scene load: {}", e.what());
            state.finished = true;
            return false;
        }

        try
        {
            state.totalEntities = countEntities(state.sceneJson["root"]);

            sceneGraph.clearScene();
            if (!deserializeSceneSettings(settingsJson, sceneGraph))
            {
                vfLogError("Failed to deserialize linked scene settings (incremental): {}", filename);
                sceneGraph.clearScene();
                state.finished = true;
                return false;
            }

            const json& rootJson = state.sceneJson["root"];
            scene::Entity& root = sceneGraph.GetRoot();
            DeserializeEntityContext ctx{sceneGraph, true, progressCallback,
                                         state.entitiesLoaded, state.totalEntities,
                                         state.sourceFilename};
            deserializeEntitySelf(rootJson, root, ctx);

            pushChildrenReversed(state, root, rootJson);

            if (state.stack.empty())
            {
                resolveRenderTextureSourceNames();
                state.finished = true;
                state.success = true;
                return false;
            }
            return true; // stepping required
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to begin incremental scene load: {}", e.what());
            sceneGraph.clearScene();
            state.finished = true;
            return false;
        }
    }

    bool SceneSerialization::stepIncrementalLoad(IncrementalLoadState& state, int maxEntitiesPerFrame)
    {
        if (state.finished || !state.sceneGraph)
        {
            return false;
        }

        const int budget = maxEntitiesPerFrame > 0 ? maxEntitiesPerFrame : 1;
        int processed = 0;

        try
        {
            while (!state.stack.empty() && processed < budget)
            {
                IncrementalLoadState::WorkItem item = state.stack.back();
                state.stack.pop_back();

                const json& childJson = *item.childJson;
                if (!childJson.is_object())
                {
                    vfLogWarning("Skipping invalid child entry in scene file (not an object)");
                    continue;
                }

                std::string childName = childJson.value("name", "Unnamed");
                scene::Entity child(childName);
                if (!child.isValid())
                {
                    vfLogError("Failed to create child entity '{}' during incremental scene load", childName);
                    continue;
                }

                if (childJson.contains("uuid") && childJson["uuid"].is_number_unsigned())
                {
                    uint64_t uuidValue = childJson["uuid"].get<uint64_t>();
                    child.addOrReplaceComponent<components::UUIDComponent>(uuidValue);
                }

                scene::Entity parent = item.parent;
                state.sceneGraph->addChild(parent, child);

                DeserializeEntityContext ctx{*state.sceneGraph, false, state.progressCallback,
                                             state.entitiesLoaded, state.totalEntities,
                                             state.sourceFilename};
                deserializeEntitySelf(childJson, child, ctx);

                pushChildrenReversed(state, child, childJson);

                ++processed;
            }
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed during incremental scene load step: {}", e.what());
            state.stack.clear();
            state.sceneGraph->clearScene();
            state.finished = true;
            state.success = false;
            return false;
        }

        if (state.stack.empty())
        {
            resolveRenderTextureSourceNames();
            state.finished = true;
            state.success = true;
            return false;
        }
        return true;
    }

    bool SceneSerialization::loadSceneAdditive(std::string_view filename, scene::SceneGraphSystem& sceneGraph,
                                              scene::Entity& containerParent,
                                              SceneLoadProgressCallback progressCallback)
    {
        // Auto-detect binary scene format
        auto rawData = readSerializationFileBytes(std::string(filename));
        if (BinarySceneSerialization::isBinaryScene(rawData))
        {
            return BinarySceneSerialization::loadBinarySceneAdditive(rawData, sceneGraph, containerParent,
                                                                    filename, progressCallback);
        }

        json sceneJson;

        try
        {
            if (!rawData.empty())
            {
                sceneJson = json::parse(rawData.begin(), rawData.end());
            }

            if (sceneJson.is_null())
            {
                vfLogError("Failed to open file for additive loading: {}", filename);
                return false;
            }

            if (!sceneJson.is_object())
            {
                vfLogError("Invalid scene file for additive load: root is not a JSON object");
                return false;
            }

            if (!sceneJson.contains("root") || !sceneJson["root"].is_object())
            {
                vfLogError("Invalid scene file for additive load: missing or invalid 'root' object");
                return false;
            }
        }
        catch (const json::parse_error& e)
        {
            vfLogError("JSON parse error while loading additive scene: {}", e.what());
            return false;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to read scene file for additive load: {}", e.what());
            return false;
        }

        try
        {
            deserializeAdditive(sceneJson["root"], sceneGraph, containerParent, filename, progressCallback);
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to deserialize additive scene: {}", e.what());
            return false;
        }
    }

    json SceneSerialization::serializeRootEntity(scene::Entity& root, std::string_view sourceFilename,
                                                 const std::unordered_set<uint64_t>& leftOutRoots)
    {
        // Parallelize across the root's direct children (the top-level scene entities).
        return serializeEntityImpl(root, true, sourceFilename, leftOutRoots);
    }

    bool SceneSerialization::saveScene(scene::SceneGraphSystem& sceneGraph, std::string_view filename,
                                       const std::unordered_set<uint64_t>& leftOutRoots)
    {
        try
        {
            const std::filesystem::path scenePath{std::string{filename}};
            const std::filesystem::path settingsPath = getSettingsPathForScene(filename);
            if (scenePath.has_parent_path())
            {
                std::filesystem::create_directories(scenePath.parent_path());
            }

            const SettingsMetadata settingsMetadata = planSettingsMetadata(settingsPath);
            json sceneJson;
            sceneJson["version"] = "1.0";
            sceneJson["settingsRef"] = settingsMetadata.guid.toString();
            sceneJson["settingsRefPath"] = makeSettingsRefPath(filename, settingsPath);
            sceneJson["root"] = serializeRootEntity(sceneGraph.GetRoot(), filename, leftOutRoots);

            // VK-1991: the two files belong together, so nothing is replaced until both can be.
            resource::AtomicFileWriter sceneFile(scenePath);
            sceneFile.writeText(sceneJson.dump(2));
            resource::AtomicFileWriter settingsFile(settingsPath);
            settingsFile.writeText(serializeSceneSettings(sceneGraph).dump(2));
            for (resource::AtomicFileWriter* file : {&sceneFile, &settingsFile})
            {
                if (!file->prepareCommit())
                {
                    vfLogError("Scene not saved, its files on disk stay as they are: {}", file->error());
                    return false;
                }
            }

            if (!saveSettingsMetadata(settingsMetadata, settingsPath))
            {
                vfLogError("Scene not saved, its files on disk stay as they are: the .vfmeta of '{}' cannot be written",
                           settingsPath.string());
                return false;
            }
            if (!settingsFile.commit())
            {
                vfLogError("Scene not saved: {}", settingsFile.error());
                return false;
            }
            if (!sceneFile.commit())
            {
                vfLogError("Scene not saved: {}. Its settings '{}' were already replaced", sceneFile.error(),
                           settingsPath.string());
                return false;
            }

            vfLogInfo("Scene saved successfully to: {}", filename);
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to save scene: {}", e.what());
            return false;
        }
    }

    json SceneSerialization::createSnapshot(scene::SceneGraphSystem& sceneGraph)
    {
        try
        {
            json snapshot;
            snapshot["version"] = "1.0";
            snapshot["root"] = serializeRootEntity(sceneGraph.GetRoot());
            snapshot["physicsSettings"] = serializePhysicsSettings(sceneGraph.getPhysicsSettings());
            snapshot["audioSettings"] = serializeAudioSettings(sceneGraph.getAudioSettings());
            snapshot["renderSettings"] = serializeRenderSettings(sceneGraph.getRenderSettings());

            const auto& inputMappingPath = sceneGraph.getInputMappingPath();
            if (inputMappingPath.has_value() && !inputMappingPath->empty())
            {
                snapshot["inputMapping"] = *inputMappingPath;
            }

            return snapshot;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to create scene snapshot: {}", e.what());
            return json();
        }
    }

    bool SceneSerialization::restoreFromSnapshot(const json& snapshot, scene::SceneGraphSystem& sceneGraph,
                                                  SceneLoadProgressCallback progressCallback)
    {
        try
        {
            if (!snapshot.is_object())
            {
                vfLogError("Invalid snapshot: not a JSON object");
                return false;
            }

            if (!snapshot.contains("root") || !snapshot["root"].is_object())
            {
                vfLogError("Invalid snapshot: missing or invalid 'root' object");
                return false;
            }

            sceneGraph.clearScene();
            if (!deserializeSceneSettings(snapshot, sceneGraph))
            {
                vfLogError("Invalid scene settings in snapshot");
                sceneGraph.clearScene();
                return false;
            }

            scene::Entity& root = sceneGraph.GetRoot();
            size_t entitiesLoaded = 0;
            size_t totalEntities = countEntities(snapshot["root"]);
            DeserializeEntityContext ctx{sceneGraph, true, progressCallback, entitiesLoaded,
                                         totalEntities, {}};
            deserializeEntity(snapshot["root"], root, ctx);

            resolveRenderTextureSourceNames();

            vfLogInfo("Scene restored from snapshot successfully");
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to restore scene from snapshot: {}", e.what());
            sceneGraph.clearScene();
            return false;
        }
    }

    bool SceneSerialization::restoreFromSnapshot(const json& snapshot, scene::SceneGraphSystem& sceneGraph,
                                                  std::string_view filename,
                                                  SceneLoadProgressCallback progressCallback)
    {
        try
        {
            if (!snapshot.is_object())
            {
                vfLogError("Invalid snapshot: not a JSON object");
                return false;
            }

            if (!snapshot.contains("root") || !snapshot["root"].is_object())
            {
                vfLogError("Invalid snapshot: missing or invalid 'root' object");
                return false;
            }

            json settingsJson;
            if (!readLinkedSceneSettings(snapshot, filename, settingsJson))
            {
                return false;
            }

            sceneGraph.clearScene();
            if (!deserializeSceneSettings(settingsJson, sceneGraph))
            {
                vfLogError("Invalid linked scene settings in snapshot");
                sceneGraph.clearScene();
                return false;
            }

            scene::Entity& root = sceneGraph.GetRoot();
            size_t entitiesLoaded = 0;
            size_t totalEntities = countEntities(snapshot["root"]);
            DeserializeEntityContext ctx{sceneGraph, true, progressCallback, entitiesLoaded,
                                         totalEntities, filename};
            deserializeEntity(snapshot["root"], root, ctx);

            resolveRenderTextureSourceNames();

            vfLogInfo("Scene restored from snapshot successfully");
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to restore scene from snapshot: {}", e.what());
            sceneGraph.clearScene();
            return false;
        }
    }
}
