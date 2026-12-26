#include "WorldSectorServiceImpl.hpp"
#include "SectorEntitySubtree.hpp"
#include "components/Components.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "world/SectorAssignment.hpp"
#include "world/WorldSectorSerialization.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/scene/PluginComponentEvents.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <format>
#include <string_view>
#include <tuple>
#include <utility>

// VK-1845: what the sector files hold, compared with what is alive: unsaved edits, entities that moved to another
// sector since the last save, entities whose sector is not loaded, and data that a save would drop.
namespace
{
    constexpr std::string_view pluginComponentPrefix = "plugin:"; // as PluginManager writes them

    // Calls visit(json) for the entity and everything below it.
    template<typename TJson, typename TVisit>
    void forEachEntityJson(TJson& entityJson, const TVisit& visit)
    {
        visit(entityJson);
        if (const auto children = entityJson.find("children"); children != entityJson.end() && children->is_array())
        {
            for (auto& child : *children)
            {
                if (child.is_object())
                    forEachEntityJson(child, visit);
            }
        }
    }

    // The component keys of the loaded plugins. Only the Editor answers; elsewhere no plugin data is read.
    std::vector<std::string> loadedPluginComponents()
    {
        std::vector<std::string> keys;
        try
        {
            const nlohmann::json types =
                ::events::EventDispatcher::instance().query(::events::scene::GetPluginComponentTypesQuery{});
            for (const auto& type : types)
                keys.push_back(std::string(pluginComponentPrefix) + type.value("name", std::string{}));
        }
        catch (const std::exception&)
        {
            keys.clear();
        }
        return keys;
    }

    std::string describeSector(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        std::string text = std::format("({},{})", coord.x, coord.z);
        if (gridIndex != world::kPrimaryGridIndex)
            text += std::format(" on grid {}", static_cast<int>(gridIndex));
        return text;
    }

    std::string nameOf(uint64_t uuid)
    {
        return scene::Entity(scene::EntityRegistry::findByUUID(uuid)).getName();
    }
}

namespace services
{
    void WorldSectorServiceImpl::rememberFileEntities(uint8_t gridIndex, const world::SectorCoord& coord,
                                                      const std::vector<nlohmann::json>& entityData)
    {
        std::optional<std::vector<std::string>> loadedPlugins; // asked for once, and only when the file has such data

        for (const auto& root : entityData)
        {
            if (!root.is_object())
                continue;

            std::vector<std::string> missingPlugins;
            forEachEntityJson(root, [&](const nlohmann::json& entityJson)
            {
                if (const auto components = entityJson.find("components");
                    components != entityJson.end() && components->is_object())
                {
                    for (const auto& [key, component] : components->items())
                    {
                        if (!key.starts_with(pluginComponentPrefix))
                            continue;
                        if (!loadedPlugins)
                            loadedPlugins = loadedPluginComponents();
                        if (std::ranges::find(*loadedPlugins, key) == loadedPlugins->end() &&
                            std::ranges::find(missingPlugins, key) == missingPlugins.end())
                            missingPlugins.push_back(key);
                    }
                }

                const auto uuidJson = entityJson.find("uuid");
                if (uuidJson == entityJson.end() || !uuidJson->is_number_unsigned())
                    return;
                const uint64_t uuid = uuidJson->get<uint64_t>();

                // Alive, and saved in another sector since: this file has an old copy, which the next save removes.
                const auto known = savedEntities.find(uuid);
                if (known != savedEntities.end() && known->second.inFile && !known->second.isIn(gridIndex, coord) &&
                    scene::EntityRegistry::findByUUID(uuid) != entt::null)
                    return;

                SavedEntity& saved = savedEntities[uuid];
                saved = {};
                saved.gridIndex = gridIndex;
                saved.coord = coord;
            });

            const auto rootUuid = root.find("uuid");
            if (missingPlugins.empty() || rootUuid == root.end() || !rootUuid->is_number_unsigned())
                continue;
            const auto saved = savedEntities.find(rootUuid->get<uint64_t>());
            if (saved != savedEntities.end() && saved->second.isIn(gridIndex, coord))
                saved->second.missingPlugins = std::move(missingPlugins);
        }
    }

    void WorldSectorServiceImpl::rememberSavedEntity(uint8_t gridIndex, const world::SectorCoord& coord, uint64_t uuid)
    {
        for (const uint64_t id : expandLiveUUIDs({uuid}))
        {
            SavedEntity& saved = savedEntities[id];
            saved.gridIndex = gridIndex;
            saved.coord = coord;
            saved.inFile = true;
            saved.content.reset();
        }
        if (const entt::entity entity = scene::EntityRegistry::findByUUID(uuid); entity != entt::null)
            savedEntities[uuid].content = world::WorldSectorSerialization::entityContentHash(entity);
    }

    void WorldSectorServiceImpl::rememberFileContent(uint8_t gridIndex, const world::SectorCoord& coord, uint64_t uuid,
                                                     const nlohmann::json& fileContent)
    {
        const auto saved = savedEntities.find(uuid);
        if (saved == savedEntities.end() || !saved->second.isIn(gridIndex, coord))
            return;

        // The live entity cannot have the data of a plugin that is not loaded. Nobody removed it.
        nlohmann::json content = fileContent;
        forEachEntityJson(content, [&saved](nlohmann::json& entityJson)
        {
            const auto components = entityJson.find("components");
            if (components == entityJson.end() || !components->is_object())
                return;
            for (const std::string& key : saved->second.missingPlugins)
                components->erase(key);
        });
        saved->second.content = world::WorldSectorSerialization::entityContentHash(std::move(content));
    }

    void WorldSectorServiceImpl::rememberSavedSectors(
        const std::vector<std::pair<uint8_t, world::SectorCoord>>& sectors)
    {
        std::unordered_set<uint64_t> writtenSectors;
        std::unordered_set<uint64_t> writtenEntities;
        for (const auto& [gridIndex, coord] : sectors)
        {
            const auto* sector = gridRuntime(gridIndex).manager.getSector(coord);
            if (!sector)
                continue;
            writtenSectors.insert(world::sectorRegistrationId(gridIndex, coord));
            for (const uint64_t uuid : sector->entityUUIDs)
                rememberSavedEntity(gridIndex, coord, uuid);
            for (const uint64_t uuid : expandLiveUUIDs(sector->entityUUIDs))
            {
                writtenEntities.insert(uuid);
                savedEntities[uuid].missingPlugins.clear();
            }
        }

        for (auto it = savedEntities.begin(); it != savedEntities.end();)
        {
            SavedEntity& saved = it->second;
            if (!saved.inFile || writtenEntities.contains(it->first) ||
                !writtenSectors.contains(world::sectorRegistrationId(saved.gridIndex, saved.coord)))
            {
                ++it;
                continue;
            }
            // The file does not have it any more. One that lives on belongs to a sector that was not written, so it
            // is in no file now.
            saved.inFile = false;
            it = streamsWithSectors(it->first) ? std::next(it) : savedEntities.erase(it);
        }
    }

    void WorldSectorServiceImpl::forgetSavedState()
    {
        savedEntities.clear();
        incompleteSectors.clear();
    }

    void WorldSectorServiceImpl::rekeySavedStateAfterGridRemoval(uint8_t removedGrid)
    {
        std::erase_if(savedEntities, [removedGrid](const auto& item) { return item.second.gridIndex == removedGrid; });
        for (auto& [uuid, saved] : savedEntities)
        {
            if (saved.gridIndex > removedGrid)
                --saved.gridIndex;
        }

        for (const uint64_t id : std::exchange(incompleteSectors, {}))
        {
            const uint8_t gridIndex = world::gridIndexFromRegistrationId(id);
            if (gridIndex == removedGrid)
                continue;
            incompleteSectors.insert(world::sectorRegistrationId(
                gridIndex > removedGrid ? static_cast<uint8_t>(gridIndex - 1) : gridIndex,
                world::sectorCoordFromRegistrationId(id)));
        }
    }

    bool WorldSectorServiceImpl::streamsWithSectors(uint64_t uuid) const
    {
        const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
        if (entity == entt::null)
            return false;
        const entt::entity root = rootEntityOf(entity);
        return root != sceneGraph->GetRoot().getHandle() &&
               !world::neverStreams(world::readEntityStreamingTraits(scene::Entity(root)));
    }

    bool WorldSectorServiceImpl::sectorContentEdited(uint8_t gridIndex, const world::WorldSector& sector) const
    {
        const auto& manager = gridRuntime(gridIndex).manager;
        return std::ranges::any_of(sector.entityUUIDs, [&](uint64_t uuid)
        {
            // Listed but not mapped here: it never streams, and the next save takes it out (reconcileAlwaysLoadedEntities).
            if (!manager.hasEntitySector(uuid) || manager.getEntitySector(uuid) != sector.coord)
                return false;
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity == entt::null)
                return false;
            // A child counts as well: unloadRefusal asks for a save until this sector's file has it. One that no file
            // is known to have may be one that is never written, and would look edited for ever.
            for (const uint64_t id : expandLiveUUIDs({uuid}))
            {
                const auto home = savedEntities.find(id);
                if (home != savedEntities.end() && !home->second.isIn(gridIndex, sector.coord))
                    return true;
            }
            const auto saved = savedEntities.find(uuid);
            return saved == savedEntities.end() || !saved->second.content ||
                   world::WorldSectorSerialization::entityContentDiffers(entity, *saved->second.content);
        });
    }

    void WorldSectorServiceImpl::refreshDirtyFromContent()
    {
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            gridRuntime(gridIndex).manager.forEachSector([&](world::WorldSector& sector)
            {
                if (sector.state == world::SectorState::Loaded && !sector.dirty && !sector.filePath.empty() &&
                    sectorContentEdited(gridIndex, sector))
                    sector.dirty = true;
            });
        }
    }

    void WorldSectorServiceImpl::warnAboutMissingPlugins(uint8_t gridIndex, const world::WorldSector& sector) const
    {
        std::vector<std::string> lost;
        for (const uint64_t uuid : sector.entityUUIDs)
        {
            const auto saved = savedEntities.find(uuid);
            if (saved == savedEntities.end())
                continue;
            for (const std::string& key : saved->second.missingPlugins)
            {
                if (std::ranges::find(lost, key) == lost.end())
                    lost.push_back(key);
            }
        }
        if (lost.empty())
            return;

        std::ranges::sort(lost);
        std::string names;
        for (const std::string& key : lost)
            names += (names.empty() ? "" : ", ") + key.substr(pluginComponentPrefix.size());
        vfLogWarning("[WorldSector] Sector {} is saved without the data of plugin components that are not loaded: {}. "
                     "To keep it, restore the sector's file, load the plugin and open the world again.",
                     describeSector(gridIndex, sector.coord), names);
    }

    SectorUnloadCheck WorldSectorServiceImpl::sectorUnloadCheck(uint8_t gridIndex, const world::SectorCoord& coord)
    {
        SectorUnloadCheck check;
        if (!worldMode || gridIndex >= gridCount() || saveRefusal())
            return check;
        const auto* sector = gridRuntime(gridIndex).manager.getSector(coord);
        if (!sector || sector->state != world::SectorState::Loaded)
            return check;

        check.unsavedEdits = sector->dirty || sectorContentEdited(gridIndex, *sector);
        check.refusal = unloadRefusal(gridIndex, *sector);
        return check;
    }

    std::string WorldSectorServiceImpl::unloadRefusal(uint8_t gridIndex, const world::WorldSector& sector)
    {
        const bool incomplete = isIncomplete(gridIndex, sector.coord);
        for (const uint64_t uuid : expandLiveUUIDs(sector.entityUUIDs))
        {
            const auto saved = savedEntities.find(uuid);
            if (saved == savedEntities.end() || saved->second.isIn(gridIndex, sector.coord))
                continue;
            return std::format("entity '{}' came here from sector {}, and this sector's file does not have it yet. {}",
                               nameOf(uuid), describeSector(saved->second.gridIndex, saved->second.coord),
                               incomplete ? "This sector cannot be saved, so move the entity out of it and run Save "
                                            "World first"
                                          : "Run Save World first");
        }

        // An incomplete sector cannot be saved, and unloading it is the way to read it again. Its file keeps the
        // entities, so nothing gets lost.
        if (incomplete)
            return {};

        const auto& manager = gridRuntime(gridIndex).manager;
        for (const auto& [uuid, saved] : savedEntities)
        {
            if (!saved.isIn(gridIndex, sector.coord))
                continue;
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity == entt::null)
                continue;
            const auto* rootUuid =
                scene::EntityRegistry::getRegistry().try_get<components::UUIDComponent>(rootEntityOf(entity));
            if (!rootUuid)
                continue;
            const uint64_t root = rootUuid->id.getValue();
            if (manager.hasEntitySector(root) && manager.getEntitySector(root) == sector.coord)
                continue;

            // Neither in a sector nor on its way to one: only the scene file has it from now on.
            if (findEntityGrid(root) >= gridCount())
            {
                std::lock_guard lock(pendingAssignmentsMutex);
                if (std::ranges::find(pendingAssignments, root, &PendingSectorAssignment::uuid) ==
                    pendingAssignments.end())
                    continue;
            }
            return std::format("entity '{}' left this sector, and the sector's file still has it. Run Save World first",
                               nameOf(uuid));
        }
        return {};
    }

    void WorldSectorServiceImpl::findStrandedEntities(WorldFileStatus& status)
    {
        if (saveRefusal())
            return;

        const auto& registry = scene::EntityRegistry::getRegistry();
        const auto* children = registry.try_get<components::ChildrenComponent>(sceneGraph->GetRoot().getHandle());
        if (!children)
            return;

        std::unordered_set<uint64_t> waiting;
        {
            std::lock_guard lock(pendingAssignmentsMutex);
            for (const auto& pending : pendingAssignments)
                waiting.insert(pending.uuid);
        }

        const std::vector<world::SectorConfig> configs = gridSectorConfigs();
        std::unordered_set<uint64_t> sectors;
        for (const entt::entity entity : children->children)
        {
            if (!registry.valid(entity) ||
                registry.any_of<components::PreviewSandboxTagComponent, components::UIPreviewTagComponent,
                                components::HLODProxyComponent>(entity))
                continue;
            const auto* uuidComp = registry.try_get<components::UUIDComponent>(entity);
            if (!uuidComp)
                continue;

            const auto assignment =
                world::resolveSectorAssignment(world::readEntityStreamingTraits(scene::Entity(entity)), configs);
            if (!assignment.isSpatial())
                continue;

            const uint64_t uuid = uuidComp->id.getValue();
            uint8_t gridIndex = findEntityGrid(uuid);
            const bool mapped = gridIndex < gridCount();
            if (!mapped)
            {
                if (waiting.contains(uuid))
                    continue; // counted as waiting
                gridIndex = assignment.gridIndex;
            }
            const auto& manager = gridRuntime(gridIndex).manager;
            const world::SectorCoord coord = mapped ? manager.getEntitySector(uuid) : assignment.coord;
            const auto* sector = manager.getSector(coord);
            if (isResident(sector))
                continue;
            // One of a loading sector is about to be read; one that is not listed is about to be destroyed.
            if (mapped && (sector->state == world::SectorState::Loading ||
                           std::ranges::find(sector->entityUUIDs, uuid) == sector->entityUUIDs.end()))
                continue;

            ++status.strandedEntities;
            if (sectors.insert(world::sectorRegistrationId(gridIndex, coord)).second)
                status.strandedSectors.emplace_back(gridIndex, coord);
        }
        std::ranges::sort(status.strandedSectors, [](const auto& a, const auto& b)
        {
            return std::tie(a.first, a.second.z, a.second.x) < std::tie(b.first, b.second.z, b.second.x);
        });
    }

    void WorldSectorServiceImpl::warnAboutStrandedEntities()
    {
        WorldFileStatus status;
        findStrandedEntities(status);
        if (status.strandedEntities == 0)
            return;

        constexpr size_t maxNamed = 10;
        const size_t named = std::min(status.strandedSectors.size(), maxNamed);
        std::string sectors;
        for (size_t i = 0; i < named; ++i)
        {
            const auto& [gridIndex, coord] = status.strandedSectors[i];
            sectors += (sectors.empty() ? "" : ", ") + describeSector(gridIndex, coord);
        }
        if (status.strandedSectors.size() > named)
            sectors += std::format(" and {} more", status.strandedSectors.size() - named);
        vfLogWarning("[WorldSector] {} entities are in the scene while their sector is not loaded, so Save World does not "
                     "write them. To save their edits, load these sectors and save again: {}.",
                     status.strandedEntities, sectors);
    }
}
