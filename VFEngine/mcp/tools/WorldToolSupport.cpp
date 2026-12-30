#include "WorldToolSupport.hpp"
#include "PathSandbox.hpp"
#include "TerrainToolSupport.hpp"
#include "ToolHelpers.hpp"

#include "events/EventDispatcher.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "world/SectorAssignment.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <filesystem>
#include <format>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace mcp::tools::worldtool
{
    namespace
    {
        constexpr uint64_t bytesPerMB = 1024ull * 1024ull;

        // Longer lists of sectors end in "and N more".
        constexpr std::size_t maxSectorsInText = 10;
        constexpr std::size_t maxNamesInText = 5;
        constexpr std::size_t maxFailedListed = 20;

        uint32_t megabytes(uint64_t bytes)
        {
            const uint64_t whole = bytes / bytesPerMB + (bytes % bytesPerMB != 0 ? 1 : 0);
            return static_cast<uint32_t>(std::min<uint64_t>(whole, std::numeric_limits<uint32_t>::max()));
        }

        env::SectionTable<StreamingSettings> buildStreamingTable()
        {
            using S = StreamingSettings;
            using namespace env;

            SectionTable<S> table;
            table.name = "streaming";
            table.fields = {
                floatField<S, &S::loadRadius>("loadRadius", 1, 32,
                                              "Sectors around the centre whose entities are loaded."),
                floatField<S, &S::prefetchRadius>("prefetchRadius", 0, 40,
                                                  "Sectors whose files are read ahead without spawning entities. "
                                                  "0 = loadRadius (no read-ahead)."),
                floatField<S, &S::unloadRadius>("unloadRadius", 2, 48,
                                                "Sectors. Farther ones unload. Must be above loadRadius and "
                                                "prefetchRadius."),
                intField<S, &S::maxLoadsPerFrame>("maxLoadsPerFrame", 1, 16, "Sector loads started per frame."),
                intField<S, &S::maxPrefetchesPerFrame>("maxPrefetchesPerFrame", 0, 16,
                                                       "Read-aheads started per frame."),
                intField<S, &S::maxUnloadsPerFrame>("maxUnloadsPerFrame", 1, 16, "Sector unloads per frame."),
                intField<S, &S::maxEntitiesPerFrame>("maxEntitiesPerFrame", 1, 64,
                                                     "Entities spawned per frame, shared by all grids."),
                uintField<S, &S::maxPrefetchMB>("maxPrefetchMB", 0, 65536,
                                                "Memory for files read ahead, in MB. 0 = no limit."),
                uintField<S, &S::maxHlodProxyMB>("maxHlodProxyMB", 0, 65536,
                                                 "Memory for HLOD proxy geometry, in MB. 0 = no limit."),
                uintField<S, &S::maxLoadedSectors>("maxLoadedSectors", 0, 256,
                                                   "Loaded sectors at once. 0 = no limit."),
                intField<S, &S::maxTerrainLoadsPerFrame>("maxTerrainLoadsPerFrame", 1, 16,
                                                         "Terrain tiles loaded per frame. Scope world only, used from "
                                                         "the next world load."),
                intField<S, &S::maxTerrainUnloadsPerFrame>("maxTerrainUnloadsPerFrame", 1, 16,
                                                           "Terrain tiles unloaded per frame. Scope world only, used "
                                                           "from the next world load."),
                floatField<S, &S::lookaheadSeconds>("lookaheadSeconds", 0, 5,
                                                    "Loads first where the centre will be this many seconds ahead. "
                                                    "0 = off."),
                floatField<S, &S::viewBiasStrength>("viewBiasStrength", 0, 4,
                                                    "Loads sectors in view before those behind the camera. 0 = off. "
                                                    "Play mode only."),
                floatField<S, &S::teleportThresholdSectors>("teleportThresholdSectors", 0, 16,
                                                            "A move of more sectors than this in one frame is a jump, "
                                                            "which opens a burst. 0 = 2 sectors."),
                intField<S, &S::burstFrames>("burstFrames", 0, 120,
                                             "Frames with the burst budgets after a jump. 0 = no burst."),
                intField<S, &S::maxLoadsPerFrameBurst>("maxLoadsPerFrameBurst", 0, 64,
                                                       "Sector loads per frame in a burst. 0 = 4 x maxLoadsPerFrame."),
                intField<S, &S::maxEntitiesPerFrameBurst>("maxEntitiesPerFrameBurst", 0, 256,
                                                          "Spawns per frame in a burst. 0 = 4 x maxEntitiesPerFrame."),
                boolField<S, &S::editModeStreaming>("editModeStreaming",
                                                    "Stream around the viewport camera in Edit mode too. One grid with "
                                                    "true switches it on for all grids.")
            };
            return table;
        }

        // "0 'Default', 1 'Clutter'"
        std::string gridsText(const std::vector<events::world::WorldGridInfo>& grids)
        {
            std::string out;
            for (const events::world::WorldGridInfo& grid : grids)
            {
                out += (out.empty() ? "" : ", ") + std::to_string(grid.gridIndex) + " '" + grid.name + "'";
            }
            return out.empty() ? std::string("no grids") : out;
        }

        // "[3, 1], [3, 2] on grid 1"
        std::string dirtySectorsText(const services::WorldFileStatus& status)
        {
            std::string out;
            std::size_t shown = 0;
            for (std::size_t grid = 0; grid < status.dirtySectors.size(); ++grid)
            {
                for (const world::SectorCoord& coord : status.dirtySectors[grid])
                {
                    if (shown == maxSectorsInText)
                    {
                        return out + " and " + std::to_string(dirtySectorCount(status) - shown) + " more";
                    }
                    out += (out.empty() ? "" : ", ") + coordText(coord) +
                        (grid == world::kPrimaryGridIndex ? "" : " on grid " + std::to_string(grid));
                    ++shown;
                }
            }
            return out;
        }

        int32_t requireSectorAxis(const nlohmann::json& value)
        {
            const bool whole = value.is_number_integer() ||
                (value.is_number_float() && std::trunc(value.get<double>()) == value.get<double>());
            const double number = whole ? value.get<double>() : 0.0;
            if (!whole || number < world::kMinSectorCoord || number > world::kMaxSectorCoord)
            {
                throw ArgError("argument 'sector' must be [x, z], two integers between " +
                               std::to_string(world::kMinSectorCoord) + " and " +
                               std::to_string(world::kMaxSectorCoord) + " (got " + env::detail::valueText(value) + ")");
            }
            return static_cast<int32_t>(number);
        }

        // What saveWorld wrote, from the sectors before and after: a changed sector, one that got its first file,
        // or one whose entity list changed in the save itself.
        uint32_t countWrittenSectors(const std::vector<services::WorldSectorSummary>& before,
                                     const std::vector<services::WorldSectorSummary>& after)
        {
            std::unordered_map<world::SectorCoord, services::WorldSectorSummary, world::SectorCoordHash> earlier;
            for (const services::WorldSectorSummary& sector : before)
            {
                earlier.emplace(sector.coord, sector);
            }

            uint32_t written = 0;
            for (const services::WorldSectorSummary& sector : after)
            {
                if (sector.dirty || !sector.hasFile)
                {
                    continue;
                }
                const auto it = earlier.find(sector.coord);
                if (it == earlier.end() || it->second.dirty || !it->second.hasFile ||
                    (it->second.state == world::SectorState::Loaded && sector.state == world::SectorState::Loaded &&
                     it->second.entityCount != sector.entityCount))
                {
                    ++written;
                }
            }
            return written;
        }

        // "[3, 1], [3, 2] on grid 1 and 4 more", from describeSector texts
        std::string sectorListText(const std::vector<std::string>& sectors)
        {
            std::string out;
            for (std::size_t i = 0; i < sectors.size(); ++i)
            {
                if (i == maxSectorsInText)
                {
                    return out + " and " + std::to_string(sectors.size() - i) + " more";
                }
                out += (out.empty() ? "" : ", ") + sectors[i];
            }
            return out;
        }
    }

    // ------------------------------------------------------------------
    // Streaming config
    // ------------------------------------------------------------------

    const env::SectionTable<StreamingSettings>& streamingTable()
    {
        static const env::SectionTable<StreamingSettings> table = buildStreamingTable();
        return table;
    }

    StreamingSettings streamingSettings(const world::SectorStreamingConfig& config)
    {
        StreamingSettings out;
        out.loadRadius = config.loadRadius;
        out.prefetchRadius = config.prefetchRadius;
        out.unloadRadius = config.unloadRadius;
        out.maxLoadsPerFrame = config.maxLoadsPerFrame;
        out.maxPrefetchesPerFrame = config.maxPrefetchesPerFrame;
        out.maxUnloadsPerFrame = config.maxUnloadsPerFrame;
        out.maxEntitiesPerFrame = config.maxEntitiesPerFrame;
        out.maxPrefetchMB = megabytes(config.maxPrefetchBytes);
        out.maxHlodProxyMB = megabytes(config.maxHLODProxyBytes);
        out.maxLoadedSectors = config.maxLoadedSectors;
        out.maxTerrainLoadsPerFrame = config.maxTerrainLoadsPerFrame;
        out.maxTerrainUnloadsPerFrame = config.maxTerrainUnloadsPerFrame;
        out.lookaheadSeconds = config.lookaheadSeconds;
        out.viewBiasStrength = config.viewBiasStrength;
        out.teleportThresholdSectors = config.teleportThresholdSectors;
        out.burstFrames = config.burstFrames;
        out.maxLoadsPerFrameBurst = config.maxLoadsPerFrameBurst;
        out.maxEntitiesPerFrameBurst = config.maxEntitiesPerFrameBurst;
        out.editModeStreaming = config.editModeStreaming;
        return out;
    }

    world::SectorStreamingConfig withStreamingSettings(world::SectorStreamingConfig base,
                                                       const StreamingSettings& settings)
    {
        base.loadRadius = settings.loadRadius;
        base.prefetchRadius = settings.prefetchRadius;
        base.unloadRadius = settings.unloadRadius;
        base.maxLoadsPerFrame = settings.maxLoadsPerFrame;
        base.maxPrefetchesPerFrame = settings.maxPrefetchesPerFrame;
        base.maxUnloadsPerFrame = settings.maxUnloadsPerFrame;
        base.maxEntitiesPerFrame = settings.maxEntitiesPerFrame;
        if (settings.maxPrefetchMB != megabytes(base.maxPrefetchBytes))
        {
            base.maxPrefetchBytes = settings.maxPrefetchMB * bytesPerMB;
        }
        if (settings.maxHlodProxyMB != megabytes(base.maxHLODProxyBytes))
        {
            base.maxHLODProxyBytes = settings.maxHlodProxyMB * bytesPerMB;
        }
        base.maxLoadedSectors = settings.maxLoadedSectors;
        base.maxTerrainLoadsPerFrame = settings.maxTerrainLoadsPerFrame;
        base.maxTerrainUnloadsPerFrame = settings.maxTerrainUnloadsPerFrame;
        base.lookaheadSeconds = settings.lookaheadSeconds;
        base.viewBiasStrength = settings.viewBiasStrength;
        base.teleportThresholdSectors = settings.teleportThresholdSectors;
        base.burstFrames = settings.burstFrames;
        base.maxLoadsPerFrameBurst = settings.maxLoadsPerFrameBurst;
        base.maxEntitiesPerFrameBurst = settings.maxEntitiesPerFrameBurst;
        base.editModeStreaming = settings.editModeStreaming;
        return base;
    }

    std::string radiusProblem(const StreamingSettings& settings)
    {
        const float load = settings.loadRadius;
        const float prefetch = settings.prefetchRadius;
        if (prefetch != 0.0f && prefetch < load)
        {
            return std::format("prefetchRadius {} is below loadRadius {}; use 0 (no read-ahead) or at least loadRadius",
                               prefetch, load);
        }
        const float outer = std::max(load, prefetch);
        if (settings.unloadRadius <= outer)
        {
            return std::format("unloadRadius {} must be above {} ({}), or sectors would load and unload in turns",
                               settings.unloadRadius, outer, prefetch > load ? "prefetchRadius" : "loadRadius");
        }
        return {};
    }

    StreamingSettings patchStreaming(const StreamingSettings& base, const nlohmann::json& patch)
    {
        const env::SectionTable<StreamingSettings>& table = streamingTable();
        const nlohmann::json wanted = env::dropUnchanged(table, base, patch, "config");
        if (wanted.is_object() && wanted.empty())
        {
            return base;
        }
        StreamingSettings staged = env::strictPatch(table, base, wanted, "config");
        // No read-ahead stays no read-ahead. The engine spells the radius out in a session override, so a new
        // loadRadius alone would leave the old number behind.
        if (!patch.contains("prefetchRadius") && staged.loadRadius != base.loadRadius &&
            base.prefetchRadius <= base.loadRadius)
        {
            staged.prefetchRadius = 0.0f;
        }
        if (staged.loadRadius != base.loadRadius || staged.prefetchRadius != base.prefetchRadius ||
            staged.unloadRadius != base.unloadRadius)
        {
            if (const std::string problem = radiusProblem(staged); !problem.empty())
            {
                throw ArgError("config: " + problem);
            }
        }
        return staged;
    }

    nlohmann::json streamingJson(const world::SectorStreamingConfig& config)
    {
        return env::toJson(streamingTable(), streamingSettings(config));
    }

    // ------------------------------------------------------------------
    // The open world
    // ------------------------------------------------------------------

    bool isPlaying()
    {
        return events::EventDispatcher::instance().query(events::editor::IsPlayModeQuery{});
    }

    void requireWorld()
    {
        if (!isWorldModeActive())
        {
            throw std::runtime_error("No world is open. world_create converts the open scene, world_load opens a "
                                     ".vfworld, and a scene saved with a world opens it by itself.");
        }
    }

    services::WorldFileStatus worldFileStatus(bool compareContent)
    {
        events::world::GetWorldFileStatusQuery query;
        query.compareContent = compareContent;
        return events::EventDispatcher::instance().query(query);
    }

    services::WorldStreamingStatus worldStreamingStatus()
    {
        return events::EventDispatcher::instance().query(events::world::GetWorldStreamingStatusQuery{});
    }

    std::vector<events::world::WorldGridInfo> worldGrids()
    {
        return events::EventDispatcher::instance().query(events::world::GetWorldGridsQuery{});
    }

    std::vector<services::WorldSectorSummary> gridSectors(uint8_t gridIndex)
    {
        events::world::GetWorldSectorsQuery query;
        query.gridIndex = gridIndex;
        return events::EventDispatcher::instance().query(query);
    }

    events::world::WorldGridInfo requireGrid(const ArgReader& reader)
    {
        const int64_t index = reader.optIntInRange("grid", 0, world::kMaxGrids - 1, world::kPrimaryGridIndex);
        std::vector<events::world::WorldGridInfo> grids = worldGrids();
        for (events::world::WorldGridInfo& grid : grids)
        {
            if (grid.gridIndex == index)
            {
                return std::move(grid);
            }
        }
        throw std::runtime_error("grid " + std::to_string(index) + " does not exist; the world has " + gridsText(grids));
    }

    std::string shownPath(const std::string& enginePath)
    {
        const std::optional<std::filesystem::path> root = tryTerrainProjectRoot();
        return projectRelativeUtf8(root, terrainEnginePath(root, enginePath));
    }

    std::string engineFailure(const std::string& what)
    {
        return what + " (see logs_read)";
    }

    std::string countText(std::size_t count, const char* one, const char* many)
    {
        return std::to_string(count) + " " + (count == 1 ? one : many);
    }

    std::string namesText(const std::vector<std::string>& names)
    {
        std::string out;
        for (std::size_t i = 0; i < names.size(); ++i)
        {
            if (i == maxNamesInText)
            {
                return out + " and " + std::to_string(names.size() - i) + " more";
            }
            out += (out.empty() ? "'" : ", '") + names[i] + "'";
        }
        return out;
    }

    // ------------------------------------------------------------------
    // Sectors
    // ------------------------------------------------------------------

    nlohmann::json coordJson(const world::SectorCoord& coord)
    {
        return nlohmann::json::array({coord.x, coord.z});
    }

    std::string coordText(const world::SectorCoord& coord)
    {
        return "[" + std::to_string(coord.x) + ", " + std::to_string(coord.z) + "]";
    }

    std::string describeSector(uint8_t grid, const world::SectorCoord& coord)
    {
        return coordText(coord) + (grid == world::kPrimaryGridIndex ? "" : " on grid " + std::to_string(grid));
    }

    world::SectorCoord sectorAt(const glm::vec2& position, const world::SectorConfig& config, const char* argument)
    {
        const double size = config.sectorWorldSize;
        const double lowest = static_cast<double>(world::kMinSectorCoord) * size;
        const double end = (static_cast<double>(world::kMaxSectorCoord) + 1.0) * size;
        if (position.x < lowest || position.x >= end || position.y < lowest || position.y >= end)
        {
            throw ArgError(std::format("argument '{}' lies outside the world: sectors of {} metres reach from {} to {} "
                                       "metres on both axes",
                                       argument, config.sectorWorldSize, lowest, end));
        }
        return world::worldPositionToSectorCoord(glm::vec3(position.x, 0.0f, position.y), config);
    }

    std::optional<world::SectorCoord> optSector(const ArgReader& reader, const world::SectorConfig& config)
    {
        if (reader.has("sector") && reader.has("position"))
        {
            throw ArgError("give 'sector' or 'position', not both");
        }
        if (reader.has("position"))
        {
            return sectorAt(reader.requireGroundPoint("position"), config, "position");
        }
        if (!reader.has("sector"))
        {
            return std::nullopt;
        }
        const nlohmann::json& value = reader.raw("sector");
        if (!value.is_array() || value.size() != 2)
        {
            throw ArgError("argument 'sector' must be [x, z] (got " + env::detail::valueText(value) + ")");
        }
        return world::SectorCoord(requireSectorAxis(value[0]), requireSectorAxis(value[1]));
    }

    std::string sectorStateName(const services::WorldSectorSummary& sector)
    {
        switch (sector.state)
        {
        case world::SectorState::Unloaded: return "unloaded";
        case world::SectorState::Loading: return "loading";
        case world::SectorState::Loaded: return sector.ready ? "loaded" : "loading";
        case world::SectorState::Unloading: return "unloading";
        case world::SectorState::Prefetching: return "prefetching";
        case world::SectorState::Prefetched: return "prefetched";
        }
        return "unknown";
    }

    nlohmann::json sectorJson(const services::WorldSectorSummary& sector)
    {
        return {
            {"sector", coordJson(sector.coord)},
            {"state", sectorStateName(sector)},
            {"ready", sector.ready},
            {"dirty", sector.dirty},
            {"entityCount", sector.entityCount},
            {"hasFile", sector.hasFile},
            {"failed", sector.loadFailed},
            {"incomplete", sector.incomplete}
        };
    }

    nlohmann::json sectorBoundsJson(const world::SectorCoord& coord, const world::SectorConfig& config)
    {
        const auto edge = [&config](int32_t axis)
        {
            return env::floatJson(static_cast<float>(axis) * config.sectorWorldSize);
        };
        return {
            {"min", nlohmann::json::array({edge(coord.x), edge(coord.z)})},
            {"max", nlohmann::json::array({edge(coord.x + 1), edge(coord.z + 1)})}
        };
    }

    std::string membershipName(services::SectorMembership membership)
    {
        switch (membership)
        {
        case services::SectorMembership::Sector: return "sector";
        case services::SectorMembership::Waiting: return "waiting";
        case services::SectorMembership::AlwaysLoaded: return "alwaysLoaded";
        case services::SectorMembership::NotStreamed: return "notStreamed";
        case services::SectorMembership::Unassigned: return "unassigned";
        }
        return "unassigned";
    }

    // ------------------------------------------------------------------
    // Entities whose sector is not loaded
    // ------------------------------------------------------------------

    namespace
    {
        // Every grid's sectors, read once for a walk over many entities.
        struct SectorTable
        {
            std::vector<world::SectorConfig> configs;
            std::vector<std::unordered_map<world::SectorCoord, services::WorldSectorSummary, world::SectorCoordHash>>
                sectors;
        };

        SectorTable readSectorTable()
        {
            SectorTable table;
            for (const events::world::WorldGridInfo& grid : worldGrids())
            {
                table.configs.push_back(grid.sectorConfig);
                auto& sectors = table.sectors.emplace_back();
                for (const services::WorldSectorSummary& sector : gridSectors(grid.gridIndex))
                {
                    sectors.emplace(sector.coord, sector);
                }
            }
            return table;
        }

        services::EntitySectorInfo sectorInfo(const services::EntityHandle& entity)
        {
            events::world::GetEntitySectorQuery query;
            query.entity = entity;
            return events::EventDispatcher::instance().query(query);
        }

        // Does the sector still list this entity? A dynamic one stays listed when its sector unloads; one that is
        // not listed any more is about to be destroyed.
        bool listsEntity(uint8_t grid, const world::SectorCoord& coord, const services::EntityHandle& entity)
        {
            events::world::GetSectorContentsQuery query;
            query.gridIndex = grid;
            query.coord = coord;
            const services::WorldSectorContents contents = events::EventDispatcher::instance().query(query);
            return std::any_of(contents.entities.begin(), contents.entities.end(),
                               [&entity](const services::WorldSectorEntity& listed) { return listed.entity == entity; });
        }

        // The sector that a root entity belongs to when it stands at `position`.
        world::SectorAssignment sectorUnder(const services::EntityHandle& root, const glm::vec3& position,
                                            const SectorTable& table)
        {
            events::scene::GetEntityStreamingGridQuery streamingGrid;
            streamingGrid.entity = root;
            world::EntityStreamingTraits traits;
            traits.hasTransform = true;
            traits.position = position;
            traits.gridIndex = events::EventDispatcher::instance().query(streamingGrid);
            return world::resolveSectorAssignment(traits, table.configs);
        }

        std::optional<UnloadedSector> unloadedSectorOf(const services::EntityData& root,
                                                       const services::EntitySectorInfo& info, const SectorTable& table)
        {
            const bool mapped = info.membership == services::SectorMembership::Sector;
            if (!mapped && info.membership != services::SectorMembership::Unassigned)
            {
                return std::nullopt;
            }
            uint8_t gridIndex = info.gridIndex;
            world::SectorCoord coord = info.coord;
            if (!mapped)
            {
                const world::SectorAssignment assignment = sectorUnder(root.handle, root.localTransform.position, table);
                gridIndex = assignment.gridIndex;
                coord = assignment.coord;
            }
            if (gridIndex >= table.sectors.size())
            {
                return std::nullopt;
            }
            const auto it = table.sectors[gridIndex].find(coord);
            if (it == table.sectors[gridIndex].end() || !it->second.hasFile ||
                it->second.state == world::SectorState::Loaded || (mapped && !listsEntity(gridIndex, coord, root.handle)))
            {
                return std::nullopt;
            }
            return UnloadedSector{gridIndex, coord, it->second.state == world::SectorState::Loading,
                                  it->second.loadFailed};
        }
    }

    std::optional<UnloadedSector> unloadedSectorOf(const services::EntityHandle& root)
    {
        if (!isWorldModeActive())
        {
            return std::nullopt;
        }
        const std::optional<services::EntityData> entity = findEntity(root);
        return entity.has_value() ? unloadedSectorOf(*entity, sectorInfo(root), readSectorTable()) : std::nullopt;
    }

    SectorExit checkSectorExit(const services::EntityData& entity, const std::string& action,
                               const std::optional<glm::vec3>& newPosition)
    {
        if (!isWorldModeActive() || !entity.parent.has_value() || *entity.parent != sceneRoot())
        {
            return {};
        }
        const SectorTable table = readSectorTable();
        const std::optional<UnloadedSector> sector = unloadedSectorOf(entity, sectorInfo(entity.handle), table);
        if (!sector.has_value() || isPlaying())
        {
            return {};
        }
        if (newPosition.has_value())
        {
            const world::SectorAssignment target = sectorUnder(entity.handle, *newPosition, table);
            if (target.gridIndex == sector->gridIndex && target.coord == sector->coord)
            {
                return {};
            }
        }

        const std::string name = describeSector(sector->gridIndex, sector->coord);
        SectorExit out;
        if (sector->loadFailed)
        {
            out.warning = "The file of sector " + name + " could not be read (see logs_read). It may still hold '" +
                entity.name + "' as it was: if the file is repaired, that copy comes back when the sector streams.";
            return out;
        }
        out.refusal = "Cannot " + action + " '" + entity.name + "'" + (newPosition.has_value() ? " to another sector" : "") +
            ": its sector " + name +
            (sector->loading ? " is still loading. " + std::string(waitUntilSettled)
                             : " is not loaded, and the sector's file would bring the old entity back. Load it with "
                               "world_sector_load {sector:" + coordText(sector->coord) +
                               (sector->gridIndex == world::kPrimaryGridIndex
                                    ? "" : ", grid:" + std::to_string(sector->gridIndex)) +
                               "}, wait with world_streaming_status {waitMs}, then call this again.");
        return out;
    }

    RootCounts countRoots()
    {
        RootCounts counts;
        const SectorTable table = readSectorTable();
        if (table.configs.empty())
        {
            return counts;
        }
        const std::optional<services::EntityData> root = findEntity(sceneRoot());
        if (!root.has_value())
        {
            return counts;
        }
        for (const services::EntityHandle& child : root->children)
        {
            const services::EntitySectorInfo info = sectorInfo(child);
            const bool mapped = info.membership == services::SectorMembership::Sector;
            if (mapped)
            {
                ++counts.inSectors;
                events::scene::IsEntityStaticQuery isStatic;
                isStatic.entity = child;
                if (events::EventDispatcher::instance().query(isStatic))
                {
                    continue; // unloads with its sector, so it is alive only while that is loaded
                }
            }
            else if (info.membership != services::SectorMembership::Unassigned)
            {
                counts.alwaysLoaded += info.membership != services::SectorMembership::Waiting ? 1 : 0;
                continue;
            }

            const std::optional<services::EntityData> entity = findEntity(child);
            // The proxies of distant sectors hang below the scene root too (HLODProxyManager names them so).
            if (!entity.has_value() || (!mapped && entity->name.starts_with("HLOD_")))
            {
                continue;
            }
            if (mapped)
            {
                counts.dynamicNames.push_back(entity->name);
            }
            const std::optional<UnloadedSector> sector = unloadedSectorOf(*entity, info, table);
            if (sector.has_value() && !(mapped && sector->loading))
            {
                counts.unassignedNames.push_back(entity->name);
                const std::string text = describeSector(sector->gridIndex, sector->coord);
                if (std::find(counts.unassignedSectors.begin(), counts.unassignedSectors.end(), text) ==
                    counts.unassignedSectors.end())
                {
                    counts.unassignedSectors.push_back(text);
                }
            }
            else if (!mapped)
            {
                counts.outsideNames.push_back(entity->name);
            }
        }
        return counts;
    }

    namespace
    {
        // Why edits to the unassigned entities get lost.
        std::string unassignedText(const RootCounts& roots)
        {
            return countText(roots.unassignedNames.size(), "entity of the scene belongs", "entities of the scene belong") +
                " to no loaded sector (" + namesText(roots.unassignedNames) + "), so edits reach only the scene file, and an "
                "older copy in a sector file comes back when that sector streams. Load these sectors with "
                "world_sector_load: " + sectorListText(roots.unassignedSectors) + ". Do it before you edit; after an edit, "
                "load them and then run scene_save.";
        }
    }

    std::vector<std::string> sectorWarnings(const RootCounts& roots)
    {
        std::vector<std::string> out;
        if (!roots.unassignedNames.empty())
        {
            out.push_back(unassignedText(roots));
        }
        if (!roots.outsideNames.empty())
        {
            out.push_back(countText(roots.outsideNames.size(), "entity of the scene lies", "entities of the scene lie") +
                          " in no sector (" + namesText(roots.outsideNames) + "). Such an entity never unloads, and only "
                          "the scene file keeps it. If it was moved here from a sector that was not loaded, for example in "
                          "the viewport, that sector's file still holds it at the old place: load that sector with "
                          "world_sector_load, then run scene_save. entity_set_streaming {spatiallyLoaded:false} marks one "
                          "that shall always stay loaded.");
        }
        return out;
    }

    // ------------------------------------------------------------------
    // Streaming status
    // ------------------------------------------------------------------

    const char* const waitUntilSettled =
        "Wait until world_streaming_status {waitMs} says settled, then call this again.";

    const char* const nothingStreams =
        "Nothing streams in Edit mode: call play_start, or world_set_streaming {config:{editModeStreaming:true}}.";

    nlohmann::json statusJson(const services::WorldStreamingStatus& status)
    {
        nlohmann::json notes = nlohmann::json::array();
        nlohmann::json failed = nlohmann::json::array();
        for (std::size_t i = 0; i < std::min(status.failedSectors.size(), maxFailedListed); ++i)
        {
            const auto& [grid, coord] = status.failedSectors[i];
            failed.push_back({{"grid", grid}, {"sector", coordJson(coord)}});
        }

        // The engine reports the viewport's position too while nothing streams around it.
        const bool hasCentre = status.worldMode && (status.streamingActive || status.testCentre);
        nlohmann::json source; // null without a centre
        if (hasCentre)
        {
            source = status.testCentre ? "test" : (isPlaying() ? "camera" : "viewport");
        }

        if (!status.worldMode)
        {
            notes.push_back("No world is open.");
        }
        else
        {
            if (!status.streamingActive)
            {
                notes.push_back(nothingStreams);
            }
            if (status.paused)
            {
                notes.push_back("Streaming is paused: settled only says that no work is in flight. "
                                "world_streaming_control {step:true} runs one pass, {paused:false} resumes.");
            }
            if (status.heldActions > 0)
            {
                notes.push_back("The last pass wanted " +
                                countText(status.heldActions, "more load or unload", "more loads or unloads") +
                                " that a limit (maxLoadedSectors, maxPrefetchMB) or the editor's selection held back.");
            }
            if (!status.failedSectors.empty())
            {
                notes.push_back("The files of failedSectors could not be read (see logs_read). world_sector_load tries "
                                "one again.");
            }
        }

        return {
            {"worldMode", status.worldMode},
            {"settled", status.settled},
            {"streamingActive", status.streamingActive},
            {"paused", status.paused},
            {"centre", hasCentre ? env::vec3Json(status.centre) : nlohmann::json(nullptr)},
            {"centreSource", std::move(source)},
            {"scriptSources", status.scriptSources},
            {"pending", {
                {"fileLoads", status.pendingFileLoads},
                {"entitySpawns", status.pendingEntitySpawns},
                {"entityUnloads", status.pendingEntityUnloads},
                {"hlodLoads", status.pendingHlodLoads},
                {"sectorAssignments", status.pendingAssignments}
            }},
            {"sectors", {
                {"loaded", status.loadedSectors},
                {"loading", status.loadingSectors},
                {"prefetching", status.prefetchingSectors},
                {"prefetched", status.prefetchedSectors},
                {"total", status.totalSectors}
            }},
            {"burstFramesRemaining", status.burstFramesRemaining},
            {"heldActions", status.heldActions},
            {"dirtySectors", status.dirtySectors},
            {"failedSectors", std::move(failed)},
            {"failedSectorCount", status.failedSectors.size()},
            {"notes", std::move(notes)}
        };
    }

    // ------------------------------------------------------------------
    // Saving
    // ------------------------------------------------------------------

    const char* const finishWithSceneSave =
        "The scene file can still hold older copies of the entities in loaded sectors, and at the next scene_load those "
        "win over what world_save wrote. Run scene_save to finish.";

    uint32_t dirtySectorCount(const services::WorldFileStatus& status)
    {
        std::size_t count = 0;
        for (const std::vector<world::SectorCoord>& sectors : status.dirtySectors)
        {
            count += sectors.size();
        }
        return static_cast<uint32_t>(count);
    }

    std::string unsavedText(const services::WorldFileStatus& status)
    {
        std::string out;
        const auto add = [&out](const std::string& part) { out += (out.empty() ? "" : ", ") + part; };
        if (const uint32_t sectors = dirtySectorCount(status); sectors > 0)
        {
            add(countText(sectors, "changed sector", "changed sectors") + " " + dirtySectorsText(status));
        }
        else if (status.unsavedEntities > 0)
        {
            // An entity that joined a sector made that sector dirty too, so this alone is rare.
            add(countText(status.unsavedEntities, "new entity", "new entities"));
        }
        if (status.waitingEntities > 0)
        {
            add(countText(status.waitingEntities, "entity", "entities") + " without a sector yet");
        }
        if (status.settingsEdited)
        {
            add("the world settings");
        }
        return out;
    }

    WorldSaveReport saveOpenWorld()
    {
        auto& dispatcher = events::EventDispatcher::instance();
        WorldSaveReport report;

        // Component edits do not mark their sector by themselves, so compare the content first.
        const services::WorldFileStatus before = worldFileStatus(true);
        report.path = shownPath(before.filePath);
        report.after = before;
        if (!before.saveRefusal.empty())
        {
            report.error = "Cannot save the world: " + before.saveRefusal;
            return report;
        }

        const std::vector<events::world::WorldGridInfo> grids = worldGrids();
        std::vector<std::vector<services::WorldSectorSummary>> sectorsBefore;
        for (const events::world::WorldGridInfo& grid : grids)
        {
            sectorsBefore.push_back(gridSectors(grid.gridIndex));
        }

        std::string failure;
        try
        {
            if (!dispatcher.execute(events::world::SaveWorldCommand{}))
            {
                failure = "the world file could not be written";
            }
        }
        catch (const std::exception& e)
        {
            failure = e.what();
        }

        report.after = worldFileStatus(false);
        std::vector<std::string> incomplete; // changed, but the engine does not write them
        for (std::size_t i = 0; i < grids.size(); ++i)
        {
            const std::vector<services::WorldSectorSummary> sectorsAfter = gridSectors(grids[i].gridIndex);
            report.sectorsWritten += countWrittenSectors(sectorsBefore[i], sectorsAfter);
            for (const services::WorldSectorSummary& sector : sectorsAfter)
            {
                if (sector.dirty && sector.incomplete)
                {
                    incomplete.push_back(describeSector(grids[i].gridIndex, sector.coord));
                }
            }
        }

        if (const uint32_t left = dirtySectorCount(report.after); left > 0)
        {
            failure = countText(left, "sector was", "sectors were") + " NOT written: " + dirtySectorsText(report.after);
        }
        if (!failure.empty())
        {
            report.error = engineFailure("Saving the world failed: " + failure);
            if (!incomplete.empty())
            {
                report.error += ". These sectors cannot be saved, because an entity in their file could not be read and a "
                    "save would drop it: " + sectorListText(incomplete) + ". Repair the file, then run world_sector_unload "
                    "{discardChanges:true} and world_sector_load for the sector; that gives up its unsaved edits";
            }
            return report;
        }

        if (report.after.waitingEntities > 0)
        {
            report.warnings.push_back(
                countText(report.after.waitingEntities, "entity is", "entities are") +
                " not in a sector file yet: the sector is still loading, or its file could not be read "
                "(failedSectors in world_streaming_status). Run scene_save again when streaming is settled.");
        }
        for (std::string& warning : sectorWarnings(countRoots()))
        {
            report.warnings.push_back(std::move(warning));
        }
        report.ok = true;
        return report;
    }

    // ------------------------------------------------------------------
    // New entities
    // ------------------------------------------------------------------

    void pinAlwaysLoaded(const services::EntityHandle& entity)
    {
        if (!isWorldModeActive())
        {
            return;
        }
        events::scene::SetEntitySpatiallyLoadedCommand command;
        command.entity = entity;
        command.spatiallyLoaded = false;
        if (!events::EventDispatcher::instance().execute(command))
        {
            throw std::runtime_error("The engine did not make entity " +
                                     std::to_string(static_cast<uint32_t>(entity.id)) +
                                     " always loaded (see logs_read)");
        }
    }
}
