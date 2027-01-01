#pragma once
#include "EntityHandle.hpp"
#include "world/WorldTypes.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include <glm/glm.hpp>

// VK-1845: what the MCP world tools read about the open world. New types only, so the exported event structs
// keep their layout.
namespace services
{
    struct WorldFileStatus
    {
        bool worldMode = false;
        std::string name;
        std::string filePath; // absolute
        std::array<std::vector<world::SectorCoord>, world::kMaxGrids> dirtySectors;
        uint32_t unsavedEntities = 0; // assigned to a sector whose file does not have them yet
        uint32_t waitingEntities = 0; // not in a sector yet: the scene file keeps them
        bool settingsEdited = false;  // grids, streaming or HLOD config
        std::string saveRefusal;      // "" = Save World is allowed now
    };

    struct WorldSectorSummary
    {
        world::SectorCoord coord;
        world::SectorState state = world::SectorState::Unloaded;
        bool ready = false; // Loaded, no file read or spawn pending
        bool dirty = false;
        bool hasFile = false;
        bool loadFailed = false;
        bool incomplete = false; // Loaded, but an entity of its file could not be read, so it is not saved
        uint32_t entityCount = 0; // the resident list, else the file header's count
    };

    // What unloading a loaded sector by hand would do in Edit mode.
    struct SectorUnloadCheck
    {
        bool unsavedEdits = false; // they are lost with the unload
        std::string refusal;       // "" = UnloadSectorCommand does it; else why it refuses
    };

    // What closing the open world would do in Edit mode.
    struct WorldCloseCheck
    {
        std::string refusal;       // not now: what is in the queues would be lost
        bool unsavedEdits = false; // the world's files do not have them
        uint32_t entitiesKept = 0; // root entities of the sectors in memory, and those that wait for one
        uint32_t entitiesOnlyInFiles = 0; // they leave the scene, and stay in the sector files
    };

    struct WorldSectorEntity
    {
        EntityHandle entity;
        uint64_t uuid = 0;
        std::string name;
        bool isStatic = true;
    };

    struct WorldSectorContents
    {
        bool exists = false;
        WorldSectorSummary summary;
        std::string filePath;
        std::vector<WorldSectorEntity> entities; // the roots that are alive
    };

    enum class SectorMembership : uint8_t
    {
        Sector,
        Waiting,      // joins its sector in the next frame, or once that has loaded
        AlwaysLoaded, // spatiallyLoaded false
        NotStreamed,  // terrain, ocean, IBL, camera, UI canvas, directional light, or the primary camera is below it
        Unassigned
    };

    struct EntitySectorInfo
    {
        SectorMembership membership = SectorMembership::Unassigned;
        EntityHandle root; // the entity itself, or its topmost parent below the scene root
        uint64_t uuid = 0; // of the queried entity
        uint8_t gridIndex = 0;
        world::SectorCoord coord; // valid for Sector only
        bool mayBeInFile = false; // Waiting: it came with the scene, so the file of its sector may have an older copy
    };

    struct WorldStreamingStatus
    {
        bool worldMode = false;
        bool settled = false;
        bool streamingActive = false; // Play, or a grid with editModeStreaming
        bool paused = false;
        bool testCentre = false;
        glm::vec3 centre{0.0f}; // source 0 of the last pass, or the test centre just set
        uint32_t scriptSources = 0;
        uint32_t pendingFileLoads = 0; // activations and prefetches
        uint32_t pendingEntitySpawns = 0;
        uint32_t pendingEntityUnloads = 0;
        uint32_t pendingHlodLoads = 0;
        uint32_t pendingAssignments = 0;
        uint32_t totalSectors = 0;
        uint32_t loadedSectors = 0;
        uint32_t loadingSectors = 0;
        uint32_t prefetchingSectors = 0;
        uint32_t prefetchedSectors = 0;
        uint32_t dirtySectors = 0;
        uint32_t burstFramesRemaining = 0;
        uint32_t heldActions = 0; // the last pass wanted these; a budget or the editor's selection held them
        std::vector<std::pair<uint8_t, world::SectorCoord>> failedSectors;
    };
}
