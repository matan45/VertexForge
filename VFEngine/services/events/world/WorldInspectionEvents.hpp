#pragma once

#include "../EventTypes.hpp"
#include "../../data/WorldInspectionData.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include <glm/glm.hpp>

// VK-1845: the state of the open world for tools (MCP world_*). Main thread only; an unknown grid gives an empty
// result here, not the primary grid's.
namespace events::world
{
    // compareContent first compares every resident sector with its last saved content and updates the dirty
    // flags, so component edits count too. It builds one JSON per resident sector: never per frame.
    struct GetWorldFileStatusQuery : IQuery<services::WorldFileStatus>
    {
        bool compareContent = false;

        std::string_view getName() const override { return "GetWorldFileStatus"; }
    };

    struct GetWorldSectorsQuery : IQuery<std::vector<services::WorldSectorSummary>>
    {
        uint8_t gridIndex = ::world::kPrimaryGridIndex;

        std::string_view getName() const override { return "GetWorldSectors"; }
    };

    struct GetSectorContentsQuery : IQuery<services::WorldSectorContents>
    {
        uint8_t gridIndex = ::world::kPrimaryGridIndex;
        ::world::SectorCoord coord;

        std::string_view getName() const override { return "GetSectorContents"; }
    };

    struct GetEntitySectorQuery : IQuery<services::EntitySectorInfo>
    {
        services::EntityHandle entity;

        std::string_view getName() const override { return "GetEntitySector"; }
    };

    // Ask before UnloadSectorCommand: it gives up what was not saved. It compares the sector's entities with their
    // last saved content: never per frame. Empty for a sector that is not loaded, and in Play.
    struct GetSectorUnloadCheckQuery : IQuery<services::SectorUnloadCheck>
    {
        uint8_t gridIndex = ::world::kPrimaryGridIndex;
        ::world::SectorCoord coord;

        std::string_view getName() const override { return "GetSectorUnloadCheck"; }
    };

    // Ask before LoadWorldCommand: how many root entities of the scene would join the sectors of the world in this
    // file, and with the next save its files. They may be left from a world that was closed. 0 for the world closed
    // last in this scene, whose entities they are, and in Play.
    struct GetWorldJoinCountQuery : IQuery<uint32_t>
    {
        std::string filePath;

        std::string_view getName() const override { return "GetWorldJoinCount"; }
    };

    // Ask before ClearWorldCommand. It compares every resident sector with its last saved content: never per frame.
    // Empty while no world is open, and in Play.
    struct GetWorldCloseCheckQuery : IQuery<services::WorldCloseCheck>
    {
        std::string_view getName() const override { return "GetWorldCloseCheck"; }
    };

    // Ask before CreateWorldCommand: the file of the world that was closed last in this scene, while entities that stream
    // are left in it. They would go into the new world too, and then both worlds have them. Empty when there is none.
    struct GetClosedWorldQuery : IQuery<std::string>
    {
        std::string_view getName() const override { return "GetClosedWorld"; }
    };

    struct GetWorldStreamingStatusQuery : IQuery<services::WorldStreamingStatus>
    {
        std::string_view getName() const override { return "GetWorldStreamingStatus"; }
    };

    // Streams around this point instead of the camera; nullopt = the camera again. Session only: Play, Stop, a
    // scene clear and opening or closing a world reset it. False: no world is open, or the point is not
    // addressable.
    struct SetStreamingTestCentreCommand : ICommand<bool>
    {
        std::optional<glm::vec3> position;

        std::string_view getName() const override { return "SetStreamingTestCentre"; }
    };

    // Published by clearWorld. WorldLoadedNotification is its counterpart.
    struct WorldClosedNotification : INotification
    {
        std::string worldPath;

        std::string_view getName() const override { return "WorldClosed"; }
    };
}
