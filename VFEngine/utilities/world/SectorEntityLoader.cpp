#include "SectorEntityLoader.hpp"
#include "../serialization/SceneSerialization.hpp"
#include "../scene/SceneGraphSystem.hpp"
#include "../scene/Entity.hpp"
#include "../scene/EntityRegistry.hpp"
#include "../components/Components.hpp"
#include "../print/Log.hpp"
#include <nlohmann/json.hpp>
namespace world
{
    void SectorEntityLoader::queueSectorLoadFromData(uint8_t gridIndex, const SectorCoord& coord,
                                                     std::vector<std::pair<std::string, nlohmann::json>>& entityNamesAndJson)
    {
        for (auto& [name, json] : entityNamesAndJson)
        {
            PendingLoad load;
            load.gridIndex = gridIndex;
            load.coord = coord;
            load.entityName = std::move(name);
            load.entityJson = std::move(json);
            pendingLoads.push_back(std::move(load));
            ++totalQueuedLoads;
        }
    }

    void SectorEntityLoader::queueSectorUnload(uint8_t gridIndex, const SectorCoord& coord,
                                               const std::vector<uint64_t>& uuids)
    {
        for (uint64_t uuid : uuids)
        {
            pendingUnloads.push_back({gridIndex, coord, uuid});
        }
    }

    void SectorEntityLoader::cancelPendingLoads(uint8_t gridIndex, const SectorCoord& coord)
    {
        std::deque<PendingLoad> remaining;
        for (auto& load : pendingLoads)
        {
            if (load.gridIndex != gridIndex || !(load.coord == coord))
                remaining.push_back(std::move(load));
        }
        // Cancelled loads will never be processed; drop them from the queued total
        // so progress can still reach 1.0.
        const size_t removed = pendingLoads.size() - remaining.size();
        totalQueuedLoads -= static_cast<uint64_t>(removed);
        pendingLoads = std::move(remaining);
    }

    void SectorEntityLoader::forget(uint64_t uuid)
    {
        std::erase_if(pendingUnloads, [uuid](const PendingUnload& unload) { return unload.uuid == uuid; });
        const auto removed = std::erase_if(pendingLoads, [uuid](const PendingLoad& load)
        {
            const auto it = load.entityJson.find("uuid");
            return it != load.entityJson.end() && it->is_number_unsigned() && it->get<uint64_t>() == uuid;
        });
        totalQueuedLoads -= static_cast<uint64_t>(removed);
    }

    void SectorEntityLoader::update(scene::SceneGraphSystem& sceneGraph, int maxEntitiesPerFrame)
    {
        int processed = 0;

        while (!pendingUnloads.empty() && processed < maxEntitiesPerFrame)
        {
            auto pending = pendingUnloads.front();
            pendingUnloads.pop_front();

            auto entity = scene::EntityRegistry::findByUUID(pending.uuid);
            if (entity != entt::null)
            {
                scene::Entity sceneEntity(entity);

                if (onEntityPreDestroy)
                {
                    onEntityPreDestroy(static_cast<uint64_t>(static_cast<uint32_t>(entity)));
                }

                // The callback runs scripts (onDestroy), and one may have deleted the entity itself.
                if (sceneEntity.isAlive())
                {
                    sceneGraph.removeEntity(sceneEntity);
                }

                if (onEntityUnloaded)
                {
                    onEntityUnloaded(pending.uuid, pending.gridIndex, pending.coord);
                }
            }
            else
            {
                vfLogWarning("Sector unload: entity UUID {} not found in registry", pending.uuid);
            }

            ++processed;
        }

        loadedThisFrame.clear();
        while (!pendingLoads.empty() && processed < maxEntitiesPerFrame)
        {
            auto pending = std::move(pendingLoads.front());
            pendingLoads.pop_front();
            ++totalProcessedLoads;

            spawn(sceneGraph, pending);
            ++processed;
        }
    }

    void SectorEntityLoader::spawn(scene::SceneGraphSystem& sceneGraph, PendingLoad& pending)
    {
        // What a callback throws is its own failure: the entity is there, and the next callbacks must still hear of it.
        const auto notify = [&pending](const auto& callback, auto&&... arguments)
        {
            if (!callback)
                return;
            try
            {
                callback(arguments...);
            }
            catch (const std::exception& e)
            {
                vfLogError("A step after loading entity '{}' failed during sector streaming: {}",
                           pending.entityName, e.what());
            }
        };

        const auto& entityJson = pending.entityJson;
        const auto uuidJson = entityJson.find("uuid");
        const bool hasUuid = uuidJson != entityJson.end() && uuidJson->is_number_unsigned();
        if (hasUuid)
        {
            const uint64_t uuidValue = uuidJson->get<uint64_t>();
            if (loadedThisFrame.contains(uuidValue))
                return;

            if (scene::EntityRegistry::findByUUID(uuidValue) != entt::null)
            {
                // VK-1866: no spawn, but the sector still has to learn about it.
                notify(onEntityAlreadyAlive, uuidValue, pending.gridIndex, pending.coord, entityJson);
                return;
            }
        }

        notify(onBeforeSpawn, pending.gridIndex, pending.coord, pending.entityJson);
        if (entityJson.is_null())
            return;

        scene::Entity newEntity;
        try
        {
            newEntity = scene::Entity(pending.entityName);
            if (hasUuid)
                newEntity.addOrReplaceComponent<components::UUIDComponent>(uuidJson->get<uint64_t>());

            sceneGraph.addChild(sceneGraph.GetRoot(), newEntity);

            size_t entitiesLoaded = 0;
            size_t totalEntities = 1;
            serialization::DeserializeEntityContext ctx{sceneGraph, false, nullptr,
                                                        entitiesLoaded, totalEntities, {}};
            serialization::SceneSerialization::deserializeEntity(
                entityJson, newEntity, ctx);
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to load entity '{}' during sector streaming: {}", pending.entityName, e.what());
            const uint64_t failed = newEntity.isAlive() ? newEntity.getUUID().getValue() : 0;
            notify(onEntityLoadFailed, failed, pending.gridIndex, pending.coord, pending.entityName,
                   std::string(e.what()));
            return;
        }

        const uint64_t uuid = newEntity.getUUID().getValue();
        loadedThisFrame.insert(uuid);

        std::string meshPath;
        std::string animatorPath;
        if (newEntity.hasComponent<components::MeshComponent>())
        {
            const auto& meshComp = newEntity.getComponent<components::MeshComponent>();
            meshPath = meshComp.meshRef.resolve();
            animatorPath = meshComp.animatorRef.resolve();
        }
        notify(onEntityPostLoad, uuid, meshPath, animatorPath);
        notify(onEntityLoaded, uuid, pending.gridIndex, pending.coord);
    }

} // namespace world
