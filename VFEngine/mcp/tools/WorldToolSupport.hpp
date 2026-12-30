#pragma once

#include "SettingsTable.hpp"
#include "../protocol/ArgReader.hpp"

#include "data/DTOs.hpp"
#include "data/EntityHandle.hpp"
#include "data/WorldInspectionData.hpp"
#include "events/world/WorldSectorEvents.hpp"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// VK-1845 helpers shared by the world tools (WorldTools.cpp, WorldSectorTools.cpp) and by the existing tools
// that have to know about World mode: scene_save, play_start, route_create and water_create_body. Every function
// that dispatches runs on the main thread; the others say "Any thread".
//
// Deliberately free of ToolHelpers.hpp: SceneTools.cpp includes this header and keeps its own file-local
// entityId(), which ToolHelpers' mcp::tools::entityId would make ambiguous.
namespace mcp::tools::worldtool
{
    // ------------------------------------------------------------------
    // Streaming config
    // ------------------------------------------------------------------

    // world::SectorStreamingConfig as the tools show it: the byte limits in MB, without the HLOD radii (the HLOD
    // tab edits HLODConfig).
    struct StreamingSettings
    {
        float loadRadius = 0.0f;
        float prefetchRadius = 0.0f;
        float unloadRadius = 0.0f;
        int maxLoadsPerFrame = 0;
        int maxPrefetchesPerFrame = 0;
        int maxUnloadsPerFrame = 0;
        int maxEntitiesPerFrame = 0;
        uint32_t maxPrefetchMB = 0;
        uint32_t maxHlodProxyMB = 0;
        uint32_t maxLoadedSectors = 0;
        int maxTerrainLoadsPerFrame = 0;
        int maxTerrainUnloadsPerFrame = 0;
        float lookaheadSeconds = 0.0f;
        float viewBiasStrength = 0.0f;
        float teleportThresholdSectors = 0.0f;
        int burstFrames = 0;
        int maxLoadsPerFrameBurst = 0;
        int maxEntitiesPerFrameBurst = 0;
        bool editModeStreaming = false;
    };

    // Ranges: the sliders of the World Sectors window. Any thread.
    const env::SectionTable<StreamingSettings>& streamingTable();

    // Any thread. A byte limit that is not a whole number of MB is rounded up, so a limit never reads as 0 (no limit).
    StreamingSettings streamingSettings(const world::SectorStreamingConfig& config);

    // Any thread. `base` with the settings written over it. A byte limit whose MB value did not change keeps its
    // exact bytes, and the HLOD radii stay `base`'s.
    world::SectorStreamingConfig withStreamingSettings(world::SectorStreamingConfig base,
                                                       const StreamingSettings& settings);

    // Any thread. Why the three radii do not fit together, or "".
    std::string radiusProblem(const StreamingSettings& settings);

    // Any thread. `base` with the keys of `patch` that change something, checked like every settings patch.
    // Radii are checked together only when the patch changes one, so a file with odd radii stays editable.
    StreamingSettings patchStreaming(const StreamingSettings& base, const nlohmann::json& patch);

    // Any thread. Every key of streamingTable().
    nlohmann::json streamingJson(const world::SectorStreamingConfig& config);

    // ------------------------------------------------------------------
    // The open world
    // ------------------------------------------------------------------

    bool isPlaying();

    // Throws when no world is open.
    void requireWorld();

    services::WorldFileStatus worldFileStatus(bool compareContent);
    services::WorldStreamingStatus worldStreamingStatus();
    std::vector<events::world::WorldGridInfo> worldGrids();
    std::vector<services::WorldSectorSummary> gridSectors(uint8_t gridIndex);

    // The grid of the 'grid' argument, default 0. Throws naming the world's grids when it does not exist.
    events::world::WorldGridInfo requireGrid(const ArgReader& reader);

    // An engine path (absolute, or relative to the project) as the tools show it: project-relative with '/', or
    // absolute when it lies outside the project.
    std::string shownPath(const std::string& enginePath);

    // Any thread. "<what> (see logs_read)", for a failure whose reason the engine only logs.
    std::string engineFailure(const std::string& what);

    // Any thread. "1 sector", "3 sectors".
    std::string countText(std::size_t count, const char* one, const char* many);

    // Any thread. "'Player', 'Enemy' and 3 more"
    std::string namesText(const std::vector<std::string>& names);

    // ------------------------------------------------------------------
    // Sectors
    // ------------------------------------------------------------------

    nlohmann::json coordJson(const world::SectorCoord& coord); // [x, z]. Any thread.
    std::string coordText(const world::SectorCoord& coord);    // "[x, z]". Any thread.

    // Any thread. "[2, 1]", or "[2, 1] on grid 1"
    std::string describeSector(uint8_t grid, const world::SectorCoord& coord);

    // Any thread. The sector under a world position. Throws ArgError when no sector address reaches that far (the
    // engine would clamp it to the outermost sector).
    world::SectorCoord sectorAt(const glm::vec2& position, const world::SectorConfig& config, const char* argument);

    // Any thread. The 'sector' [x, z] or 'position' [x, z] argument; nullopt when neither is given, ArgError when
    // both are.
    std::optional<world::SectorCoord> optSector(const ArgReader& reader, const world::SectorConfig& config);

    // Any thread. "loading" while a file read or a spawn is pending, whatever the raw state is.
    std::string sectorStateName(const services::WorldSectorSummary& sector);

    // Any thread. {sector, state, ready, dirty, entityCount, hasFile, failed, incomplete}
    nlohmann::json sectorJson(const services::WorldSectorSummary& sector);

    // Any thread. {min: [x, z], max: [x, z]} in metres.
    nlohmann::json sectorBoundsJson(const world::SectorCoord& coord, const world::SectorConfig& config);

    // Any thread. "sector" | "waiting" | "alwaysLoaded" | "notStreamed" | "unassigned"
    std::string membershipName(services::SectorMembership membership);

    // ------------------------------------------------------------------
    // Entities whose sector is not loaded
    // ------------------------------------------------------------------

    // A sector with a file that is not in memory.
    struct UnloadedSector
    {
        uint8_t gridIndex = 0;
        world::SectorCoord coord;
        bool loading = false;
        bool loadFailed = false;
    };

    // Edit mode. The sector of a live root entity when that sector's file is not in memory: after a scene_load the
    // copies from the scene file are alive, but no sector has them, so the world never sees an edit or a delete.
    // nullopt for an entity that is always loaded, that waits for its sector, or that no such sector lies under,
    // and without a world.
    std::optional<UnloadedSector> unloadedSectorOf(const services::EntityHandle& root);

    // What the file of an unloaded sector means for an edit that takes a root entity out of that sector.
    struct SectorExit
    {
        std::string refusal; // not "" = do not edit: the file would bring the old entity back
        std::string warning; // not "" = the file could not be read, so nobody can load the sector; the edit may go on
    };

    // Edit mode, for every tool that deletes, moves or reparents a live root entity. Call it BEFORE the write: only
    // then does the entity stand on the ground that its sector's file knows, and afterwards nothing can tell which
    // file still lists it. `action` is the verb of the refusal. With newPosition (local, so world for a root) a move
    // inside the sector is fine: the saves name that sector, and loading it finds the edit. Both texts are "" for a
    // child, in Play mode and without a world.
    SectorExit checkSectorExit(const services::EntityData& entity, const std::string& action,
                               const std::optional<glm::vec3>& newPosition = std::nullopt);

    struct RootCounts
    {
        uint32_t inSectors = 0;
        uint32_t alwaysLoaded = 0;                  // spatiallyLoaded false, or a kind that never streams
        std::vector<std::string> outsideNames;      // no sector has it, and none with an unloaded file lies under it
        std::vector<std::string> dynamicNames;      // isStatic false, in a sector
        std::vector<std::string> unassignedNames;   // unloadedSectorOf() has a sector for it
        std::vector<std::string> unassignedSectors; // those sectors, as describeSector
    };

    // The scene root's children by what streaming does with them.
    RootCounts countRoots();

    // Any thread. One text for the unassigned entities, whose edits get lost, and one for those outside every sector.
    // Each says what to do. Empty when there are none.
    std::vector<std::string> sectorWarnings(const RootCounts& roots);

    // ------------------------------------------------------------------
    // Streaming status
    // ------------------------------------------------------------------

    // The object of world_streaming_status without waitedMs.
    nlohmann::json statusJson(const services::WorldStreamingStatus& status);

    // The end of a refusal while sectors load or unload.
    extern const char* const waitUntilSettled;

    // Why nothing streams in Edit mode, and what turns it on.
    extern const char* const nothingStreams;

    // ------------------------------------------------------------------
    // Saving
    // ------------------------------------------------------------------

    // Why world_save alone is not enough. The scene file holds every entity that was in memory when it was saved, and
    // the sector loader keeps an entity that is alive already.
    extern const char* const finishWithSceneSave;

    // Any thread. Over all grids.
    uint32_t dirtySectorCount(const services::WorldFileStatus& status);

    // Any thread. "2 sectors, 3 entities without a sector yet, world settings", or "" when everything is saved.
    std::string unsavedText(const services::WorldFileStatus& status);

    struct WorldSaveReport
    {
        bool ok = false;
        std::string error; // agent-readable; set when !ok
        std::string path;  // as shownPath
        uint32_t sectorsWritten = 0;
        services::WorldFileStatus after;
        std::vector<std::string> warnings;
    };

    // Writes the open world, component edits included. The caller has checked World mode.
    WorldSaveReport saveOpenWorld();

    // ------------------------------------------------------------------
    // New entities
    // ------------------------------------------------------------------

    // In World mode: spatiallyLoaded false, so an entity that belongs to the whole scene never unloads with the
    // sector its origin happens to lie in. Nothing without a world. Throws when the engine refuses.
    void pinAlwaysLoaded(const services::EntityHandle& entity);
}
