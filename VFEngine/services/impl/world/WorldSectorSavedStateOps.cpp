#include "WorldSectorServiceImpl.hpp"
#include "SectorEntitySubtree.hpp"
#include "components/Components.hpp"
#include "math/TransformUtils.hpp"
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
// sector since the last save, old copies in a file that could not be written, and data that a save would drop.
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

    std::optional<uint64_t> uuidOf(const nlohmann::json& entityJson)
    {
        const auto uuid = entityJson.find("uuid");
        if (uuid == entityJson.end() || !uuid->is_number_unsigned())
            return std::nullopt;
        return uuid->get<uint64_t>();
    }

    glm::vec3 vectorOf(const nlohmann::json& transform, const char* key, const glm::vec3& otherwise)
    {
        const auto it = transform.find(key);
        if (it == transform.end() || !it->is_array() || it->size() < 3 ||
            !std::ranges::all_of(*it, [](const nlohmann::json& value) { return value.is_number(); }))
            return otherwise;
        return {(*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>()};
    }

    // The child gets the transform that it needs beside its parent, to stand where it stood below it.
    void moveBesideParent(nlohmann::json& childJson, const nlohmann::json& parentJson)
    {
        const auto parent = parentJson.find("transform");
        if (parent == parentJson.end() || !parent->is_object() || !childJson.is_object())
            return;
        const auto child = childJson.find("transform");
        if (child == childJson.end() || !child->is_object())
            return;

        const auto matrixOf = [](const nlohmann::json& transform)
        {
            return math::composeMatrix(vectorOf(transform, "position", glm::vec3(0.0f)),
                                       vectorOf(transform, "rotation", glm::vec3(0.0f)),
                                       vectorOf(transform, "scale", glm::vec3(1.0f)));
        };
        const math::DecomposedTransform placed = math::decomposeMatrix(matrixOf(*parent) * matrixOf(*child));
        for (const auto& [key, value] : {std::pair("position", placed.position), std::pair("rotation", placed.rotation),
                                         std::pair("scale", placed.scale)})
        {
            if (math::isFinite(value))
                (*child)[key] = nlohmann::json::array({value.x, value.y, value.z});
        }
    }

    // Also below the entities that stay. What is below an erased one, and is not to be erased itself, may have its only copy
    // here: it takes the place of that one. TEntities: a json array or a vector of json.
    template<typename TEntities>
    void eraseEntities(TEntities& entities, const std::unordered_set<uint64_t>& uuids)
    {
        for (std::size_t i = 0; i < entities.size();)
        {
            if (!entities[i].is_object())
            {
                ++i;
                continue;
            }
            if (const auto children = entities[i].find("children"); children != entities[i].end() && children->is_array())
                eraseEntities(*children, uuids);
            const auto uuid = uuidOf(entities[i]);
            if (!uuid || !uuids.contains(*uuid))
            {
                ++i;
                continue;
            }

            nlohmann::json erased = std::move(entities[i]);
            entities.erase(entities.begin() + static_cast<std::ptrdiff_t>(i));
            const auto left = erased.find("children");
            if (left == erased.end() || !left->is_array())
                continue;
            for (auto& child : *left)
            {
                moveBesideParent(child, erased);
                entities.insert(entities.begin() + static_cast<std::ptrdiff_t>(i++), std::move(child));
            }
        }
    }
}

namespace services
{
    void WorldSectorServiceImpl::rememberFileEntities(uint8_t gridIndex, const world::SectorCoord& coord,
                                                      const std::vector<nlohmann::json>& entityData)
    {
        std::optional<std::vector<std::string>> loadedPlugins; // asked for once, and only when the file has such data
        std::unordered_set<uint64_t> seen;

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

                const auto uuid = uuidOf(entityJson);
                if (!uuid)
                    return;

                if (!seen.insert(*uuid).second)
                    repeatedFileEntities.insert(*uuid);

                SavedEntity& saved = savedEntities[*uuid];
                saved = {};
                saved.gridIndex = gridIndex;
                saved.coord = coord;
                saved.root = uuidOf(root).value_or(0);
            });

            if (const auto uuid = uuidOf(root); uuid && !missingPlugins.empty())
                savedEntities[*uuid].missingPlugins = std::move(missingPlugins);
        }
    }

    void WorldSectorServiceImpl::dropOldCopies(uint8_t gridIndex, const world::SectorCoord& coord,
                                               nlohmann::json& rootJson)
    {
        auto* sector = gridRuntime(gridIndex).manager.getSector(coord);
        if (!sector || !rootJson.is_object())
            return;

        std::unordered_set<uint64_t> oldCopies = staleCopiesOf(gridIndex, coord);
        forEachEntityJson(rootJson, [&](const nlohmann::json& entityJson)
        {
            const auto uuid = uuidOf(entityJson);
            const entt::entity entity = uuid ? scene::EntityRegistry::findByUUID(*uuid) : entt::null;
            // One that the file has twice was made from it a moment ago.
            if (entity == entt::null || !isInScene(entity) || repeatedFileEntities.contains(*uuid))
                return;
            oldCopies.insert(*uuid);
            sector->dirty = true; // its file still has them
        });
        if (oldCopies.empty())
            return;

        const auto rootUuid = uuidOf(rootJson);
        std::vector<nlohmann::json> entities;
        entities.push_back(std::move(rootJson));
        eraseEntities(entities, oldCopies);
        if (!rootUuid || !oldCopies.contains(*rootUuid))
        {
            rootJson = std::move(entities.front());
            return;
        }

        // What was below it comes as roots of its own.
        rootJson = nullptr;
        std::erase(sector->entityUUIDs, *rootUuid);
        rememberFileEntities(gridIndex, coord, entities);
        std::vector<std::pair<std::string, nlohmann::json>> queued;
        for (auto& entity : entities)
        {
            if (const auto uuid = uuidOf(entity))
                sector->entityUUIDs.push_back(*uuid);
            std::string name = fileEntityName(entity);
            queued.emplace_back(std::move(name), std::move(entity));
        }
        entityLoader.queueSectorLoadFromData(gridIndex, coord, queued);
    }

    void WorldSectorServiceImpl::rememberSavedEntity(uint8_t gridIndex, const world::SectorCoord& coord, uint64_t uuid)
    {
        for (const uint64_t id : expandLiveUUIDs({uuid}))
        {
            SavedEntity& saved = savedEntities[id];
            saved.gridIndex = gridIndex;
            saved.coord = coord;
            saved.inFile = true;
            saved.root = uuid;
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

    bool WorldSectorServiceImpl::addStaleCopy(const world::StaleEntityCopy& copy)
    {
        if (std::ranges::find(worldDefinition.staleCopies, copy) != worldDefinition.staleCopies.end())
            return false;
        worldDefinition.staleCopies.push_back(copy);
        return true;
    }

    bool WorldSectorServiceImpl::hasStaleCopy(uint8_t gridIndex, const world::SectorCoord& coord) const
    {
        return std::ranges::any_of(worldDefinition.staleCopies, [&](const world::StaleEntityCopy& copy)
                                   { return copy.gridIndex == gridIndex && copy.coord == coord; });
    }

    std::unordered_set<uint64_t> WorldSectorServiceImpl::staleCopiesOf(uint8_t gridIndex,
                                                                       const world::SectorCoord& coord) const
    {
        std::unordered_set<uint64_t> uuids;
        for (const auto& copy : worldDefinition.staleCopies)
        {
            if (copy.gridIndex == gridIndex && copy.coord == coord)
                uuids.insert(copy.entity);
        }
        return uuids;
    }

    void WorldSectorServiceImpl::updateStaleCopies(
        const std::vector<std::pair<uint8_t, world::SectorCoord>>& writtenSectors, bool sceneSaved)
    {
        std::unordered_set<uint64_t> written;
        for (const auto& [gridIndex, coord] : writtenSectors)
            written.insert(world::sectorRegistrationId(gridIndex, coord));

        std::erase_if(worldDefinition.staleCopies, [&written](const world::StaleEntityCopy& copy)
                      { return written.contains(world::sectorRegistrationId(copy.gridIndex, copy.coord)); });

        const auto checkCopy = [&](uint64_t uuid, uint8_t fileGrid, const world::SectorCoord& fileCoord)
        {
            if (written.contains(world::sectorRegistrationId(fileGrid, fileCoord)))
                return;
            // Never judge one that is not alive: its sector is unloaded, and this file is all there is of it.
            // noteDeletedCopy knows the deleted ones.
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity == entt::null || !isInScene(entity))
                return;
            const entt::entity root = rootEntityOf(entity);
            const auto* rootUuid = scene::EntityRegistry::getRegistry().try_get<components::UUIDComponent>(root);
            if (!rootUuid)
                return;

            // This copy is an old one as soon as another file has the entity: the file of the sector that it is in now, or
            // the scene file.
            bool savedElsewhere = sceneSaved;
            if (const uint8_t gridIndex = findEntityGrid(rootUuid->id.getValue()); gridIndex < gridCount())
            {
                const auto coord = gridRuntime(gridIndex).manager.getEntitySector(rootUuid->id.getValue());
                if (gridIndex == fileGrid && coord == fileCoord)
                    return;
                savedElsewhere = savedElsewhere || written.contains(world::sectorRegistrationId(gridIndex, coord));
            }
            else if (const auto next = resolveEntityAssignment(scene::Entity(root));
                     next.isSpatial() && next.gridIndex == fileGrid && next.coord == fileCoord)
            {
                // It waits for this very sector. A root that is alive is not made again from the file. A child would be,
                // with its old parent, and in a game nobody notices.
                const auto saved = savedEntities.find(uuid);
                if (saved == savedEntities.end() || saved->second.content)
                    return;
            }
            if (savedElsewhere)
                addStaleCopy({fileGrid, fileCoord, uuid});
        };

        for (const auto& [uuid, saved] : savedEntities)
        {
            if (saved.inFile)
                checkCopy(uuid, saved.gridIndex, saved.coord);
        }
        for (const auto& [uuid, sector] : unreadCopies)
            checkCopy(uuid, sector.first, sector.second);
    }

    void WorldSectorServiceImpl::noteDeletedCopy(uint64_t uuid, entt::entity entity)
    {
        if (!isInScene(entity))
            return;
        if (const auto unread = unreadCopies.find(uuid); unread != unreadCopies.end())
        {
            if (addStaleCopy({unread->second.first, unread->second.second, uuid}))
                worldSettingsEdited = true;
            unreadCopies.erase(unread);
        }

        const auto saved = savedEntities.find(uuid);
        if (saved == savedEntities.end() || !saved->second.inFile)
            return;

        // In memory, the delete is an edit of the sector: a save writes it, and an unload without a save gives it up. Not
        // while the sector still spawns: a save does not write it then, and Play and Stop read its file again.
        auto* sector = gridRuntime(saved->second.gridIndex).manager.getSector(saved->second.coord);
        if (sector && sector->state == world::SectorState::Loaded)
        {
            sector->dirty = true;
            return;
        }

        if (addStaleCopy({saved->second.gridIndex, saved->second.coord, uuid}))
            worldSettingsEdited = true; // the .vfworld has something new to say
    }

    void WorldSectorServiceImpl::noteUnreadCopies(uint8_t gridIndex, const world::SectorCoord& coord,
                                                  const std::vector<nlohmann::json>& entityData)
    {
        for (const auto& root : entityData)
        {
            if (!root.is_object())
                continue;
            forEachEntityJson(root, [&](const nlohmann::json& entityJson)
            {
                const auto uuid = uuidOf(entityJson);
                if (uuid && scene::EntityRegistry::findByUUID(*uuid) != entt::null)
                    unreadCopies[*uuid] = {gridIndex, coord};
            });
        }
    }

    void WorldSectorServiceImpl::noteStaleCopies(uint8_t gridIndex, const world::SectorCoord& coord,
                                                 const std::vector<nlohmann::json>& entityData)
    {
        size_t doubles = 0;
        std::string firstDouble;
        for (const auto& root : entityData)
        {
            if (!root.is_object())
                continue;
            forEachEntityJson(root, [&](const nlohmann::json& entityJson)
            {
                const auto uuid = uuidOf(entityJson);
                const auto known = uuid ? savedEntities.find(*uuid) : savedEntities.end();
                if (known == savedEntities.end() || !known->second.inFile || known->second.isIn(gridIndex, coord) ||
                    !addStaleCopy({gridIndex, coord, *uuid}))
                    return;
                if (doubles++ == 0)
                    firstDouble = std::format("'{}' (uuid {}) of sector {}", fileEntityName(entityJson), *uuid,
                                              describeSector(known->second.gridIndex, known->second.coord));
            });
        }
        if (doubles == 0)
            return;
        worldSettingsEdited = true; // forgotten without a save, and the next session may read the other file first

        // Loaded first does not mean newer.
        vfLogWarning("[WorldSector] The file of sector {} also has {} entities that the file of another sector has, the "
                     "first is {}. The copies of the sector that was loaded first are kept, and the next save removes "
                     "the others. If they are the wrong ones, do not save: open the world again and load sector {} "
                     "first.",
                     describeSector(gridIndex, coord), doubles, firstDouble, describeSector(gridIndex, coord));
    }

    void WorldSectorServiceImpl::dropStaleCopies(uint8_t gridIndex, const world::SectorCoord& coord,
                                                 std::vector<nlohmann::json>& entityData) const
    {
        if (const auto uuids = staleCopiesOf(gridIndex, coord); !uuids.empty())
            eraseEntities(entityData, uuids);
    }

    void WorldSectorServiceImpl::forgetSavedState()
    {
        savedEntities.clear();
        unreadCopies.clear();
        sceneFileEntities.clear();
        unloadingSubtrees.clear();
        repeatedFileEntities.clear();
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
        std::erase_if(unreadCopies, [removedGrid](const auto& item) { return item.second.first == removedGrid; });
        for (auto& [uuid, sector] : unreadCopies)
        {
            if (sector.first > removedGrid)
                --sector.first;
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

        // A grid with sector files is not removed, so none of these is in the removed one.
        for (auto& copy : worldDefinition.staleCopies)
        {
            if (copy.gridIndex > removedGrid)
                --copy.gridIndex;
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
        const auto staleCopies = staleCopiesOf(gridIndex, sector.coord);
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
            // VK-1950: one that is alive here while the file's copy of it counts as an old one is in no sector file, however
            // it came to that: a delete was undone, or only the scene file has it. Its content may still equal the file's.
            for (const uint64_t id : expandLiveUUIDs({uuid}))
            {
                if (staleCopies.contains(id))
                    return true;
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
        const auto& manager = gridRuntime(gridIndex).manager;
        const auto staleCopies = staleCopiesOf(gridIndex, sector.coord);
        const auto goes = [&](uint64_t uuid)
        {
            const auto* root = scene::EntityRegistry::getRegistry().try_get<components::UUIDComponent>(
                rootEntityOf(scene::EntityRegistry::findByUUID(uuid)));
            return root && streamsWithSectors(uuid) && manager.hasEntitySector(root->id.getValue()) &&
                   manager.getEntitySector(root->id.getValue()) == sector.coord;
        };
        for (const uint64_t uuid : expandLiveUUIDs(sector.entityUUIDs))
        {
            const auto saved = savedEntities.find(uuid);
            const bool staleHere = staleCopies.contains(uuid);
            const bool inThisFile = saved != savedEntities.end() && saved->second.isIn(gridIndex, sector.coord) && !staleHere;
            // The file is read again without the roots that are still alive, and so without what it has below them.
            const bool rootStays = inThisFile && scene::EntityRegistry::findByUUID(saved->second.root) != entt::null &&
                                   !goes(saved->second.root) && goes(uuid);
            if (inThisFile && !rootStays)
                continue;

            std::string why;
            if (rootStays)
                why = "was taken out of '" + nameOf(saved->second.root) + "', which stays in the scene";
            else if (saved != savedEntities.end() && !saved->second.isIn(gridIndex, sector.coord))
                why = "came here from sector " + describeSector(saved->second.gridIndex, saved->second.coord);
            else if (sceneFileEntities.contains(uuid) && streamsWithSectors(uuid))
                why = "is only in the scene file";
            else if (staleHere)
                why = "came back after it was deleted"; // the file's copy counts as the deleted one until the next save
            else
                continue; // never saved
            return std::format("entity '{}' {}, and this sector's file does not have it yet. {}", nameOf(uuid), why,
                               incomplete ? "This sector cannot be saved, so move the entity out of it and run Save "
                                            "World first"
                                          : "Run Save World first");
        }

        // An incomplete sector cannot be saved, and unloading it is the way to read it again. Its file keeps the
        // entities, so nothing gets lost.
        if (incomplete)
            return {};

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
}
