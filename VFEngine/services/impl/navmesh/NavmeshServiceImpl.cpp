#include "NavmeshServiceImpl.hpp"
#include "../navigation/SceneGeometryCollector.hpp"
#include "../../events/navmesh/NavigationDebugEvents.hpp"
#include "../../events/navmesh/NavmeshEvents.hpp"
#include "../../events/world/WorldInspectionEvents.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "../../events/terrain/TerrainEvents.hpp"
#include "../../events/terrain/BrushEvents.hpp"
#include "../../events/terrain/HoleBrushEvents.hpp"
#include "../../events/render/RenderEvents.hpp"
#include "../../events/project/ResourceEvents.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/scene/ComponentPhysicsLightEvents.hpp"
#include "../../events/render/DebugDrawEvents.hpp"
#include "../../events/render/RenderEvents.hpp"
#include "../../data/EntityConversion.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/HierarchyMatrix.hpp"
#include "components/Components.hpp"
#include "navigation/NavmeshSerializer.hpp"
#include "resource/ResourceManager.hpp"
#include "resource/Types.hpp"
#include <asset/AssetRef.hpp>
#include "threading/JobSystem.hpp"
#include <cassert>
#include <cmath>
#include <exception>
#include <format>

namespace services
{
    namespace
    {
        // The world geometry a navmesh bake's settings select (carve obstacles always bake).
        SceneGeometrySources geometrySourcesFor(const types::NavmeshBakeSettings& settings)
        {
            SceneGeometrySources sources;
            sources.terrain = settings.includeTerrain;
            sources.staticMeshes = settings.includeStaticMeshes;
            sources.colliders = settings.includeColliders;
            sources.foliage = settings.includeFoliage;
            sources.obstacles = true;
            return sources;
        }

        bool isFinite(const glm::vec3& v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        // World mode: whether every sector on this ground is in memory, with all its entities.
        bool areSectorsLoaded(const navigation::NavmeshTileBounds& bounds)
        {
            auto& dispatcher = ::events::EventDispatcher::instance();
            try
            {
                if (!dispatcher.query(::events::world::IsWorldModeQuery{}))
                    return true;

                for (const auto& grid : dispatcher.query(::events::world::GetWorldGridsQuery{}))
                {
                    const float size = grid.sectorConfig.sectorWorldSize;
                    if (!(size > 0.0f))
                        continue;

                    const int maxX = static_cast<int>(std::floor(bounds.max.x / size));
                    const int maxZ = static_cast<int>(std::floor(bounds.max.z / size));
                    for (int x = static_cast<int>(std::floor(bounds.min.x / size)); x <= maxX; ++x)
                    {
                        for (int z = static_cast<int>(std::floor(bounds.min.z / size)); z <= maxZ; ++z)
                        {
                            ::events::world::DoesSectorExistQuery exists;
                            exists.gridIndex = grid.gridIndex;
                            exists.coord = {x, z};
                            if (!dispatcher.query(exists))
                                continue;

                            ::events::world::GetSectorReadinessQuery query;
                            query.gridIndex = grid.gridIndex;
                            query.coord = {x, z};
                            const ::events::world::SectorReadiness readiness = dispatcher.query(query);
                            if (readiness.state != ::world::SectorState::Loaded || readiness.fileLoadPending ||
                                readiness.entitySpawnsPending)
                                return false;
                        }
                    }
                }
            }
            catch (const std::exception&)
            {
                // Without a world service (some tests) there is no handler, and no sector either.
            }
            return true;
        }
    }

    NavmeshServiceImpl::NavmeshServiceImpl(INavmeshProvider* navmeshProvider)
        : navmeshProvider(navmeshProvider),
          tileManager(navmeshProvider, lastBakeSettings,
                      [](const navigation::NavmeshTileBounds& bounds,
                         const types::NavmeshBakeSettings& settings,
                         navigation::NavmeshInputGeometry& outGeometry)
                      {
                          SceneGeometryCollector(geometrySourcesFor(settings))
                              .collect(navigation::expandBoundsForOverlap(bounds, settings), outGeometry);
                      }),
          agentManager(navmeshProvider,
                       [this](const glm::vec3& pos)
                       {
                           return tileManager.worldToTileCoord(pos);
                       },
                       [this]()
                       {
                           return tileVersion;
                       })
    {
        assert(navmeshProvider && "NavmeshProvider must not be null");
        tileManager.setOffMeshLinkCollector(
            [this](const navigation::NavmeshTileBounds& bounds,
                   const types::NavmeshBakeSettings& settings)
            {
                return collectOffMeshLinksForTile(bounds, settings);
            });
        tileManager.setAreaModifierCollector(
            [this](const navigation::NavmeshTileBounds& bounds)
            {
                return collectAreaModifiersForTile(bounds);
            });
        tileManager.setAreaLoadedCheck(areSectorsLoaded);

        NavmeshWorldBaker::WorldOps worldOps;
        worldOps.getAllSectorCoords = []()
        {
            return ::events::EventDispatcher::instance().query(::events::world::GetAllSectorCoordsQuery{});
        };
        worldOps.loadSector = [](const ::world::SectorCoord& coord)
        {
            ::events::world::LoadSectorCommand cmd;
            cmd.coord = coord;
            return ::events::EventDispatcher::instance().execute(cmd);
        };
        worldOps.unloadSector = [](const ::world::SectorCoord& coord)
        {
            // VK-1949: a world bake runs over many frames. A sector the user edited meanwhile stays loaded, because an
            // unload gives up unsaved edits.
            ::events::world::GetSectorUnloadCheckQuery check;
            check.coord = coord;
            const SectorUnloadCheck unload = ::events::EventDispatcher::instance().query(check);
            if (unload.unsavedEdits || !unload.refusal.empty())
                return false;

            ::events::world::UnloadSectorCommand cmd;
            cmd.coord = coord;
            return ::events::EventDispatcher::instance().execute(cmd);
        };
        worldOps.sectorExists = [](const ::world::SectorCoord& coord)
        {
            ::events::world::DoesSectorExistQuery query;
            query.coord = coord;
            return ::events::EventDispatcher::instance().query(query);
        };
        worldOps.getReadiness = [](const ::world::SectorCoord& coord)
        {
            ::events::world::GetSectorReadinessQuery query;
            query.coord = coord;
            return ::events::EventDispatcher::instance().query(query);
        };
        worldOps.getSectorWorldSize = []()
        {
            return ::events::EventDispatcher::instance()
                .query(::events::world::GetSectorConfigQuery{}).sectorWorldSize;
        };
        worldOps.registerKeepAliveSource = [](const glm::vec3& position)
        {
            ::events::world::RegisterStreamingSourceCommand cmd;
            cmd.position = position;
            cmd.radiusMultiplier = 1.0f;
            cmd.priority = 255;
            return ::events::EventDispatcher::instance().execute(cmd);
        };
        worldOps.updateKeepAliveSource = [](uint32_t sourceId, const glm::vec3& position)
        {
            ::events::world::UpdateStreamingSourcePositionCommand cmd;
            cmd.sourceId = sourceId;
            cmd.position = position;
            ::events::EventDispatcher::instance().execute(cmd);
        };
        worldOps.unregisterKeepAliveSource = [](uint32_t sourceId)
        {
            ::events::world::UnregisterStreamingSourceCommand cmd;
            cmd.sourceId = sourceId;
            ::events::EventDispatcher::instance().execute(cmd);
        };
        worldBaker = std::make_unique<NavmeshWorldBaker>(tileManager, std::move(worldOps));
        worldBaker->setCompletionCallback([this](bool success, const std::string& message, const std::string& directory)
        {
            ::events::navmesh::WorldNavmeshBakeCompleteNotification notif;
            notif.success = success;
            notif.message = message;

            if (success)
                trackSources(); // an edit of this frame, before the load forgets it
            const auto changedTiles = tileManager.endWorldBake();
            if (success && loadNavmeshTiled(directory)) // also names it in the scene
            {
                tileManager.markTilesDirty(changedTiles);
            }
            else if (success)
            {
                // The files of the old navmesh may be gone, and its index must not be written over the new one.
                unloadNavmesh();
                notif.success = false;
                notif.message = "The new navmesh is saved, but it could not be loaded (see the log)";
                vfLogError("NavmeshService: {}", notif.message);
            }
            ::events::EventDispatcher::instance().publish(notif);
        });
    }

    NavmeshServiceImpl::~NavmeshServiceImpl()
    {
        if (bakeFuture.valid())
        {
            bakeFuture.wait();
        }
        tileManager.unregisterEvents();
    }

    void NavmeshServiceImpl::registerEventHandlers()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        dispatcher.registerCommandHandler<events::navmesh::BakeNavmeshCommand>(
            [this](const events::navmesh::BakeNavmeshCommand& cmd)
            {
                bakeNavmesh(cmd.settings);
            });

        dispatcher.registerCommandHandler<events::navmesh::SaveNavmeshCommand>(
            [this](const events::navmesh::SaveNavmeshCommand& cmd)
            {
                return saveNavmesh(cmd.filePath);
            });

        dispatcher.registerCommandHandler<events::navmesh::LoadNavmeshCommand>(
            [this](const events::navmesh::LoadNavmeshCommand& cmd)
            {
                return loadNavmesh(cmd.filePath);
            });

        dispatcher.registerCommandHandler<events::navmesh::ClearNavmeshCommand>(
            [this](const events::navmesh::ClearNavmeshCommand&)
            {
                clearNavmesh();
            });

        dispatcher.registerCommandHandler<events::navmesh::AddAgentCommand>(
            [this](const events::navmesh::AddAgentCommand& cmd)
            {
                addAgent(cmd.entity);
            });

        dispatcher.registerCommandHandler<events::navmesh::RemoveAgentCommand>(
            [this](const events::navmesh::RemoveAgentCommand& cmd)
            {
                removeAgent(cmd.entity);
            });

        dispatcher.registerCommandHandler<events::navmesh::SetAgentDestinationCommand>(
            [this](const events::navmesh::SetAgentDestinationCommand& cmd)
            {
                setAgentDestination(cmd.entity, cmd.target);
            });

        dispatcher.registerCommandHandler<events::navmesh::SetGroupDestinationCommand>(
            [this](const events::navmesh::SetGroupDestinationCommand& cmd)
            {
                navigation::FormationParams params;
                params.kind = navigation::formationKindFromByte(cmd.formationKind);
                params.spacing = cmd.spacing;
                return agentManager.setGroupDestination(cmd.entities, cmd.destination, params);
            });

        dispatcher.registerCommandHandler<events::navmesh::StopAgentCommand>(
            [this](const events::navmesh::StopAgentCommand& cmd)
            {
                stopAgent(cmd.entity);
            });

        dispatcher.registerCommandHandler<events::navmesh::SetNavmeshObstacleActiveCommand>(
            [this](const events::navmesh::SetNavmeshObstacleActiveCommand& cmd)
            {
                setObstacleActive(cmd.entity, cmd.active);
            });


        dispatcher.registerQueryHandler<events::navmesh::FindPathQuery>(
            [this](const events::navmesh::FindPathQuery& query)
            {
                return findPath(query.start, query.end, query.agentRadius, query.agentHeight);
            });

        dispatcher.registerQueryHandler<events::navmesh::GetClosestPointQuery>(
            [this](const events::navmesh::GetClosestPointQuery& query)
            {
                return getClosestPointOnNavmesh(query.point, query.searchRadius);
            });

        dispatcher.registerQueryHandler<events::navmesh::IsPointOnNavmeshQuery>(
            [this](const events::navmesh::IsPointOnNavmeshQuery& query)
            {
                return isPointOnNavmesh(query.point, query.tolerance);
            });

        dispatcher.registerQueryHandler<events::navmesh::NavmeshRaycastQuery>(
            [this](const events::navmesh::NavmeshRaycastQuery& query)
            {
                return navmeshProvider->navmeshRaycast(query.from, query.to);
            });

        dispatcher.registerCommandHandler<events::navmesh::UpdateAgentConfigCommand>(
            [this](const events::navmesh::UpdateAgentConfigCommand& cmd)
            {
                agentManager.updateAgentConfig(cmd.entity, cmd.maxSpeed, cmd.maxAcceleration, cmd.rootMotionDriven, cmd.rootMotionSpeedScale, cmd.turnSpeed);
            });

        dispatcher.registerQueryHandler<events::navmesh::GetAgentVelocityQuery>(
            [this](const events::navmesh::GetAgentVelocityQuery& query)
            {
                return agentManager.getAgentVelocity(query.entity);
            });

        dispatcher.registerQueryHandler<events::navmesh::GetAgentSpeedQuery>(
            [this](const events::navmesh::GetAgentSpeedQuery& query)
            {
                return agentManager.getAgentSpeed(query.entity);
            });

        dispatcher.registerQueryHandler<events::navmesh::GetGroupStatusQuery>(
            [this](const events::navmesh::GetGroupStatusQuery& query)
            {
                auto managerStatus = agentManager.getGroupStatus(query.groupId);
                events::navmesh::GroupStatus status;
                status.total = managerStatus.total;
                status.arrived = managerStatus.arrived;
                status.complete = managerStatus.complete;
                return status;
            });

        dispatcher.registerQueryHandler<events::navmesh::GetGroupCorridorDebugQuery>(
            [this](const events::navmesh::GetGroupCorridorDebugQuery& query)
            {
                return agentManager.getGroupCorridor(query.groupId);
            });

        dispatcher.registerQueryHandler<events::navmesh::GetNavigationDebugQuery>(
            [this](const events::navmesh::GetNavigationDebugQuery&)
            {
                return agentManager.getDebugData();
            });

        dispatcher.registerQueryHandler<events::navmesh::HasNavmeshQuery>(
            [this](const events::navmesh::HasNavmeshQuery&)
            {
                return hasNavmesh();
            });

        dispatcher.registerQueryHandler<events::navmesh::GetBakeProgressQuery>(
            [this](const events::navmesh::GetBakeProgressQuery&)
            {
                return getBakeProgress();
            });

        dispatcher.registerQueryHandler<events::navmesh::GetNavmeshSettingsQuery>(
            [this](const events::navmesh::GetNavmeshSettingsQuery&)
            {
                return lastBakeSettings;
            });

        dispatcher.registerQueryHandler<events::navmesh::GetNavmeshDebugMeshQuery>(
            [this](const events::navmesh::GetNavmeshDebugMeshQuery&)
            {
                events::navmesh::NavmeshDebugMeshResult result;
                getNavmeshDebugMesh(result.vertices, result.indices);
                return result;
            });

        // === Ticketed bake + status (VK-1660, NavmeshAuthoringEvents.hpp) ===

        dispatcher.registerCommandHandler<events::navmesh::RequestNavmeshBakeCommand>(
            [this](const events::navmesh::RequestNavmeshBakeCommand& cmd)
            {
                return requestBake(cmd.settings, cmd.bounds);
            });

        dispatcher.registerQueryHandler<events::navmesh::GetNavmeshBakeOutcomeQuery>(
            [this](const events::navmesh::GetNavmeshBakeOutcomeQuery& query)
            {
                return getBakeOutcome(query.ticket);
            });

        dispatcher.registerQueryHandler<events::navmesh::GetNavmeshStatusQuery>(
            [this](const events::navmesh::GetNavmeshStatusQuery&)
            {
                return getStatus();
            });

        // NavmeshAgentComponent data (VK-1660). PhysicsComponentService adds and removes the component;
        // its data is read and written here because a write must also reach the agent's live crowd copy.
        dispatcher.registerQueryHandler<events::scene::GetNavmeshAgentDataQuery>(
            [this](const events::scene::GetNavmeshAgentDataQuery& query)
            {
                return agentManager.getAgentData(query.entity);
            });

        dispatcher.registerCommandHandler<events::scene::SetNavmeshAgentDataCommand>(
            [this](const events::scene::SetNavmeshAgentDataCommand& cmd)
            {
                return agentManager.setAgentData(cmd.entity, cmd.data);
            });

        // === Per-Tile Events (VK-739) ===

        dispatcher.registerCommandHandler<events::navmesh::BakeTileCommand>(
            [this](const events::navmesh::BakeTileCommand& cmd)
            {
                return bakeSingleTile(cmd.tileX, cmd.tileZ);
            });

        dispatcher.registerCommandHandler<events::navmesh::BakeAllTilesCommand>(
            [this](const events::navmesh::BakeAllTilesCommand& cmd)
            {
                bakeNavmesh(cmd.settings);
            });

        dispatcher.registerCommandHandler<events::navmesh::SaveNavmeshTiledCommand>(
            [this](const events::navmesh::SaveNavmeshTiledCommand& cmd)
            {
                return saveNavmeshTiled(cmd.directory);
            });

        dispatcher.registerCommandHandler<events::navmesh::LoadNavmeshTiledCommand>(
            [this](const events::navmesh::LoadNavmeshTiledCommand& cmd)
            {
                return loadNavmeshTiled(cmd.directory);
            });

        dispatcher.registerCommandHandler<events::navmesh::SetNavmeshStreamingConfigCommand>(
            [this](const events::navmesh::SetNavmeshStreamingConfigCommand& cmd)
            {
                tileManager.getStreamer().setConfig(cmd.config);
            });

        dispatcher.registerCommandHandler<events::navmesh::SetNavmeshStreamingEnabledCommand>(
            [this](const events::navmesh::SetNavmeshStreamingEnabledCommand& cmd)
            {
                tileManager.getStreamer().setEnabled(cmd.enabled);
                // Streaming off = whole navmesh resident again (terrain parity)
                if (!cmd.enabled)
                    tileManager.loadAllTilesFromCache();
            });

        dispatcher.registerCommandHandler<events::navmesh::LoadAllNavmeshTilesCommand>(
            [this](const events::navmesh::LoadAllNavmeshTilesCommand&)
            {
                return tileManager.loadAllTilesFromCache() >= 0;
            });

        dispatcher.registerCommandHandler<events::navmesh::BakeWorldNavmeshCommand>(
            [this](const events::navmesh::BakeWorldNavmeshCommand& cmd) -> bool
            {
                if (playModeActive)
                {
                    vfLogWarning("NavmeshService: world bake is edit-mode only");
                    return false;
                }
                if (!::events::EventDispatcher::instance().query(::events::world::IsWorldModeQuery{}))
                {
                    vfLogWarning("NavmeshService: world bake requires world mode");
                    return false;
                }
                if (bakeFuture.valid() || worldBaker->isRunning())
                    return false;

                // The old navmesh stays in use until the new one is complete, so a bake that stops loses nothing.
                return worldBaker->start(cmd.outputDirectory, cmd.settings);
            });

        dispatcher.registerCommandHandler<events::navmesh::CancelWorldNavmeshBakeCommand>(
            [this](const events::navmesh::CancelWorldNavmeshBakeCommand&)
            {
                worldBaker->cancel();
            });

        dispatcher.registerQueryHandler<events::navmesh::GetWorldNavmeshBakeProgressQuery>(
            [this](const events::navmesh::GetWorldNavmeshBakeProgressQuery&)
            {
                return worldBaker->getProgress();
            });

        dispatcher.registerQueryHandler<events::navmesh::GetNavmeshStreamingConfigQuery>(
            [this](const events::navmesh::GetNavmeshStreamingConfigQuery&)
            {
                return tileManager.getStreamer().getConfig();
            });

        dispatcher.registerQueryHandler<events::navmesh::IsNavmeshStreamingEnabledQuery>(
            [this](const events::navmesh::IsNavmeshStreamingEnabledQuery&)
            {
                return tileManager.getStreamer().isEnabled();
            });

        dispatcher.registerQueryHandler<events::navmesh::GetNavmeshTileStatusQuery>(
            [this](const events::navmesh::GetNavmeshTileStatusQuery&)
            {
                std::vector<events::navmesh::NavmeshTileStatusInfo> result;
                if (tileManager.getTileCache())
                {
                    tileManager.getTileCache()->forEachTile([&](const navigation::NavmeshTileCoord& coord)
                    {
                        events::navmesh::NavmeshTileStatusInfo info;
                        info.coord = coord;
                        if (tileManager.getDirtyTiles().count(coord))
                            info.status = events::navmesh::NavmeshTileStatus::Dirty;
                        else if (tileManager.getStreamer().isTileLoaded(coord))
                            info.status = events::navmesh::NavmeshTileStatus::Loaded;
                        else
                            info.status = events::navmesh::NavmeshTileStatus::Baked;
                        result.push_back(info);
                    });
                }
                return result;
            });

        // Camera position tracking for streaming
        dispatcher.subscribe<events::render::CameraPositionUpdatedNotification>(
            [this](const events::render::CameraPositionUpdatedNotification& notif)
            {
                tileManager.setLastCameraPos(notif.position);
            });

        // Tile graph updates for hierarchical pathfinding (+ version bump for
        // script-side stale-path detection)
        dispatcher.subscribe<events::navmesh::NavmeshTileLoadedNotification>(
            [this](const events::navmesh::NavmeshTileLoadedNotification& notif)
            {
                ++tileVersion;
                navmeshProvider->onTileAdded(notif.tileX, notif.tileZ);
            });

        dispatcher.subscribe<events::navmesh::NavmeshTileUnloadedNotification>(
            [this](const events::navmesh::NavmeshTileUnloadedNotification& notif)
            {
                ++tileVersion;
                navmeshProvider->onTileRemoved(notif.tileX, notif.tileZ);
            });

        dispatcher.subscribe<events::navmesh::NavmeshTileUpdatedNotification>(
            [this](const events::navmesh::NavmeshTileUpdatedNotification& notif)
            {
                ++tileVersion;
                navmeshProvider->onTileAdded(notif.tileX, notif.tileZ);

                // A play-mode rebake (e.g. an obstacle carving in a placed
                // building) replaces the dtNavMesh tile, which invalidates the
                // Detour poly refs of any crowd agent standing on it and leaves
                // the unit permanently stuck. Re-validate by suspending and
                // immediately resuming agents on the rebaked tile: this removes
                // them from the crowd and re-adds them against the fresh tile,
                // re-issuing their cached destination so they keep moving. Both
                // calls no-op cheaply when no agent is on the tile.
                std::vector<navigation::NavmeshTileCoord> rebaked{ {notif.tileX, notif.tileZ} };
                agentManager.suspendAgentsOnUnloadedTiles(rebaked);
                agentManager.resumeAgentsOnLoadedTiles(rebaked);
            });

        dispatcher.registerQueryHandler<events::navmesh::GetNavmeshTileVersionQuery>(
            [this](const events::navmesh::GetNavmeshTileVersionQuery&)
            {
                return tileVersion;
            });

        // Brush event subscriptions for incremental rebake
        tileManager.registerEvents();
    }


    void NavmeshServiceImpl::bakeNavmesh(const types::NavmeshBakeSettings& settings)
    {
        startSceneBake(settings, std::nullopt, 0);
    }

    events::navmesh::NavmeshBakeTicket NavmeshServiceImpl::requestBake(
        const types::NavmeshBakeSettings& settings, const std::optional<events::navmesh::NavmeshBakeBounds>& bounds)
    {
        events::navmesh::NavmeshBakeTicket result;
        const uint64_t ticket = nextBakeTicket;
        result.error = startSceneBake(settings, bounds, ticket);
        if (result.error.empty())
        {
            ++nextBakeTicket;
            result.accepted = true;
            result.ticket = ticket;
        }
        return result;
    }

    std::string NavmeshServiceImpl::startSceneBake(const types::NavmeshBakeSettings& settings,
                                                   const std::optional<events::navmesh::NavmeshBakeBounds>& bounds,
                                                   uint64_t ticket)
    {
        auto refuse = [](std::string reason)
        {
            vfLogWarning("NavmeshService: navmesh bake not started: {}", reason);
            return reason;
        };

        // It would hold the scene of the game, and after Stop a Save would write it over the navmesh of the scene.
        if (playModeActive)
            return refuse("a scene bake is edit-mode only");
        if (bakeFuture.valid())
            return refuse("a navmesh bake is already running");
        if (worldBaker->isRunning())
            return refuse("a world navmesh bake is running");

        const float tileWorldSize = settings.tileSize * settings.cellSize;
        if (!(settings.cellSize > 0.0f) || !(settings.cellHeight > 0.0f) || settings.tileSize <= 0 ||
            !std::isfinite(tileWorldSize))
        {
            return refuse("cellSize, cellHeight and tileSize must be positive");
        }

        const auto failAndRefuse = [&refuse](const std::string& message)
        {
            events::navmesh::NavmeshBakeCompleteNotification notification;
            notification.success = false;
            notification.message = message;
            ::events::EventDispatcher::instance().publish(notification);
            return refuse(message);
        };

        navigation::NavmeshInputGeometry geometry;
        const SceneGeometryCollector collector(geometrySourcesFor(settings));
        if (bounds)
        {
            const glm::vec3 boxMin = bounds->min;
            const glm::vec3 boxMax = bounds->max;
            if (!isFinite(boxMin) || !isFinite(boxMax) ||
                !(boxMin.x < boxMax.x && boxMin.y < boxMax.y && boxMin.z < boxMax.z))
            {
                return refuse("the bake bounds are empty: min must be below max on every axis");
            }

            // Whole tiles: collect what every tile the box touches needs (plus each tile's border) and limit
            // the navmesh to those tiles; on Y the box is a floor and a ceiling for the rasterized geometry.
            navigation::NavmeshTileBounds tiles;
            tiles.min = glm::vec3(std::floor(boxMin.x / tileWorldSize) * tileWorldSize, boxMin.y,
                                  std::floor(boxMin.z / tileWorldSize) * tileWorldSize);
            tiles.max = glm::vec3((std::floor(boxMax.x / tileWorldSize) + 1.0f) * tileWorldSize, boxMax.y,
                                  (std::floor(boxMax.z / tileWorldSize) + 1.0f) * tileWorldSize);
            collector.collect(navigation::expandBoundsForOverlap(tiles, settings), geometry);
        }
        else
        {
            collector.collect(geometry);
        }

        if (geometry.unreadableTerrainTiles > 0)
        {
            return failAndRefuse(std::format("{} terrain tile(s) cannot be read, so the navmesh would have holes (see the "
                                             "log)", geometry.unreadableTerrainTiles));
        }

        if (bounds && !geometry.isEmpty())
        {
            geometry.boundsMin = glm::max(geometry.boundsMin, glm::vec3(bounds->min));
            geometry.boundsMax = glm::min(geometry.boundsMax, glm::vec3(bounds->max));
            if (geometry.boundsMin.x > geometry.boundsMax.x || geometry.boundsMin.y > geometry.boundsMax.y ||
                geometry.boundsMin.z > geometry.boundsMax.z)
            {
                geometry = navigation::NavmeshInputGeometry{};
            }
        }

        if (geometry.isEmpty())
            return failAndRefuse(bounds ? "No geometry inside the bake bounds" : "No geometry found in scene");

        vfLogInfo("NavmeshService: Baking navmesh with {} vertices, {} triangles",
                  geometry.getVertexCount(), geometry.getTriangleCount());

        auto offMeshLinks = collectAllOffMeshLinks(settings);
        if (settings.autoGenerateDropLinks)
            autoGenerateDropLinks(settings, offMeshLinks);

        auto areaModifiers = collectAllAreaModifiers(settings);

        // The bake re-creates the crowd on a worker: release the agents (and the obstacles' phantom agents)
        // from the current crowd now and keep new ones out until the bake is harvested (pollBakeCompletion),
        // which sends the moves that were in progress again.
        cleanupPhantomAgents();
        agentManager.beginCrowdRebuild();

        lastBakeSettings = settings;
        runningBakeTicket = ticket;
        bakeFuture = threading::JobSystem::instance().submit(
            [this, geom = std::move(geometry), settings, links = std::move(offMeshLinks), mods = std::move(areaModifiers)]()
            {
                return navmeshProvider->buildNavmesh(geom, settings, links, mods);
            }, threading::JobPriority::LOW);
        return {};
    }

    types::NavmeshBakeProgress NavmeshServiceImpl::getBakeProgress() const
    {
        return navmeshProvider->getBuildProgress();
    }

    void NavmeshServiceImpl::pollBakeCompletion()
    {
        if (!bakeFuture.valid())
            return;

        if (bakeFuture.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;

        bool success = false;
        std::string message;
        try
        {
            success = bakeFuture.get();
        }
        catch (const std::exception& e)
        {
            message = e.what();
        }

        // The crowd the bake built is the live one: let agents back in and issue the moves set meanwhile.
        agentManager.endCrowdRebuild();
        finishSceneBake(success, message);
    }

    void NavmeshServiceImpl::finishSceneBake(bool success, const std::string& message)
    {
        const types::NavmeshBakeProgress progress = navmeshProvider->getBuildProgress();
        std::string reason = message;
        if (!success && reason.empty())
        {
            reason = (progress.status == types::NavmeshBakeStatus::Failed && !progress.currentStage.empty())
                ? progress.currentStage
                : std::string("Navmesh bake failed");
        }

        if (success)
            unsavedBake = true;

        if (runningBakeTicket != 0)
        {
            events::navmesh::NavmeshBakeOutcome outcome;
            outcome.ticket = runningBakeTicket;
            outcome.state = success ? events::navmesh::NavmeshBakeState::Succeeded
                                    : events::navmesh::NavmeshBakeState::Failed;
            outcome.progress = success ? 1.0f : progress.progress;
            outcome.stage = progress.currentStage;
            if (success)
                outcome.stats = navmeshProvider->getNavmeshStats();
            else
                outcome.message = reason;

            bakeOutcomes.push_back(std::move(outcome));
            while (bakeOutcomes.size() > MAX_BAKE_OUTCOMES)
                bakeOutcomes.pop_front();
            runningBakeTicket = 0;
        }

        events::navmesh::NavmeshBakeCompleteNotification notification;
        notification.success = success;
        notification.message = success ? "Navmesh bake complete" : reason;
        ::events::EventDispatcher::instance().publish(notification);

        if (success)
            vfLogInfo("NavmeshService: Navmesh bake complete");
        else
            vfLogError("NavmeshService: Navmesh bake failed: {}", reason);
    }

    void NavmeshServiceImpl::abandonRunningBake()
    {
        worldBaker->cancel();
        if (!bakeFuture.valid())
            return;

        // Its worker re-creates the navmesh and the crowd: let it finish before they are replaced.
        try
        {
            (void)bakeFuture.get();
        }
        catch (const std::exception&)
        {
        }
        finishSceneBake(false, "superseded by a navmesh clear or load");
    }

    void NavmeshServiceImpl::resetCrowdBookkeeping()
    {
        cleanupPhantomAgents();
        agentManager.releaseAllAgents();
    }

    events::navmesh::NavmeshBakeOutcome NavmeshServiceImpl::getBakeOutcome(uint64_t ticket) const
    {
        events::navmesh::NavmeshBakeOutcome outcome;
        outcome.ticket = ticket;
        if (ticket == 0)
            return outcome;

        if (ticket == runningBakeTicket && bakeFuture.valid())
        {
            const types::NavmeshBakeProgress progress = navmeshProvider->getBuildProgress();
            outcome.state = events::navmesh::NavmeshBakeState::Running;
            outcome.progress = progress.progress;
            outcome.stage = progress.currentStage;
            return outcome;
        }

        for (const auto& finished : bakeOutcomes)
        {
            if (finished.ticket == ticket)
                return finished;
        }
        return outcome;
    }

    events::navmesh::NavmeshStatus NavmeshServiceImpl::getStatus()
    {
        events::navmesh::NavmeshStatus status;
        status.hasNavmesh = navmeshProvider->hasNavmesh();
        status.bakeRunning = bakeFuture.valid() || worldBaker->isRunning();
        status.stats = navmeshProvider->getNavmeshStats();
        status.settings = lastBakeSettings;
        status.indexPath = sceneNavmeshAssetPath();
        status.unsavedChanges = unsavedBake;
        status.streamingEnabled = tileManager.getStreamer().isEnabled();
        return status;
    }

    std::string NavmeshServiceImpl::sceneNavmeshAssetPath() const
    {
        auto rootHandle = ::events::EventDispatcher::instance().query(::events::scene::GetRootEntityQuery{});
        if (!rootHandle.isValid())
            return {};

        auto& registry = scene::EntityRegistry::getRegistry();
        auto rootEntity = internal::fromHandle(rootHandle);
        if (!registry.valid(rootEntity))
            return {};
        const auto* navmesh = registry.try_get<components::NavmeshComponent>(rootEntity);
        if (!navmesh || !navmesh->navmeshRef.isValid())
            return {};
        return navmesh->navmeshRef.resolve();
    }


    bool NavmeshServiceImpl::saveNavmesh(const std::string& filePath)
    {
        if (!navmeshProvider->hasNavmesh())
        {
            vfLogWarning("NavmeshService: No navmesh to save");
            return false;
        }

        auto tiles = navmeshProvider->serializeNavmesh();

        navigation::NavmeshFileHeader header;
        header.settings = lastBakeSettings;
        header.tileCount = static_cast<uint32_t>(tiles.size());

        bool result = navigation::NavmeshSerializer::save(filePath, header, tiles);
        if (result)
        {
            unsavedBake = false;
            attachNavmeshAssetToSceneRoot(filePath);

            events::resource::AssetSavedNotification notif;
            notif.filePath = filePath;
            ::events::EventDispatcher::instance().publish(notif);
        }
        return result;
    }

    void NavmeshServiceImpl::attachNavmeshAssetToSceneRoot(const std::string& assetPath)
    {
        auto rootHandle = ::events::EventDispatcher::instance().query(::events::scene::GetRootEntityQuery{});
        if (!rootHandle.isValid())
        {
            vfLogWarning("NavmeshService: No scene root to attach navmesh asset '{}'", assetPath);
            return;
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        auto rootEntity = internal::fromHandle(rootHandle);
        registry.emplace_or_replace<components::NavmeshComponent>(rootEntity,
            components::NavmeshComponent{asset::AssetRef::fromPath(assetPath)});
    }

    bool NavmeshServiceImpl::loadNavmesh(const std::string& filePath)
    {
        navigation::NavmeshFileHeader header;
        std::vector<navigation::NavmeshTileData> tiles;

        if (!navigation::NavmeshSerializer::load(filePath, header, tiles))
        {
            return false;
        }

        // deserializeNavmesh re-creates the crowd
        abandonRunningBake();
        resetCrowdBookkeeping();

        tileManager.detachFiles();
        lastBakeSettings = header.settings;
        bool success = navmeshProvider->deserializeNavmesh(header, tiles);

        if (success)
        {
            unsavedBake = false;
            auto& dispatcher = ::events::EventDispatcher::instance();
            events::navmesh::NavmeshBakeCompleteNotification notification;
            notification.success = true;
            notification.message = "Navmesh loaded from file";
            dispatcher.publish(notification);
        }

        return success;
    }

    bool NavmeshServiceImpl::hasNavmesh() const
    {
        return navmeshProvider->hasNavmesh();
    }

    void NavmeshServiceImpl::clearNavmesh()
    {
        unloadNavmesh();

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavmeshComponent>();
        for (auto entity : view)
        {
            registry.remove<components::NavmeshComponent>(entity);
        }
    }

    void NavmeshServiceImpl::unloadNavmesh()
    {
        abandonRunningBake();
        resetCrowdBookkeeping();
        navmeshProvider->clearNavmesh();
        tileManager.clear();
        unsavedBake = false;
        lastObstaclePositions.clear();
        lastModifierVolumePositions.clear();

        // The debug mesh lives in the editor viewport: the Runtime registers no handler.
        events::render::ClearNavmeshDebugMeshCommand clearCmd;
        try
        {
            ::events::EventDispatcher::instance().execute(clearCmd);
        }
        catch (const std::exception& error)
        {
            const std::string noHandler = "No handler registered for command: " + std::string(clearCmd.getName());
            if (noHandler != error.what())
                vfLogWarning("NavmeshService: the navmesh debug mesh was not cleared: {}", error.what());
        }
    }


    navigation::NavPath NavmeshServiceImpl::findPath(const glm::vec3& start, const glm::vec3& end,
                                                      float agentRadius, float agentHeight)
    {
        if (!navmeshProvider->hasNavmesh())
        {
            return {};
        }
        return navmeshProvider->findPath(start, end, agentRadius, agentHeight);
    }

    glm::vec3 NavmeshServiceImpl::getClosestPointOnNavmesh(const glm::vec3& point, float searchRadius)
    {
        if (!navmeshProvider->hasNavmesh())
        {
            return point;
        }
        return navmeshProvider->getClosestPoint(point, searchRadius);
    }

    bool NavmeshServiceImpl::isPointOnNavmesh(const glm::vec3& point, float tolerance)
    {
        if (!navmeshProvider->hasNavmesh())
        {
            return false;
        }
        return navmeshProvider->isPointOnNavmesh(point, tolerance);
    }


    void NavmeshServiceImpl::addAgent(EntityHandle entity)
    {
        agentManager.addAgent(entity);
    }

    void NavmeshServiceImpl::removeAgent(EntityHandle entity)
    {
        agentManager.removeAgent(entity);
    }

    void NavmeshServiceImpl::setAgentDestination(EntityHandle entity, const glm::vec3& target)
    {
        agentManager.setAgentDestination(entity, target);
    }

    void NavmeshServiceImpl::stopAgent(EntityHandle entity)
    {
        agentManager.stopAgent(entity);
    }

    void NavmeshServiceImpl::setObstacleActive(EntityHandle entity, bool active)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto e = internal::fromHandle(entity);
        if (!registry.valid(e) || !registry.all_of<components::NavmeshObstacleComponent>(e))
            return;

        auto& obstacle = registry.get<components::NavmeshObstacleComponent>(e);
        if (obstacle.enabled == active)
            return;
        obstacle.enabled = active;

        uint64_t id = static_cast<uint64_t>(e);

        if (!active)
        {
            // Going inert: drop position tracking so it cannot dirty tiles and
            // release any avoidance phantom it had registered. Carve obstacles
            // leave their previously-baked footprint in place (a ghost never
            // carved, so there is nothing to undo).
            if (const auto it = lastObstaclePositions.find(id); it != lastObstaclePositions.end())
            {
                releaseObstacleAgent(it->second);
                lastObstaclePositions.erase(it);
            }
            obstacle.phantomAgentIndex = -1;
            obstacle.isRegistered = false;
            return;
        }

        // Becoming active: carve the footprint once at the current pose, then
        // seed the tracked position so a stationary obstacle does not re-dirty.
        // trackObstacleTransforms() only dirties on movement and treats a
        // first-seen obstacle as a no-op, so an explicit carve here is required.
        if (!registry.all_of<components::TransformComponent>(e))
            return;
        glm::vec3 worldPos = scene::composeWorldPosition(registry, e) + obstacle.offset;

        if (obstacle.mode == components::NavmeshObstacleMode::Carve && navmeshProvider->hasNavmesh())
        {
            glm::vec3 half = (obstacle.shape == components::NavmeshObstacleShape::Box)
                ? obstacle.size * 0.5f
                : glm::vec3(obstacle.size.x, obstacle.size.y * 0.5f, obstacle.size.x);
            auto coordMin = tileManager.worldToTileCoord(worldPos - half);
            auto coordMax = tileManager.worldToTileCoord(worldPos + half);
            for (int tx = coordMin.x; tx <= coordMax.x; ++tx)
                for (int tz = coordMin.z; tz <= coordMax.z; ++tz)
                    tileManager.markTileDirty(tx, tz);
        }

        obstacle.lastBakedPosition = worldPos;
        lastObstaclePositions[id].position = worldPos;
    }

    void NavmeshServiceImpl::update(bool playMode, float gameDelta)
    {
        playModeActive = playMode;
        // VK-1422: keep runtime navmesh tile rebuilds in-memory during play (no disk writes).
        tileManager.setPlayModeActive(playMode);

        pollBakeCompletion();
        tileManager.pollTileBakeCompletions();

        // World bake is an edit-mode job. Play has built its sectors and its streaming sources anew by now.
        if (playMode)
            worldBaker->abandon("World navmesh bake cancelled: Play started", true);
        else
            worldBaker->update();

        gatherInvokerSources();
        auto streamResult = tileManager.updateStreaming();
        if (!streamResult.unloaded.empty())
            agentManager.suspendAgentsOnUnloadedTiles(streamResult.unloaded);
        if (!streamResult.loaded.empty())
            agentManager.resumeAgentsOnLoadedTiles(streamResult.loaded);
        // A scene bake builds from what it has collected, and would replace a tile that was rebuilt meanwhile.
        if (!bakeFuture.valid())
        {
            tileManager.processDirtyTiles();
            tileManager.processOnDemandGeneration();
        }
        if (playMode && gameDelta > 0.0f)
            agentManager.updatePositions(gameDelta);

        const bool debugVisible = navmeshDebugVisible();
        if (debugVisible)
            drawOffMeshLinkDebug();
        trackOffMeshLinkTransforms();
        trackObstacleTransforms();
        if (debugVisible)
            drawObstacleDebug();
        trackModifierVolumeTransforms();
        if (debugVisible)
        {
            drawModifierVolumeDebug();
            drawInvokerDebug();
            drawRouteDebug();
        }
    }

    bool NavmeshServiceImpl::navmeshDebugVisible()
    {
        if (debugToggleMissing)
            return false;

        try
        {
            return ::events::EventDispatcher::instance().query(events::render::GetShowNavmeshDebugQuery{});
        }
        catch (const std::exception&)
        {
            debugToggleMissing = true; // no overlay toggle in this binary (the Runtime registers none)
            return false;
        }
    }

    void NavmeshServiceImpl::gatherInvokerSources()
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavInvokerComponent, components::TransformComponent>();

        std::vector<StreamingSource> sources;
        bool anySave = false; // does any invoker want to save generated tiles to the cache
        for (auto entity : view)
        {
            // An open prefab window must not generate tiles, let alone save them.
            if (!scene::isActiveInScene(registry, entity))
                continue;
            auto& invoker = view.get<components::NavInvokerComponent>(entity);

            invoker.isActive = navmeshProvider->hasNavmesh();
            anySave = anySave || invoker.saveGeneratedToCache;

            float unloadRadius = invoker.generationRadius * invoker.unloadRadiusMultiplier;
            sources.push_back({
                scene::composeWorldPosition(registry, entity),
                invoker.generationRadius * invoker.generationRadius,
                unloadRadius * unloadRadius
            });
        }

        if (!sources.empty())
        {
            tileManager.ensureTiledNavmeshInitialized();
            tileManager.setSaveOnDemandToCache(anySave);
        }

        tileManager.setInvokerSources(std::move(sources));
    }

    void NavmeshServiceImpl::drawInvokerDebug()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavInvokerComponent, components::TransformComponent>();

        for (auto entity : view)
        {
            if (!scene::isActiveInScene(registry, entity))
                continue;
            const auto& invoker = view.get<components::NavInvokerComponent>(entity);

            events::debugdraw::DrawSphereCommand sphereCmd;
            sphereCmd.center = scene::composeWorldPosition(registry, entity);
            sphereCmd.radius = invoker.generationRadius;
            sphereCmd.color = {0.2f, 0.6f, 1.0f, 0.4f}; // Blue for invoker range
            dispatcher.execute(sphereCmd);
        }
    }


    void NavmeshServiceImpl::getNavmeshDebugMesh(std::vector<glm::vec3>& outVertices,
                                                   std::vector<uint32_t>& outIndices) const
    {
        navmeshProvider->getDebugMesh(outVertices, outIndices);
    }

    // === Per-Tile Delegations ===

    bool NavmeshServiceImpl::bakeSingleTile(int tileX, int tileZ)
    {
        return tileManager.bakeSingleTile(tileX, tileZ);
    }

    bool NavmeshServiceImpl::saveNavmeshTiled(const std::string& directory)
    {
        bool result = tileManager.saveNavmeshTiled(directory);
        if (result)
        {
            unsavedBake = false;
            std::string indexPath = directory + "/index.vfNavIndex";
            attachNavmeshAssetToSceneRoot(indexPath);

            events::resource::AssetSavedNotification notif;
            notif.filePath = indexPath;
            ::events::EventDispatcher::instance().publish(notif);
        }
        return result;
    }

    bool NavmeshServiceImpl::loadNavmeshTiled(const std::string& directory)
    {
        // The tiled load re-creates the crowd
        abandonRunningBake();
        resetCrowdBookkeeping();

        bool success = tileManager.loadNavmeshTiled(directory, lastBakeSettings);
        if (success)
        {
            unsavedBake = false;
            // Re-attach the asset ref so a manual load also links the navmesh
            // to the scene (e.g. after the scene was saved without it)
            attachNavmeshAssetToSceneRoot(directory + "/index.vfNavIndex");

            events::navmesh::NavmeshBakeCompleteNotification notification;
            notification.success = true;
            notification.message = "Navmesh loaded from tiled directory";
            ::events::EventDispatcher::instance().publish(notification);
        }
        else if (!navmeshProvider->hasNavmesh())
        {
            unloadNavmesh(); // the one before it is gone, so its files and its state must go too
        }
        return success;
    }

    void NavmeshServiceImpl::drawOffMeshLinkDebug()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::OffMeshLinkComponent, components::TransformComponent>();

        for (auto entity : view)
        {
            if (!scene::isActiveInScene(registry, entity))
                continue;
            const auto& link = view.get<components::OffMeshLinkComponent>(entity);
            const glm::vec3 origin = scene::composeWorldPosition(registry, entity);

            glm::vec3 worldStart = origin + link.startOffset;
            glm::vec3 worldEnd = origin + link.endOffset;

            // Color based on link type
            glm::vec4 lineColor;
            switch (link.linkType)
            {
                case components::OffMeshLinkType::Jump:  lineColor = {0.0f, 1.0f, 0.0f, 1.0f}; break;
                case components::OffMeshLinkType::Climb: lineColor = {0.0f, 0.5f, 1.0f, 1.0f}; break;
                case components::OffMeshLinkType::Drop:  lineColor = {1.0f, 0.5f, 0.0f, 1.0f}; break;
                case components::OffMeshLinkType::Custom: lineColor = {1.0f, 1.0f, 0.0f, 1.0f}; break;
            }

            // Draw line connecting start and end
            events::debugdraw::DrawLineCommand lineCmd;
            lineCmd.start = worldStart;
            lineCmd.end = worldEnd;
            lineCmd.color = lineColor;
            dispatcher.execute(lineCmd);

            // Draw spheres at endpoints
            events::debugdraw::DrawSphereCommand startSphere;
            startSphere.center = worldStart;
            startSphere.radius = link.radius * 0.5f;
            startSphere.color = {0.0f, 1.0f, 0.0f, 1.0f}; // Green = start
            dispatcher.execute(startSphere);

            glm::vec4 endColor = link.direction == components::OffMeshLinkDirection::Bidirectional
                                    ? glm::vec4{0.0f, 1.0f, 0.0f, 1.0f}   // Green = bidirectional
                                    : glm::vec4{1.0f, 0.0f, 0.0f, 1.0f};  // Red = one-way endpoint
            events::debugdraw::DrawSphereCommand endSphere;
            endSphere.center = worldEnd;
            endSphere.radius = link.radius * 0.5f;
            endSphere.color = endColor;
            dispatcher.execute(endSphere);

            // Draw direction arrow (midpoint line segment)
            if (link.direction == components::OffMeshLinkDirection::OneWay)
            {
                glm::vec3 mid = (worldStart + worldEnd) * 0.5f;
                glm::vec3 dir = glm::normalize(worldEnd - worldStart);
                glm::vec3 arrowTip = mid + dir * 0.3f;
                events::debugdraw::DrawLineCommand arrowCmd;
                arrowCmd.start = mid - dir * 0.3f;
                arrowCmd.end = arrowTip;
                arrowCmd.color = lineColor;
                dispatcher.execute(arrowCmd);
            }
        }
    }

    void NavmeshServiceImpl::trackOffMeshLinkTransforms()
    {
        if (!navmeshProvider->hasNavmesh())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::OffMeshLinkComponent, components::TransformComponent>();

        // Track live entity IDs
        std::unordered_set<uint64_t> liveIds;

        for (auto entity : view)
        {
            if (scene::isInEditorSandbox(registry, entity))
                continue;
            const glm::vec3 origin = scene::composeWorldPosition(registry, entity);
            uint64_t id = static_cast<uint64_t>(entity);
            liveIds.insert(id);

            auto it = lastOffMeshLinkPositions.find(id);
            if (it == lastOffMeshLinkPositions.end())
            {
                lastOffMeshLinkPositions[id] = origin;
            }
            else if (it->second != origin)
            {
                const auto& link = view.get<components::OffMeshLinkComponent>(entity);
                glm::vec3 oldStart = it->second + link.startOffset;
                glm::vec3 newStart = origin + link.startOffset;

                auto oldCoord = tileManager.worldToTileCoord(oldStart);
                auto newCoord = tileManager.worldToTileCoord(newStart);

                tileManager.markTileDirty(oldCoord.x, oldCoord.z);
                if (oldCoord != newCoord)
                    tileManager.markTileDirty(newCoord.x, newCoord.z);

                it->second = origin;
            }
        }

        // Remove stale entries for destroyed entities
        for (auto it = lastOffMeshLinkPositions.begin(); it != lastOffMeshLinkPositions.end(); )
        {
            if (liveIds.find(it->first) == liveIds.end())
                it = lastOffMeshLinkPositions.erase(it);
            else
                ++it;
        }
    }

    // === Dynamic Obstacle Support ===

    void NavmeshServiceImpl::trackObstacleTransforms()
    {
        if (!navmeshProvider->hasNavmesh())
            return;
        // A scene bake is re-creating the crowd on a worker (VK-1660): a phantom agent added now would land
        // in the old crowd and keep a stale index. startSceneBake released them; they re-register, and moved
        // obstacles are caught, on the first pass after the bake is harvested.
        if (bakeFuture.valid())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavmeshObstacleComponent, components::TransformComponent>();

        float tileWorldSize = lastBakeSettings.tileSize * lastBakeSettings.cellSize;

        std::unordered_set<uint64_t> liveIds;

        for (auto entity : view)
        {
            if (scene::isInEditorSandbox(registry, entity))
                continue;
            auto& obstacle = view.get<components::NavmeshObstacleComponent>(entity);
            // Inert obstacles (e.g. a placement ghost) neither carve nor avoid.
            // Skip before tracking so they never dirty tiles; the stale-entry
            // sweep below drops any position recorded before they were disabled.
            if (!obstacle.enabled)
                continue;
            uint64_t id = static_cast<uint64_t>(entity);
            liveIds.insert(id);

            glm::vec3 worldPos = scene::composeWorldPosition(registry, entity) + obstacle.offset;

            const auto [it, firstSeen] = lastObstaclePositions.try_emplace(id, TrackedObstacle{worldPos});
            TrackedObstacle& tracked = it->second;

            // Register avoidance-only phantom agents on first sight. A duplicated entity comes with the
            // isRegistered of its source, but without an agent of its own.
            if (obstacle.mode == components::NavmeshObstacleMode::AvoidanceOnly && (firstSeen || !obstacle.isRegistered))
            {
                placeObstacleAgent(obstacle, tracked, worldPos);
                obstacle.isRegistered = true;
                obstacle.lastBakedPosition = worldPos;
                tracked.position = worldPos;
                continue;
            }

            if (firstSeen)
            {
                obstacle.lastBakedPosition = worldPos;
                continue;
            }

            float dist = glm::distance(worldPos, obstacle.lastBakedPosition);
            if (dist < obstacle.movementThreshold)
                continue;

            if (obstacle.mode == components::NavmeshObstacleMode::Carve)
            {
                glm::vec3 half = (obstacle.shape == components::NavmeshObstacleShape::Box)
                    ? obstacle.size * 0.5f
                    : glm::vec3(obstacle.size.x, obstacle.size.y * 0.5f, obstacle.size.x);

                auto dirtyRange = [&](const glm::vec3& pos)
                {
                    auto coordMin = tileManager.worldToTileCoord(pos - half);
                    auto coordMax = tileManager.worldToTileCoord(pos + half);
                    for (int tx = coordMin.x; tx <= coordMax.x; ++tx)
                        for (int tz = coordMin.z; tz <= coordMax.z; ++tz)
                            tileManager.markTileDirty(tx, tz);
                };

                dirtyRange(obstacle.lastBakedPosition);
                dirtyRange(worldPos);
            }
            else if (obstacle.mode == components::NavmeshObstacleMode::AvoidanceOnly)
            {
                placeObstacleAgent(obstacle, tracked, worldPos);
            }

            obstacle.lastBakedPosition = worldPos;
            tracked.position = worldPos;
        }

        // Clean up stale entries and phantom agents: the entity or its component is gone, or it does not count now
        for (auto it = lastObstaclePositions.begin(); it != lastObstaclePositions.end(); )
        {
            if (liveIds.find(it->first) == liveIds.end())
            {
                releaseObstacleAgent(it->second);
                auto enttEntity = static_cast<entt::entity>(it->first);
                if (registry.valid(enttEntity) && registry.all_of<components::NavmeshObstacleComponent>(enttEntity))
                {
                    auto& obs = registry.get<components::NavmeshObstacleComponent>(enttEntity);
                    obs.phantomAgentIndex = -1;
                    obs.isRegistered = false;
                }
                it = lastObstaclePositions.erase(it);
            }
            else
                ++it;
        }
    }

    void NavmeshServiceImpl::placeObstacleAgent(components::NavmeshObstacleComponent& obstacle,
                                                TrackedObstacle& tracked, const glm::vec3& worldPos)
    {
        releaseObstacleAgent(tracked);

        const float radius = (obstacle.shape == components::NavmeshObstacleShape::Box)
            ? glm::max(obstacle.size.x, obstacle.size.z) * 0.5f
            : obstacle.size.x;
        tracked.agentIndex = navmeshProvider->addCrowdAgent(worldPos, radius, obstacle.size.y, 0.0f, 0.0f);
        obstacle.phantomAgentIndex = tracked.agentIndex;
    }

    void NavmeshServiceImpl::releaseObstacleAgent(TrackedObstacle& tracked)
    {
        if (tracked.agentIndex >= 0)
            navmeshProvider->removeCrowdAgent(tracked.agentIndex);
        tracked.agentIndex = -1;
    }

    void NavmeshServiceImpl::cleanupPhantomAgents()
    {
        // The next crowd gives the same indices to other agents, so none may stay behind here.
        for (auto& [id, tracked] : lastObstaclePositions)
            releaseObstacleAgent(tracked);

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavmeshObstacleComponent>();

        for (auto entity : view)
        {
            auto& obstacle = view.get<components::NavmeshObstacleComponent>(entity);
            obstacle.phantomAgentIndex = -1;
            obstacle.isRegistered = false;
        }
    }

    void NavmeshServiceImpl::drawObstacleDebug()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavmeshObstacleComponent, components::TransformComponent>();

        for (auto entity : view)
        {
            if (!scene::isActiveInScene(registry, entity))
                continue;
            const auto& obstacle = view.get<components::NavmeshObstacleComponent>(entity);

            glm::vec3 worldPos = scene::composeWorldPosition(registry, entity) + obstacle.offset;

            glm::vec4 color = (obstacle.mode == components::NavmeshObstacleMode::Carve)
                ? glm::vec4{1.0f, 0.2f, 0.2f, 0.8f}   // Red for carving
                : glm::vec4{1.0f, 1.0f, 0.0f, 0.8f};  // Yellow for avoidance-only

            if (obstacle.shape == components::NavmeshObstacleShape::Box)
            {
                events::debugdraw::DrawBoxCommand boxCmd;
                boxCmd.center = worldPos;
                boxCmd.halfExtents = obstacle.size * 0.5f;
                boxCmd.color = color;
                dispatcher.execute(boxCmd);
            }
            else
            {
                // Approximate cylinder with a box matching its bounding extents
                events::debugdraw::DrawBoxCommand boxCmd;
                boxCmd.center = worldPos;
                boxCmd.halfExtents = glm::vec3(obstacle.size.x, obstacle.size.y * 0.5f, obstacle.size.x);
                boxCmd.color = color;
                dispatcher.execute(boxCmd);
            }
        }
    }

    // === Modifier Volume Support ===

    void NavmeshServiceImpl::trackModifierVolumeTransforms()
    {
        if (!navmeshProvider->hasNavmesh())
            return;

        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavmeshModifierVolumeComponent, components::TransformComponent>();

        std::unordered_set<uint64_t> liveIds;

        for (auto entity : view)
        {
            if (scene::isInEditorSandbox(registry, entity))
                continue;
            const auto& volume = view.get<components::NavmeshModifierVolumeComponent>(entity);
            uint64_t id = static_cast<uint64_t>(entity);
            liveIds.insert(id);

            glm::vec3 worldPos = scene::composeWorldPosition(registry, entity) + volume.offset;

            auto it = lastModifierVolumePositions.find(id);
            if (it == lastModifierVolumePositions.end())
            {
                lastModifierVolumePositions[id] = worldPos;
            }
            else if (it->second != worldPos)
            {
                glm::vec3 half = (volume.shape == components::NavmeshModifierVolumeShape::Box)
                    ? volume.size * 0.5f
                    : glm::vec3(volume.size.x, volume.size.y * 0.5f, volume.size.x);

                auto dirtyRange = [&](const glm::vec3& pos)
                {
                    auto coordMin = tileManager.worldToTileCoord(pos - half);
                    auto coordMax = tileManager.worldToTileCoord(pos + half);
                    for (int tx = coordMin.x; tx <= coordMax.x; ++tx)
                        for (int tz = coordMin.z; tz <= coordMax.z; ++tz)
                            tileManager.markTileDirty(tx, tz);
                };

                dirtyRange(it->second);
                dirtyRange(worldPos);

                it->second = worldPos;
            }
        }

        // Remove stale entries for destroyed entities
        for (auto it = lastModifierVolumePositions.begin(); it != lastModifierVolumePositions.end(); )
        {
            if (liveIds.find(it->first) == liveIds.end())
                it = lastModifierVolumePositions.erase(it);
            else
                ++it;
        }
    }

    void NavmeshServiceImpl::drawModifierVolumeDebug()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavmeshModifierVolumeComponent, components::TransformComponent>();

        for (auto entity : view)
        {
            if (!scene::isActiveInScene(registry, entity))
                continue;
            const auto& volume = view.get<components::NavmeshModifierVolumeComponent>(entity);

            glm::vec3 worldPos = scene::composeWorldPosition(registry, entity) + volume.offset;

            // Cyan/teal color for modifier volumes
            glm::vec4 color{0.0f, 0.8f, 0.8f, 0.6f};

            if (volume.shape == components::NavmeshModifierVolumeShape::Box)
            {
                events::debugdraw::DrawBoxCommand boxCmd;
                boxCmd.center = worldPos;
                boxCmd.halfExtents = volume.size * 0.5f;
                boxCmd.color = color;
                dispatcher.execute(boxCmd);
            }
            else
            {
                events::debugdraw::DrawSphereCommand sphereCmd;
                sphereCmd.center = worldPos;
                sphereCmd.radius = volume.size.x;
                sphereCmd.color = color;
                dispatcher.execute(sphereCmd);
            }
        }
    }

    // === Patrol Routes (VK-1660) ===

    void NavmeshServiceImpl::drawRouteDebug()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        auto& registry = scene::EntityRegistry::getRegistry();
        auto view = registry.view<components::NavRouteComponent>();

        const glm::vec4 pathColor{1.0f, 0.3f, 0.9f, 1.0f};  // magenta legs
        const glm::vec4 firstColor{0.2f, 1.0f, 0.3f, 1.0f}; // green start marker

        for (auto entity : view)
        {
            if (!view.get<components::NavRouteComponent>(entity).showPath || !scene::isActiveInScene(registry, entity))
                continue;

            // The markers in the order FollowRoute walks them: ChildrenComponent order.
            const auto* children = registry.try_get<components::ChildrenComponent>(entity);
            if (!children)
                continue;

            bool hasPrevious = false;
            glm::vec3 previous{0.0f};
            for (entt::entity marker : children->children)
            {
                if (!registry.valid(marker))
                    continue;

                const glm::vec3 point = scene::composeWorldPosition(registry, marker);

                events::debugdraw::DrawSphereCommand markerCmd;
                markerCmd.center = point;
                markerCmd.radius = hasPrevious ? 0.2f : 0.35f;
                markerCmd.color = hasPrevious ? pathColor : firstColor;
                dispatcher.execute(markerCmd);

                if (hasPrevious)
                {
                    events::debugdraw::DrawLineCommand legCmd;
                    legCmd.start = previous;
                    legCmd.end = point;
                    legCmd.color = pathColor;
                    dispatcher.execute(legCmd);
                }

                previous = point;
                hasPrevious = true;
            }
        }
    }

}
