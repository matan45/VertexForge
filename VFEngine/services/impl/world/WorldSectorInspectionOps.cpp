#include "WorldSectorServiceImpl.hpp"
#include "../common/ProjectPaths.hpp"
#include "../../data/EntityConversion.hpp"
#include "../../events/EventDispatcher.hpp"
#include "components/Components.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "world/SectorAssignment.hpp"
#include "world/SectorRepartitionPlanner.hpp"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <tuple>

// VK-1845: what the MCP world tools read. An unknown grid gives an empty result here: clampGridIndex would answer
// for grid 0, and an agent would take that for the grid it asked about.
namespace services
{
    namespace
    {
        // The managers iterate a hash map; a sorted list reads the same on every call.
        bool coordLess(const world::SectorCoord& a, const world::SectorCoord& b)
        {
            return std::tie(a.z, a.x) < std::tie(b.z, b.x);
        }
    }

    void WorldSectorServiceImpl::registerInspectionHandlers(::events::EventDispatcher& dispatcher)
    {
        dispatcher.registerQueryHandler<::events::world::GetWorldFileStatusQuery>(
            [this](const ::events::world::GetWorldFileStatusQuery& query)
            {
                return worldFileStatus(query.compareContent);
            });

        dispatcher.registerQueryHandler<::events::world::GetWorldSectorsQuery>(
            [this](const ::events::world::GetWorldSectorsQuery& query)
            {
                std::vector<WorldSectorSummary> sectors;
                if (!worldMode || query.gridIndex >= gridCount())
                    return sectors;

                const auto& manager = gridRuntime(query.gridIndex).manager;
                manager.forEachSector([&](const world::WorldSector& sector)
                                      { sectors.push_back(summarizeSector(query.gridIndex, sector)); });
                std::ranges::sort(sectors, coordLess, &WorldSectorSummary::coord);
                return sectors;
            });

        dispatcher.registerQueryHandler<::events::world::GetSectorContentsQuery>(
            [this](const ::events::world::GetSectorContentsQuery& query)
            {
                return sectorContents(query.gridIndex, query.coord);
            });

        dispatcher.registerQueryHandler<::events::world::GetEntitySectorQuery>(
            [this](const ::events::world::GetEntitySectorQuery& query)
            {
                if (!internal::isValidHandle(query.entity, scene::EntityRegistry::getRegistry()))
                    return EntitySectorInfo{};
                return entitySectorInfo(internal::fromHandle(query.entity));
            });

        dispatcher.registerQueryHandler<::events::world::GetSectorUnloadCheckQuery>(
            [this](const ::events::world::GetSectorUnloadCheckQuery& query)
            {
                return sectorUnloadCheck(query.gridIndex, query.coord);
            });

        dispatcher.registerQueryHandler<::events::world::GetWorldJoinCountQuery>(
            [this](const ::events::world::GetWorldJoinCountQuery& query)
            {
                return worldJoinCount(query.filePath);
            });

        dispatcher.registerQueryHandler<::events::world::GetWorldCloseCheckQuery>(
            [this](const ::events::world::GetWorldCloseCheckQuery&) { return worldCloseCheck(); });

        dispatcher.registerQueryHandler<::events::world::GetClosedWorldQuery>(
            [this](const ::events::world::GetClosedWorldQuery&) { return closedWorldWithEntities(); });

        dispatcher.registerQueryHandler<::events::world::GetWorldStreamingStatusQuery>(
            [this](const ::events::world::GetWorldStreamingStatusQuery&)
            {
                return worldStreamingStatus();
            });

        dispatcher.registerCommandHandler<::events::world::SetStreamingTestCentreCommand>(
            [this](const ::events::world::SetStreamingTestCentreCommand& cmd) -> bool
            {
                return setTestStreamingCentre(cmd.position);
            });
    }

    uint32_t WorldSectorServiceImpl::worldJoinCount(const std::string& worldPath) const
    {
        const auto normal = [](const std::string& path) { return std::filesystem::path(path).lexically_normal(); };
        if (gameplaySession ||
            (!closedWorldPath.empty() && normal(resolveProjectPath(worldPath)) == normal(closedWorldPath)))
            return 0;

        const auto children = sceneGraph->GetRoot().getChildren();
        return static_cast<uint32_t>(std::ranges::count_if(
            children, [this](const scene::Entity& child) { return resolveEntityAssignment(child).isSpatial(); }));
    }

    std::string WorldSectorServiceImpl::closedWorldWithEntities() const
    {
        if (worldMode || gameplaySession || closedWorldPath.empty())
            return {};
        const auto children = sceneGraph->GetRoot().getChildren();
        const bool left = std::ranges::any_of(
            children, [this](const scene::Entity& child) { return resolveEntityAssignment(child).isSpatial(); });
        return left ? closedWorldPath : std::string{};
    }

    WorldCloseCheck WorldSectorServiceImpl::worldCloseCheck()
    {
        WorldCloseCheck check;
        if (!worldMode || gameplaySession)
            return check;

        // clearWorld drops the queues: an entity that should leave would stay, and a sector would stay half spawned.
        const WorldStreamingStatus streaming = worldStreamingStatus();
        if (streaming.pendingFileLoads + streaming.pendingEntitySpawns + streaming.pendingEntityUnloads +
                streaming.loadingSectors > 0)
            check.refusal = "sectors are still loading or unloading";

        const WorldFileStatus status = worldFileStatus(true);
        check.unsavedEdits = status.settingsEdited || status.unsavedEntities + status.waitingEntities > 0 ||
            std::ranges::any_of(status.dirtySectors, [](const auto& coords) { return !coords.empty(); });

        check.entitiesKept = status.waitingEntities;
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            gridRuntime(gridIndex).manager.forEachSector([&](const world::WorldSector& sector)
            {
                (sector.state == world::SectorState::Loaded ? check.entitiesKept : check.entitiesOnlyInFiles) +=
                    summarizeSector(gridIndex, sector).entityCount;
            });
        }
        return check;
    }

    WorldFileStatus WorldSectorServiceImpl::worldFileStatus(bool compareContent)
    {
        WorldFileStatus status;
        status.worldMode = worldMode;
        if (!status.worldMode)
            return status;

        if (compareContent && !saveRefusal())
            refreshDirtyFromContent();

        status.name = worldDefinition.name;
        status.filePath = currentWorldPath;
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            auto& coords = status.dirtySectors[gridIndex];
            const auto& manager = gridRuntime(gridIndex).manager;
            manager.forEachSector([&coords](const world::WorldSector& sector)
            {
                // The rule of saveWorld: a sector whose file is not in memory is never written.
                if (sector.dirty && isResident(&sector))
                    coords.push_back(sector.coord);
            });
            std::ranges::sort(coords, coordLess);
        }

        // Play puts the edited world's own state aside; that is what a save after Stop writes.
        status.unsavedEntities = static_cast<uint32_t>(
            gameplaySession ? savedUnsavedSectorEntities.size() : unsavedSectorEntities.size());
        status.settingsEdited = gameplaySession ? savedWorldSettingsEdited : worldSettingsEdited;
        status.waitingEntities = static_cast<uint32_t>(pendingSectorAssignmentCount());

        if (const char* refusal = saveRefusal())
            status.saveRefusal = refusal;
        else if (hlodBaker.isRunning())
            status.saveRefusal = "an HLOD bake is in progress (finish or cancel it in the World Sectors window)";
        return status;
    }

    WorldSectorSummary WorldSectorServiceImpl::summarizeSector(uint8_t gridIndex,
                                                               const world::WorldSector& sector) const
    {
        const auto& runtime = gridRuntime(gridIndex);

        WorldSectorSummary summary;
        summary.coord = sector.coord;
        summary.state = sector.state;
        summary.ready = sector.state == world::SectorState::Loaded &&
            !runtime.pendingAsyncLoads.contains(sector.coord) &&
            !entityLoader.hasPendingLoadsForSector(gridIndex, sector.coord);
        summary.dirty = sector.dirty;
        summary.hasFile = !sector.filePath.empty();
        summary.loadFailed = runtime.failedLoads.contains(sector.coord);
        summary.incomplete = sector.state == world::SectorState::Loaded && isIncomplete(gridIndex, sector.coord);
        summary.entityCount = sector.state == world::SectorState::Loaded
            ? static_cast<uint32_t>(sector.entityUUIDs.size())
            : sector.metadata.entityCount;
        return summary;
    }

    WorldSectorContents WorldSectorServiceImpl::sectorContents(uint8_t gridIndex,
                                                               const world::SectorCoord& coord) const
    {
        WorldSectorContents contents;
        if (!worldMode || gridIndex >= gridCount())
            return contents;
        const auto* sector = gridRuntime(gridIndex).manager.getSector(coord);
        if (!sector)
            return contents;

        contents.exists = true;
        contents.summary = summarizeSector(gridIndex, *sector);
        contents.filePath = sector->filePath;

        const auto& registry = scene::EntityRegistry::getRegistry();
        contents.entities.reserve(sector->entityUUIDs.size());
        for (const uint64_t uuid : sector->entityUUIDs)
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity == entt::null)
                continue;

            WorldSectorEntity& entry = contents.entities.emplace_back();
            entry.entity = internal::toHandle(entity);
            entry.uuid = uuid;
            entry.name = scene::Entity(entity).getName();
            if (const auto* transform = registry.try_get<components::TransformComponent>(entity))
                entry.isStatic = transform->isStatic;
        }
        return contents;
    }

    EntitySectorInfo WorldSectorServiceImpl::entitySectorInfo(entt::entity entity)
    {
        const auto& registry = scene::EntityRegistry::getRegistry();
        const auto uuidOf = [&registry](entt::entity owner) -> uint64_t
        {
            const auto* component = registry.try_get<components::UUIDComponent>(owner);
            return component ? component->id.getValue() : 0;
        };

        EntitySectorInfo info;
        const entt::entity root = rootEntityOf(entity);
        info.root = internal::toHandle(root);
        info.uuid = uuidOf(entity);
        if (!worldMode)
            return info;

        const auto traits = world::readEntityStreamingTraits(scene::Entity(root));
        if (traits.managedBySeparateSystem || root == sceneGraph->GetRoot().getHandle())
        {
            info.membership = SectorMembership::NotStreamed;
            return info;
        }
        if (!traits.spatiallyLoaded)
        {
            info.membership = SectorMembership::AlwaysLoaded;
            return info;
        }

        const uint64_t rootUuid = uuidOf(root);
        const uint8_t gridIndex = findEntityGrid(rootUuid);
        if (gridIndex < gridCount())
        {
            info.membership = SectorMembership::Sector;
            info.gridIndex = gridIndex;
            info.coord = gridRuntime(gridIndex).manager.getEntitySector(rootUuid);
            return info;
        }

        std::lock_guard lock(pendingAssignmentsMutex);
        if (const auto pending = std::ranges::find(pendingAssignments, rootUuid, &PendingSectorAssignment::uuid);
            pending != pendingAssignments.end())
        {
            info.membership = SectorMembership::Waiting;
            info.mayBeInFile = pending->cameWithScene;
        }
        return info;
    }

    WorldStreamingStatus WorldSectorServiceImpl::worldStreamingStatus()
    {
        WorldStreamingStatus status;
        status.worldMode = worldMode;
        if (!status.worldMode)
            return status;

        status.streamingActive = isStreamingActive();
        status.paused = primaryRuntime().streamer.isPaused(); // SetStreamingPausedCommand pauses every grid
        status.settled = quietStreamingPasses >= kSettledPasses &&
            (!status.streamingActive || status.paused || !streamingOriginMoved());
        status.testCentre = testStreamingCentre.has_value();
        status.centre = testStreamingCentre.value_or(lastStreamingOrigin);
        {
            std::lock_guard lock(streamingSourcesMutex);
            status.scriptSources = static_cast<uint32_t>(streamingSources.size());
        }

        status.pendingEntitySpawns = static_cast<uint32_t>(entityLoader.pendingLoadCount());
        status.pendingEntityUnloads = static_cast<uint32_t>(entityLoader.pendingUnloadCount());
        status.pendingHlodLoads = static_cast<uint32_t>(pendingHlodLoads.size());
        status.pendingAssignments = static_cast<uint32_t>(pendingSectorAssignmentCount());
        status.heldActions = heldStreamingActions;

        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            const auto& runtime = gridRuntime(gridIndex);
            status.pendingFileLoads += static_cast<uint32_t>(runtime.pendingAsyncLoads.size());
            status.burstFramesRemaining = std::max(
                status.burstFramesRemaining, static_cast<uint32_t>(runtime.streamer.getBurstFramesRemaining()));

            runtime.manager.forEachSector([&status](const world::WorldSector& sector)
            {
                ++status.totalSectors;
                if (sector.dirty && isResident(&sector))
                    ++status.dirtySectors;

                switch (sector.state)
                {
                case world::SectorState::Loaded: ++status.loadedSectors; break;
                case world::SectorState::Loading: ++status.loadingSectors; break;
                case world::SectorState::Prefetching: ++status.prefetchingSectors; break;
                case world::SectorState::Prefetched: ++status.prefetchedSectors; break;
                case world::SectorState::Unloaded:
                case world::SectorState::Unloading: break;
                }
            });

            for (const auto& [coord, attempts] : runtime.failedLoads)
                status.failedSectors.emplace_back(gridIndex, coord);
        }
        std::ranges::sort(status.failedSectors, [](const auto& a, const auto& b)
                          { return a.first != b.first ? a.first < b.first : coordLess(a.second, b.second); });
        return status;
    }

    bool WorldSectorServiceImpl::setTestStreamingCentre(const std::optional<glm::vec3>& position)
    {
        if (!worldMode)
            return false;
        if (position)
        {
            const bool finite = std::isfinite(position->x) && std::isfinite(position->y) && std::isfinite(position->z);
            if (!finite || !world::isWithinAddressableExtent(*position, primaryRuntime().manager.getConfig()))
                return false;
        }

        testStreamingCentre = position;
        lastSourcePositionsForVelocity.erase(0); // a jump, not a camera flying there
        restartSettling();
        return true;
    }

    bool WorldSectorServiceImpl::isStreamingActive() const
    {
        if (gameplaySession)
            return true;
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            if (getEffectiveStreamingConfig(gridIndex).editModeStreaming)
                return true;
        }
        return false;
    }

    bool WorldSectorServiceImpl::hasStreamingWork()
    {
        if (entityLoader.pendingLoadCount() > 0 || entityLoader.pendingUnloadCount() > 0)
            return true;

        // Only a streaming pass ends a burst or polls the HLOD reads.
        const bool active = isStreamingActive();
        for (const auto& grid : grids)
        {
            if (!grid->pendingAsyncLoads.empty() || (active && grid->streamer.isBursting()))
                return true;
        }
        if (active && worldDefinition.hlodConfig.enabled && !pendingHlodLoads.empty())
            return true;

        if (gameplaySession)
            return false; // Play assigns nothing

        // One that gave up on its sector's file waits for the user, not for a frame.
        std::lock_guard lock(pendingAssignmentsMutex);
        return std::ranges::any_of(pendingAssignments, [](const PendingSectorAssignment& pending)
                                   { return pending.loadAttempts <= kMaxSectorLoadAttempts; });
    }
}
