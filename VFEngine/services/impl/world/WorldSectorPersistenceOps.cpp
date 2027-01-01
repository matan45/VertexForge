#include "WorldSectorServiceImpl.hpp"
#include "SectorEntitySubtree.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "components/Components.hpp"
#include "world/WorldSectorSerialization.hpp"
#include "world/WorldDefinitionSerialization.hpp"
#include "world/SectorAssignment.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/render/HLODMeshEvents.hpp"
#include "../../events/world/WorldInspectionEvents.hpp"
#include "scene/EntityRegistry.hpp"
#include "asset/AssetMetadataRecovery.hpp"
#include "resource/AtomicFileWriter.hpp"
#include "resource/VFSHelpers.hpp"
#include "resource/VirtualFileSystem.hpp"
#include "serialization/SerializationFileAccess.hpp"
#include "../common/ProjectPaths.hpp"
#include "print/Log.hpp"
#include <algorithm>
#include <filesystem>
#include <cwctype>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>

namespace
{
    // VK-1845: why a sector is not written over its file.
    constexpr std::string_view incompleteReason =
        "an entity of its file could not be read (see the errors above), and a save would drop it from the file. Fix the "
        "cause, then unload the sector and load it again; that gives up its unsaved edits.";

    // Any case: Windows opens Island.VFWORLD as Island.vfworld.
    bool hasExtension(const std::filesystem::path& path, std::wstring_view extension)
    {
        const std::wstring actual = path.extension().wstring();
        return std::ranges::equal(actual, extension, {},
                                  [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    }
}

namespace services
{
    std::string WorldSectorServiceImpl::otherWorldInFolder(const std::filesystem::path& worldPath)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        for (fs::directory_iterator it(worldPath.parent_path(), ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code entryError;
            if (!it->is_regular_file(entryError) || !hasExtension(it->path(), L".vfworld"))
                continue;
            if (!fs::equivalent(it->path(), worldPath, entryError)) // not by name: the path may use another case
                return it->path().filename().string();
        }
        return {};
    }

    std::string WorldSectorServiceImpl::createWorldRefusal(const std::filesystem::path& worldPath)
    {
        namespace fs = std::filesystem;

        // VK-1845: every world writes <folder>/sectors/<name by coordinate>, so two worlds in one folder replace each
        // other's files. A folder that cannot be read protects nothing here: saving into it reports its own error.
        if (const std::string other = otherWorldInFolder(worldPath); !other.empty())
            return "the folder already holds the world '" + other + "'";

        std::error_code ec;
        for (fs::directory_iterator it(worldPath.parent_path() / "sectors", ec), end; !ec && it != end;
             it.increment(ec))
        {
            std::error_code entryError;
            if (it->is_regular_file(entryError) && hasExtension(it->path(), L".vfsector"))
                return "the folder already holds the sector files of a world, in 'sectors'";
        }
        return {};
    }

    bool WorldSectorServiceImpl::createWorld(const std::string& name, const std::string& filePath,
                                              const world::SectorConfig& sectorConfig,
                                              const world::SectorStreamingConfig& streamingConfig)
    {
        // Creating a world saves it, and Play has only gameplay positions to save.
        if (gameplaySession)
        {
            vfLogError("Cannot create a world in Play mode: stop Play first");
            return false;
        }
        // The save below refuses for it too, but by then the open world is gone.
        if (hlodBaker.isRunning())
        {
            vfLogError("Cannot create a world: an HLOD bake is still running (cancel it, or wait until it has stopped)");
            return false;
        }

        // Two domains, deliberately: currentWorldPath stays resolved because everything derived
        // from it does file IO, while the copy tagged onto the scene is project-relative so it
        // still names the right world on a player's machine.
        const std::string worldPath = resolveProjectPath(filePath);

        if (const std::string refusal = createWorldRefusal(worldPath); !refusal.empty())
        {
            vfLogError("Cannot create the world '{}': {}. Pick a folder of its own.", worldPath, refusal);
            return false;
        }
        std::error_code existsError;
        const bool replacesFile = std::filesystem::exists(worldPath, existsError);
        const std::vector<uint8_t> replacedFile =
            replacesFile ? resource::readFileBytes(worldPath) : std::vector<uint8_t>{};
        if (replacesFile && replacedFile.empty() && std::filesystem::file_size(worldPath, existsError) != 0)
        {
            vfLogError("Cannot create the world '{}': the file that it would replace cannot be read, so it could not be "
                       "written back after a failure.", worldPath);
            return false;
        }

        writeRebakes(); // of the world before this one

        // VK-1591: same coord-collision hazard as loadWorld — never carry blobs across worlds
        // VK-1592: drainSectorLoads, not a bare AsyncLoadQueue::drain — a request still queued in
        // the scheduler has no worker behind it and would block the main thread forever.
        drainSectorLoads();
        drainHlodLoads();
        releaseAllHLODProxies(); // VK-1955: the far view of the world before this one
        clearStreamingResidency();

        // VK-1599: a world is created with exactly one grid. Extra grids are added afterwards from
        // the World Sectors window - the creation wizard stays a single-grid affair, which is also
        // what keeps a brand-new world's .vfworld free of a "grids" key.
        worldDefinition = {};
        worldDefinition.name = name;
        worldDefinition.primaryGrid().sectorConfig = sectorConfig;
        worldDefinition.primaryGrid().streamingConfig = streamingConfig;
        // Clamp, but deliberately do NOT normalize: the creation wizard passes prefetchRadius
        // through as the 0 sentinel and that has to survive into the .vfworld.
        world::sanitizeSectorConfig(worldDefinition.primaryGrid().sectorConfig);
        world::sanitizeStreamingConfig(worldDefinition.primaryGrid().streamingConfig);

        // Rebuilds the runtime list from the definition above, clearing every manager on the way.
        rebuildGridRuntimes();

        // VK-1846: the root sweep below assigns every entity, queued or not.
        clearPendingSectorAssignments();
        playRestorePending = false;
        forgetSavedState();
        worldSettingsEdited = false;

        // VK-1595: a new world starts from its own config - a session override tuned against the
        // previous world must not silently govern this one.
        resetStreamingSessionState();
        applyEffectiveStreamingConfig();
        primaryRuntime().streamer.setEnabled(true);

        worldMode = true;
        currentWorldPath = worldPath;

        tagSceneRoot(worldPath);

        // Assign existing entities to sectors. The decision skips terrain/water/IBL/camera (they
        // have their own systems) and, since VK-1597, anything the user pinned as not spatially
        // loaded — those stay scene-graph children and are persisted by the scene file.
        for (auto& child : sceneGraph->GetRoot().getChildren())
        {
            // A brand-new world has exactly one grid, so every spatial entity lands on it - but
            // route through the grid-aware resolver anyway, so an entity carrying a
            // StreamingPolicyComponent from a previous world does not silently resolve against
            // the wrong sector size.
            const auto assignment = resolveEntityAssignment(child);
            if (!assignment.isSpatial())
                continue;

            gridRuntime(assignment.gridIndex)
                .manager.assignEntityToSector(child.getUUID().getValue(), assignment.coord);
        }

        // The entities are already live in the scene, so every sector is Loaded.
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            gridRuntime(gridIndex).manager.forEachSector([&](world::WorldSector& sector)
            {
                sector.state = world::SectorState::Loaded;
            });
        }

        // VK-1590: the scene being converted is already fully populated, so its cross-entity
        // references never pass through the sector spawn path. Register them once here.
        rescanEntityReferences();

        if (!saveWorld())
        {
            // VK-1845: saveWorld logged why. Do not leave a world that has no files. The folder held no sector files
            // before (createWorldRefusal), so all of these are from this call, also when there was a .vfworld.
            std::error_code ec;
            // The new .vfworld may be written although a sector was not. It names the sector files, so it goes first.
            std::string error;
            const bool worldFileUndone = replacesFile
                ? resource::readFileBytes(worldPath) == replacedFile ||
                      resource::writeFileAtomically(
                          worldPath, {reinterpret_cast<const char*>(replacedFile.data()), replacedFile.size()}, error)
                : std::filesystem::remove(worldPath, ec) || !ec;
            if (worldFileUndone)
            {
                for (const auto& [coord, storedPath] : worldDefinition.primaryGrid().sectorFilePaths)
                    std::filesystem::remove(resolveProjectPath(storedPath), ec);
            }
            else
            {
                vfLogError("The world file '{}' could not be put back as it was before: {}. The new sector files beside it "
                           "stay.", worldPath, replacesFile ? error : ec.message());
            }
            const std::string closedBefore = closedWorldPath;
            clearWorld();
            closedWorldPath = closedBefore; // the scene still has its entities
            return false;
        }

        // VK-1845: the terrain and the ocean follow the sectors from here on, as after loadWorld.
        ::events::world::WorldLoadedNotification notif;
        notif.worldPath = worldPath;
        ::events::EventDispatcher::instance().publish(notif);
        return true;
    }

    const char* WorldSectorServiceImpl::saveRefusal() const
    {
        // In Play the scene holds gameplay positions, and after Stop it still does until the restore ran.
        if (gameplaySession)
            return "Play mode is running, and its positions must not reach the world files (stop Play first)";
        if (playRestorePending)
            return "the scene from before Play is still being restored (try again when it is back)";
        return nullptr;
    }

    components::WorldSectorComponent& WorldSectorServiceImpl::tagSceneRoot(const std::string& worldPath)
    {
        auto& root = sceneGraph->GetRoot();
        auto& tag = root.hasComponent<components::WorldSectorComponent>()
                        ? root.getComponent<components::WorldSectorComponent>()
                        : root.addOrReplaceComponent<components::WorldSectorComponent>();
        if (tag.worldFilePath.empty() || resolveProjectPath(tag.worldFilePath) != worldPath)
            tag = {toProjectRelativePath(worldPath), {}};
        return tag;
    }

    void WorldSectorServiceImpl::openSavedSectors()
    {
        if (gameplaySession || isStreamingActive())
            return;

        // A copy: loading publishes.
        const auto openSectors = sceneGraph->GetRoot().getComponent<components::WorldSectorComponent>().openSectors;
        for (const auto& open : openSectors)
        {
            if (open.gridIndex >= gridCount())
                continue;
            const world::SectorCoord coord(open.x, open.z);
            const auto* sector = gridRuntime(open.gridIndex).manager.getSector(coord);
            if (sector && !sector->filePath.empty()) // the world may have changed since
                loadSector(open.gridIndex, coord);
        }
    }

    std::string WorldSectorServiceImpl::openScenePath()
    {
        try
        {
            return ::events::EventDispatcher::instance().query(::events::scene::GetCurrentScenePathQuery{});
        }
        catch (const std::exception&)
        {
            return {}; // only the editor answers it
        }
    }

    bool WorldSectorServiceImpl::saveSceneFile(const std::string& scenePath)
    {
        ::events::scene::SaveSceneCommand save;
        save.filePath = scenePath;
        return ::events::EventDispatcher::instance().execute(save);
    }

    bool WorldSectorServiceImpl::saveWorldAndScene()
    {
        const std::string scenePath = openScenePath();
        if (worldMode && !scenePath.empty())
            return saveSceneFile(scenePath);

        if (!saveWorld())
            return false;
        vfLogWarning("The world is saved, but the scene has no file yet. Save the scene too: only its file holds the "
                     "entities that are in no sector, and the name of the world.");
        return true;
    }

    std::unordered_set<uint64_t> WorldSectorServiceImpl::prepareSceneFile()
    {
        if (!worldMode || saveRefusal())
            return {};
        // An entity that is about to go must not be saved in a place it was moved to meanwhile.
        finishEntityUnloads();
        refreshDirtyFromContent(); // component edits set no dirty flag
        std::unordered_set<uint64_t> held = rootsHeldBySectorFiles();

        std::vector<uint64_t> others;
        for (const auto& child : sceneGraph->GetRoot().getChildren())
        {
            if (const uint64_t uuid = child.getUUID().getValue(); !held.contains(uuid))
                others.push_back(uuid);
        }
        const std::vector<uint64_t> inSceneFile = expandLiveUUIDs(others);
        sceneFileEntities = {inSceneFile.begin(), inSceneFile.end()};
        return held;
    }

    std::unordered_set<uint64_t> WorldSectorServiceImpl::rootsHeldBySectorFiles()
    {
        auto& openSectors = tagSceneRoot(currentWorldPath).openSectors;
        openSectors.clear();
        std::unordered_set<uint64_t> listedInLoaded;
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            gridRuntime(gridIndex).manager.forEachSector([&](const world::WorldSector& sector)
            {
                if ((sector.state == world::SectorState::Loaded || sector.state == world::SectorState::Loading) &&
                    !sector.filePath.empty())
                    openSectors.push_back({gridIndex, sector.coord.x, sector.coord.z});
                if (sector.state == world::SectorState::Loaded)
                    listedInLoaded.insert(sector.entityUUIDs.begin(), sector.entityUUIDs.end());
            });
        }
        std::ranges::sort(openSectors, {}, [](const components::WorldSectorComponent::OpenSector& open)
                          { return std::tuple(open.gridIndex, open.z, open.x); });

        std::unordered_set<uint64_t> held;
        const auto& registry = scene::EntityRegistry::getRegistry();
        const auto* children = registry.try_get<components::ChildrenComponent>(sceneGraph->GetRoot().getHandle());
        if (!children)
            return held;
        for (const entt::entity child : children->children)
        {
            const auto* uuidComp = registry.valid(child) ? registry.try_get<components::UUIDComponent>(child) : nullptr;
            if (!uuidComp)
                continue;
            const uint64_t uuid = uuidComp->id.getValue();
            const uint8_t gridIndex = findEntityGrid(uuid);
            if (gridIndex >= gridCount())
                continue;
            const auto& manager = gridRuntime(gridIndex).manager;
            const auto* sector = manager.getSector(manager.getEntitySector(uuid));
            if (!sector)
                continue;
            // A save of a loaded sector writes what its list names, not what is only mapped to it.
            const bool loaded = sector->state == world::SectorState::Loaded;
            const bool listed = loaded ? listedInLoaded.contains(uuid)
                                       : std::ranges::find(sector->entityUUIDs, uuid) != sector->entityUUIDs.end();
            if ((listed || !loaded) && world::sectorFileHolds(*sector, listed))
                held.insert(uuid);
        }
        return held;
    }

    bool WorldSectorServiceImpl::saveWorld(bool sceneSaved)
    {
        if (!worldMode)
        {
            vfLogError("Cannot save world: not in world mode");
            return false;
        }

        if (const char* refusal = saveRefusal())
        {
            vfLogError("Cannot save world: {}", refusal);
            return false;
        }

        // VK-1594: the async HLOD bake holds an immutable snapshot of the sector file list and its
        // workers are reading those .vfsector files right now. Saving would rewrite them mid-read
        // and produce proxies baked from a mix of old and new geometry, so refuse rather than try
        // to make the two concurrent. The bake is an explicit, cancellable user action.
        if (hlodBaker.isRunning())
        {
            vfLogError("Cannot save world: an HLOD bake is in progress (cancel it first)");
            return false;
        }

        const std::string path = currentWorldPath;
        if (path.empty())
        {
            vfLogError("Cannot save world: no file path specified");
            return false;
        }

        std::filesystem::path worldDir = std::filesystem::path(path).parent_path();
        std::filesystem::path sectorsDir = worldDir / "sectors";
        std::error_code directoryError;
        std::filesystem::create_directories(sectorsDir, directoryError);
        if (directoryError)
        {
            vfLogError("Cannot save world: the folder '{}' could not be created: {}", sectorsDir.string(),
                       directoryError.message());
            return false;
        }

        finishEntityUnloads(); // see prepareSceneFile

        // VK-1846: entities created since the last update() join their sectors in this save.
        drainPendingSectorAssignments();

        // VK-1597: the authoritative half of the streaming-policy migration, and the ticket's own
        // "migrates it out on next Save World". The notification path only covers the inspector
        // checkbox; the component can also arrive via a script or undo, or be added after the
        // entity's deferred assignment was drained (VK-1846).
        // Runs BEFORE the save loop so the dirtied sectors it produces are written this pass.
        reconcileAlwaysLoadedEntities();

        // VK-1845: component edits set no dirty flag.
        refreshDirtyFromContent();

        // After the reconcile: it queues an entity whose sector is not in memory.
        if (const size_t waiting = pendingSectorAssignmentCount(); waiting > 0)
        {
            vfLogWarning("[WorldSector] {} new or moved entities are not in a sector file yet: their sector is still "
                         "loading, or its file could not be read. The scene file keeps them until then.",
                         waiting);
        }

        // VK-1599: every grid writes into the same sectors/ directory; the filenames are what keep
        // them apart (world::sectorFileName prefixes grids 1+ with g<N>_). Only the PRIMARY grid
        // can have HLOD bakes to invalidate.
        std::vector<world::SectorCoord> staleHLODs;
        std::vector<std::pair<uint8_t, world::SectorCoord>> writtenSectors;
        size_t failedSectors = 0;
        size_t refusedSectors = 0;
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
            auto& gridPaths = worldDefinition.grid(gridIndex).sectorFilePaths;

            gridRuntime(gridIndex).manager.forEachSector([&](world::WorldSector& sector)
            {
                // VK-1591: a Prefetching/Prefetched sector holds bytes, not entities. Its
                // entityUUIDs is deliberately empty, and saveSector rebuilds content by resolving
                // those UUIDs against EntityRegistry - saving one would overwrite a good .vfsector
                // with an empty one. Load-bearing, not belt-and-braces: assignEntityToSector
                // dirties a sector unconditionally, so a dynamic entity wandering into a
                // prefetched coord would otherwise pull it into this loop.
                if (sector.state == world::SectorState::Prefetching ||
                    sector.state == world::SectorState::Prefetched)
                    return;

                // VK-1846: the same rule for every sector whose file is not in memory, e.g. a dirty
                // one the user unloaded: its live entities are at most its dynamic leftovers.
                if (!isResident(&sector))
                    return;

                // VK-1845: never saved and nothing to save, e.g. unloading it gave up its only entities. A sector
                // whose last entity was deleted is dirty, so it is still written.
                if (!sector.dirty && sector.filePath.empty() && sector.entityUUIDs.empty() && sector.dataLayers.empty())
                    return;

                // VK-1953: a file that still has a copy of an entity that lives elsewhere is written without it.
                const bool incomplete = isIncomplete(gridIndex, sector.coord);
                const bool onlyCleans = !sector.dirty && !incomplete && hasStaleCopy(gridIndex, sector.coord);
                if (sector.dirty || sector.filePath.empty() || onlyCleans)
                {
                    if (incomplete)
                    {
                        vfLogError("[WorldSector] Sector ({},{}) on grid {} was not saved: {}", sector.coord.x,
                                   sector.coord.z, static_cast<int>(gridIndex), incompleteReason);
                        ++refusedSectors;
                        return;
                    }

                    std::string sectorPath =
                        (sectorsDir / world::sectorFileName(gridIndex, sector.coord)).string();

                    // VK-1955: a light, a script or a name does not change what a bake shows. A sector without a file
                    // had nothing in the bake.
                    const bool compareHLOD = gridIndex == world::kPrimaryGridIndex && isInHLODBake(sector.coord);
                    const auto bakedSources = !compareHLOD || sector.filePath.empty()
                                                  ? std::vector<std::string>{}
                                                  : savedHLODSources(sector.filePath);
                    if (world::WorldSectorSerialization::saveSector(sector, sectorPath))
                    {
                        warnAboutMissingPlugins(gridIndex, sector);
                        writtenSectors.emplace_back(gridIndex, sector.coord);
                        sector.filePath = sectorPath;
                        // Only the serialized copy is relativized — sector.filePath keeps doing IO
                        gridPaths[sector.coord] = toProjectRelativePath(sectorPath);

                        if (compareHLOD && (!bakedSources || bakedSources != savedHLODSources(sectorPath)))
                            staleHLODs.push_back(sector.coord);
                    }
                    else
                    {
                        // Its entities are in no file or an old one: the next Save World must write it.
                        sector.dirty = true;
                        ++failedSectors;
                    }
                }
            });
        }
        updateStaleCopies(writtenSectors, sceneSaved); // before the next line forgets where the entities were
        rememberSavedSectors(writtenSectors);
        if (failedSectors > 0)
        {
            vfLogError("[WorldSector] {} sector files could not be written (the lines above say why). Those sectors "
                       "stay unsaved; run Save World again.", failedSectors);
        }

        for (const auto& coord : staleHLODs)
            markHLODStale(coord);

        bool result = world::WorldDefinitionSerialization::save(worldDefinition, path);
        if (!result)
        {
            // The .vfworld on disk does not know what was just written, a new sector file least of all. Dirty again, so
            // the scene file keeps these entities and the next save writes everything.
            for (const auto& [gridIndex, coord] : writtenSectors)
                gridRuntime(gridIndex).manager.getSector(coord)->dirty = true;
        }

        if (result)
        {
            // VK-1846: these are in a .vfsector now, so a reload finds them by itself. VK-1845: not one that outlived
            // its sector before a save: the sector is not in memory, so it was not written.
            std::erase_if(unsavedSectorEntities, [this](uint64_t uuid)
            {
                const uint8_t gridIndex = findEntityGrid(uuid);
                if (gridIndex >= gridCount())
                    return true;
                const auto& manager = gridRuntime(gridIndex).manager;
                const auto* sector = manager.getSector(manager.getEntitySector(uuid));
                const auto saved = savedEntities.find(uuid);
                return !sector || (!sector->dirty && saved != savedEntities.end() && saved->second.inFile);
            });

            if (failedSectors > 0 || refusedSectors > 0)
                return false;
            worldSettingsEdited = false;
            rebakesUnwritten = false;

            asset::refreshAssetMeta(path, resource::AssetType::World, path);
        }

        return result;
    }

    bool WorldSectorServiceImpl::loadWorld(const std::string& rawFilePath)
    {
        // The scene stores a project-relative world path; the file dialog hands back an absolute
        // one. Both land here, so resolve into the IO domain the rest of this function works in.
        const std::string filePath = resolveProjectPath(rawFilePath);

        writeRebakes(); // of the world before this one

        // VK-1846: Stop opens the world again. Entities assigned since the last Save World (or still
        // waiting) are not in its files, so queue them again below. For any other world they mean nothing.
        std::vector<uint64_t> unsavedEntities;
        if (playRestorePending)
        {
            stashPendingSectorAssignments();
            unsavedEntities.assign(unsavedSectorEntities.begin(), unsavedSectorEntities.end());
        }

        // Stop brings the edited world back as it was, not as its files have it: they lack every edit
        // since the last Save World (moved, changed and deleted entities, data layers, world settings).
        std::vector<world::WorldSectorManager> restoredSectors;
        if (playRestorePending && editedWorldIsBack(filePath))
            restoredSectors = std::exchange(editedSectors, {});
        playRestorePending = false;

        world::WorldDefinition newDef;
        if (!restoredSectors.empty())
            newDef = std::move(savedWorldDefinition);
        else if (!world::WorldDefinitionSerialization::load(filePath, newDef))
            return false;

        clearPendingSectorAssignments();

        // VK-1845: Stop brings back the edited world with files nobody wrote to in Play, so what they hold is still
        // known. A world a script opens in Play must not clear that.
        if (restoredSectors.empty() && !gameplaySession)
            forgetSavedState();
        worldSettingsEdited = !restoredSectors.empty() && savedWorldSettingsEdited;

        // VK-1591: prefetch blobs are keyed on a bare SectorCoord, so without this the new world's
        // (0,0) would activate the previous world's cached bytes. Drain first — an in-flight read
        // would otherwise land in a later poll and be attributed to the new world's sector.
        // VK-1592: drainSectorLoads (not a bare drain) or an undispatched request hangs the main
        // thread; drainHlodLoads applies the same cross-world argument to .vfHLOD proxy reads.
        drainSectorLoads();
        drainHlodLoads();
        releaseAllHLODProxies(); // VK-1955: the far view of the world before this one
        clearStreamingResidency();

        worldDefinition = newDef;
        // VK-1599: one runtime per grid the file declares, each configured from its own block.
        rebuildGridRuntimes();

        // VK-1595: same reasoning as createWorld - the loaded world governs itself, so any session
        // override tuned against the previous one is dropped and the streamer is unpaused.
        resetStreamingSessionState();
        // After Stop it is the same world: what was tuned before or during Play goes on.
        const auto keptOverrides = std::exchange(stoppedOverrides, {});
        if (!restoredSectors.empty())
        {
            for (size_t i = 0; i < std::min(grids.size(), keptOverrides.size()); ++i)
                grids[i]->streamingConfigOverride = keptOverrides[i];
        }
        applyEffectiveStreamingConfig();
        for (auto& grid : grids)
            grid->streamer.setEnabled(true);

        worldMode = true;
        currentWorldPath = filePath;

        std::vector<std::pair<uint8_t, world::SectorCoord>> residentSectors;
        std::vector<std::pair<uint8_t, world::SectorCoord>> interruptedLoads; // they still loaded when Play started
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
        {
        auto& manager = gridRuntime(gridIndex).manager;
        if (gridIndex < restoredSectors.size())
        {
            manager = std::move(restoredSectors[gridIndex]);
            manager.forEachSector([&](world::WorldSector& sector)
            {
                if (sector.state == world::SectorState::Loaded)
                    residentSectors.emplace_back(gridIndex, sector.coord);
                else if (sector.state == world::SectorState::Loading)
                    interruptedLoads.emplace_back(gridIndex, sector.coord);
                // Until activateResidentSector below: on WorldLoadedNotification the terrain and the
                // ocean queue the tiles of every Loaded sector, and they do it again on activation.
                sector.state = world::SectorState::Unloaded;
            });
            continue;
        }
        for (const auto& [coord, storedSectorPath] : worldDefinition.grid(gridIndex).sectorFilePaths)
        {
            // Stored relative to the project; resolves to a loose file in the editor and to an
            // "Assets/..." archive key in a shipped game
            const std::string sectorPath = resolveProjectPath(storedSectorPath);

            auto& sector = manager.getOrCreateSector(coord);
            sector.filePath = sectorPath;
            sector.state = world::SectorState::Unloaded;

            // Pre-cache metadata from binary header (44 bytes, fast)
            if (!world::WorldSectorSerialization::readSectorMetadata(sectorPath, sector.metadata))
            {
                // No parseable binary header: a JSON-format .vfsector (the debug writer produces
                // one), a truncated file, or one created after this scan. estimatedMemory then
                // stays 0 - and 0 is exactly what the prefetch pool CHARGES for admitting the
                // sector, so every such sector is free and maxPrefetchBytes stops bounding
                // anything at all.
                //
                // The blob cache holds the RAW FILE, so its size on disk is the exact cost, not an
                // estimate. Same locate() the header read above already tried, so this costs
                // nothing extra and works for uncompressed archive entries too. A compressed entry
                // has no physical location and keeps a 0 estimate; refreshStreamingPools' trim of
                // an over-budget prefetch pool is what bounds that case.
                sector.metadata = {};
                if (const auto location = serialization::locateSerializationFile(sectorPath))
                    sector.metadata.estimatedMemory = location->size;
            }

            // Restore the HLOD bake if one exists (the path isn't stored in the world
            // definition; GenerateHLODCommand uses this naming convention).
            //
            // VK-1599: the primary grid only. HLOD is bound to it, so a grid-1 sector can never
            // have a bake - probing would be a pointless VFS lookup per sector, and a stray
            // sector_g1_..._hlod0.vfHLOD left behind by hand would be adopted as if it were real.
            if (gridIndex != world::kPrimaryGridIndex)
                continue;

            std::string hlodPath = sectorPath;
            if (auto dotPos = hlodPath.rfind('.'); dotPos != std::string::npos)
                hlodPath = hlodPath.substr(0, dotPos);
            hlodPath += "_hlod0.vfHLOD";
            if (resource::VirtualFileSystem::instance().exists(hlodPath))
                sector.hlodFilePath = hlodPath;
        }
        }

        // VK-1590: register references held by entities that were already in the scene before
        // the world opened — they never go through the sector spawn path.
        rescanEntityReferences();

        if (restoredSectors.empty())
        {
            // VK-1946: a scene brings its terrain before its world. After Stop nothing about the two has changed.
            alignPrimaryGridToTerrain(activeTerrainTileSize());

            // VK-1950: what the scene brought along joins its sector: an entity that waited for it, one whose sector could
            // not be saved, a copy in a scene from before VK-1950. The drain loads the sector, and the live one wins
            // (adoptLiveEntity).
            queueRootEntities();
        }
        else
        {
            // VK-1846: dead UUIDs drop out in the drain. A restored sector lists its own already.
            for (const uint64_t uuid : unsavedEntities)
            {
                if (findEntityGrid(uuid) < gridCount())
                    unsavedSectorEntities.insert(uuid);
                else
                    queueSectorAssignment(uuid);
            }
            // The scene from before Play has what was put under these entities in their last frames.
            unloadingSubtrees = std::exchange(interruptedSubtrees, {});
            for (const auto& unload : std::exchange(interruptedUnloads, {}))
            {
                for (const uint64_t uuid : unload.uuids)
                    releaseArrivals(scene::EntityRegistry::findByUUID(uuid));
                queueEntityUnload(unload.gridIndex, unload.coord, unload.uuids);
            }
        }

        // VK-1955: a save bakes the cells that it made stale again, also when Play came in between. An open bakes none: it
        // would change files that nobody edited.
        if (restoredSectors.empty() && !gameplaySession)
            hlodRegenQueue.clear();

        tagSceneRoot(filePath);

        ::events::world::WorldLoadedNotification notif;
        notif.worldPath = filePath;
        ::events::EventDispatcher::instance().publish(notif);

        if (!residentSectors.empty())
        {
            for (const auto& [gridIndex, coord] : residentSectors)
                activateResidentSector(gridIndex, coord);
            for (auto& grid : grids)
                grid->streamer.setEnabled(true); // reseed: the streamer did not load these
        }
        for (const auto& [gridIndex, coord] : interruptedLoads)
            loadSector(gridIndex, coord);

        return true;
    }

    bool WorldSectorServiceImpl::editedWorldIsBack(const std::string& worldPath) const
    {
        namespace fs = std::filesystem;
        // As paths: the same file may be spelled with either slash.
        if (editedSectors.empty() ||
            fs::path(worldPath).lexically_normal() != fs::path(savedWorldPath).lexically_normal())
            return false;

        bool allAlive = true;
        for (const auto& edited : editedSectors)
        {
            edited.forEachSector([&allAlive](const world::WorldSector& sector)
            {
                if (sector.state != world::SectorState::Loaded)
                    return;
                for (const uint64_t uuid : sector.entityUUIDs)
                    allAlive = allAlive && scene::EntityRegistry::findByUUID(uuid) != entt::null;
            });
        }
        return allAlive;
    }

    uint8_t WorldSectorServiceImpl::addGrid(const std::string& name,
                                            const world::SectorConfig& sectorConfig,
                                            const world::SectorStreamingConfig& streamingConfig)
    {
        if (worldDefinition.grids.size() >= world::kMaxGrids)
        {
            vfLogError("Cannot add grid '{}': a world may declare at most {} grids.",
                       name, static_cast<int>(world::kMaxGrids));
            return world::kMaxGrids;
        }

        world::GridDefinition definition;
        definition.name = name.empty() ? "Grid" : name;
        definition.sectorConfig = sectorConfig;
        definition.streamingConfig = streamingConfig;
        world::sanitizeSectorConfig(definition.sectorConfig);
        // Sanitize, not normalize: this definition is serialized, and normalizing would resolve the
        // prefetchRadius == 0 sentinel into a literal. It bit hardest here - the Add Grid UI has no
        // prefetch field at all, so the incoming value is ALWAYS the default 0 and this line always
        // baked it. createWorld, which never normalized, is the correct precedent.
        world::sanitizeStreamingConfig(definition.streamingConfig);
        worldDefinition.grids.push_back(std::move(definition));

        // Appending a runtime rather than rebuilding: the other grids may have sectors resident and
        // reads in flight, and rebuildGridRuntimes deliberately keeps nothing. `grids` holds
        // unique_ptrs precisely so this push_back cannot move the live GridRuntimes.
        auto runtime = std::make_unique<GridRuntime>();
        runtime->manager.setConfig(worldDefinition.grids.back().sectorConfig);
        runtime->streamer.setConfig(worldDefinition.grids.back().streamingConfig);
        runtime->streamer.setEnabled(worldMode);
        grids.push_back(std::move(runtime));
        perGridActions.resize(grids.size());
        worldSettingsEdited = true;
        restartSettling();

        return static_cast<uint8_t>(grids.size() - 1);
    }

    std::string WorldSectorServiceImpl::removeGrid(uint8_t gridIndex)
    {
        if (gridIndex == world::kPrimaryGridIndex)
            return "The Default grid cannot be removed - terrain, ocean, navmesh and HLOD are bound to it.";
        if (gridIndex >= gridCount())
            return "No such grid.";
        if (gameplaySession)
            return "Stop play mode before removing a grid.";

        // Refuse rather than silently orphan: the .vfsector files are the only copy of those
        // entities' data. Re-assign them to another grid (or delete them) first.
        if (!worldDefinition.grid(gridIndex).sectorFilePaths.empty())
        {
            return "This grid still owns sector files. Move its entities to another grid and "
                   "Save World first.";
        }

        bool hasEntities = false;
        gridRuntime(gridIndex).manager.forEachSector([&](const world::WorldSector& sector)
        {
            if (!sector.entityUUIDs.empty())
                hasEntities = true;
        });
        if (hasEntities)
            return "This grid still has resident entities. Move them to another grid first.";

        // Drop the runtime before the definition so nothing can index past the end in between.
        grids.erase(grids.begin() + gridIndex);
        worldDefinition.grids.erase(worldDefinition.grids.begin() + gridIndex);
        perGridActions.resize(grids.size());

        // VK-1600: every GridRuntime's own maps are keyed on a bare SectorCoord and travel with
        // the runtime, so the erase above leaves them correct. The eviction pools do NOT: they
        // are world-level and bake the grid index into their key (sectorRegistrationId). Every
        // entry above the removed grid now names a grid one too high - it would release the
        // wrong sector, and once the index passes gridCount() it would simply sit there holding
        // budget nothing can reclaim. Re-key them to match the shift.
        rekeySectorPoolsAfterGridRemoval(gridIndex);
        rekeySavedStateAfterGridRemoval(gridIndex);

        // Every entity on a HIGHER grid has just had its index shifted down by one. Their
        // components still name the old index, so re-resolve them all rather than letting
        // clampGridIndex quietly fold the last grid's entities onto the primary one.
        //
        // A registry view, NOT a walk over the scene root's children: Entity::getChildren reads
        // ChildrenComponent one level deep, so a nested entity - anything inside a prefab, or any
        // entity not parented directly to the root - kept its stale index. Once that index passes
        // gridCount() clampGridIndex folds it onto grid 0, and the next reconcileAlwaysLoadedEntities
        // moves it out of its own sector into a primary-grid one with a different cell size.
        // There is no recursive scene-graph helper to reuse, and the view is both complete and
        // cheaper - it visits exactly the entities that carry the component.
        auto& registry = scene::EntityRegistry::getRegistry();
        for (auto&& [entity, policy] : registry.view<components::StreamingPolicyComponent>().each())
        {
            if (policy.gridIndex > gridIndex)
                --policy.gridIndex;
        }

        worldSettingsEdited = true;
        restartSettling();
        return {};
    }

    std::string WorldSectorServiceImpl::resizeRefusal(uint8_t gridIndex) const
    {
        if (gameplaySession)
            return "Play mode is running";

        if (const std::size_t files = worldDefinition.grid(gridIndex).sectorFilePaths.size(); files > 0)
            return "it has " + std::to_string(files) + " sector file(s), cut to the old size";

        bool hasDataLayers = false;
        gridRuntime(gridIndex).manager.forEachSector([&](const world::WorldSector& sector)
        {
            hasDataLayers = hasDataLayers || !sector.dataLayers.empty();
        });
        return hasDataLayers ? "it has data layers, cut to the old size" : "";
    }

    void WorldSectorServiceImpl::resizeGrid(uint8_t gridIndex, const world::SectorConfig& config)
    {
        auto& runtime = gridRuntime(gridIndex);
        runtime.manager.forEachSector([&](const world::WorldSector& sector)
        {
            loadedSectorPool.remove(world::sectorRegistrationId(gridIndex, sector.coord));
            for (const uint64_t uuid : sector.entityUUIDs)
                queueSectorAssignment(uuid);
        });

        runtime.manager.clear();
        runtime.manager.setConfig(config);
        worldDefinition.grid(gridIndex).sectorConfig = config;
        runtime.streamer.setEnabled(true); // reseed: it knows the old sectors
        worldSettingsEdited = true;
        restartSettling();
    }

    void WorldSectorServiceImpl::releaseAllHLODProxies()
    {
        // VK-1594: free the GPU geometry too. In-memory HLOD meshes are pinned in
        // MeshStreamManager precisely so the ordinary eviction sweep cannot drop them, which also
        // means closing the world without this would leak every resident proxy's buffers.
        std::vector<std::string> hlodMeshKeys;
        hlodProxyManager.collectMeshKeys(hlodMeshKeys);
        hlodProxyManager.unloadAll(*sceneGraph);

        for (const auto& meshKey : hlodMeshKeys)
        {
            events::render::hlodmesh::ReleaseHLODMeshCommand relCmd;
            relCmd.meshKey = meshKey;
            try
            {
                ::events::EventDispatcher::instance().execute(relCmd);
            }
            catch (const std::exception&)
            {
                // execute() throws with no handler registered, which is the normal state
                // outside the Editor (HLODMeshServiceImpl is Editor-only). Nothing was
                // registered there in the first place.
            }
        }
        hlodStreamer.clear();
        hlodRetryAt.clear();
        leavingHlodCells.clear();
        // VK-1600: unloadAll above destroyed every proxy without going through
        // releaseHLODProxy, so this is the one place the HLOD budget has to be handed back in
        // bulk. Deliberately not in clearStreamingResidency - proxies survive a play/edit mode
        // change by design, and clearing the pool there would let the world hold twice its
        // budget in proxies nothing is accounting for.
        hlodProxyPool.clear();
    }

    void WorldSectorServiceImpl::clearWorld()
    {
        if (!worldMode)
            return;

        writeRebakes();
        const std::string closedPath = currentWorldPath;
        // VK-1845: in Play, and until Stop's restore ran, these belong to the edited world, which comes back.
        if (!gameplaySession && !playRestorePending)
            forgetSavedState();
        worldSettingsEdited = false;

        // Drain all pending async sector and HLOD loads before clearing
        drainSectorLoads(); // VK-1592: cancels undispatched scheduler requests first
        drainHlodLoads();
        clearStreamingResidency(); // VK-1591

        entityLoader.clear();
        // VK-1590: otherwise the ledger keeps entries keyed on the previous world's UUIDs.
        referenceResolver.clear();
        refTargetProbeQueue.clear();
        physicsSnapshots.clear();
        animationSnapshots.clear();
        vfxSnapshots.clear();
        audioSnapshots.clear();
        clearStreamingSources();
        clearPendingSectorAssignments(); // VK-1846
        playRestorePending = false;
        for (auto& grid : grids)
            grid->manager.clear();

        // VK-1947: the tag stays, without a path. A root without one would open <scene>.vfworld again.
        sceneGraph->GetRoot().addOrReplaceComponent<components::WorldSectorComponent>();

        releaseAllHLODProxies();
        hlodRegenQueue.clear();

        worldDefinition = {};
        // VK-1599: back to the one default grid the emptied definition describes, so nothing
        // outlives the world it belonged to.
        rebuildGridRuntimes();
        resetStreamingSessionState(); // VK-1595: the override and the freeze die with the world
        for (auto& grid : grids)
            grid->streamer.setEnabled(false);
        worldMode = false;
        currentWorldPath.clear();
        closedWorldPath.clear();

        // VK-1845: the terrain and the ocean stop following the sectors, and the editor drops its caches.
        ::events::world::WorldClosedNotification notif;
        notif.worldPath = closedPath;
        ::events::EventDispatcher::instance().publish(notif);
    }

} // namespace services
