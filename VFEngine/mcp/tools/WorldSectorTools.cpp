#include "CoreTools.hpp"
#include "EnvironmentToolSupport.hpp"
#include "TerrainToolSupport.hpp"
#include "ToolHelpers.hpp"
#include "WorldToolSupport.hpp"
#include "../undo/McpUndo.hpp"
#include "../undo/McpUndoCommands.hpp"

#include "events/EventDispatcher.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// VK-1845: the sectors of the open world, the streamer, and how one entity streams.
namespace mcp::tools
{
    void registerWorldSectorTools(ToolRegistry& registry, const ToolContext& context); // called by WorldTools.cpp

    namespace
    {
        using namespace worldtool;
        using std::chrono::milliseconds;

        constexpr int64_t maxListed = 500;
        constexpr int64_t defaultListed = 100;
        constexpr int64_t maxWaitMs = 60000;
        constexpr milliseconds statusPollInterval{50};

        const std::vector<std::string> stateFilters{"loaded", "loading", "prefetched", "unloaded", "dirty", "failed"};

        nlohmann::json sectorSchema(std::string description)
        {
            return {
                {"type", "array"},
                {"items", {{"type", "integer"}, {"minimum", world::kMinSectorCoord}, {"maximum", world::kMaxSectorCoord}}},
                {"minItems", 2},
                {"maxItems", 2},
                {"description", std::move(description)}
            };
        }

        nlohmann::json gridSchema()
        {
            return schema::integerRange("The grid. Default 0.", 0, world::kMaxGrids - 1);
        }

        services::WorldSectorContents sectorContents(uint8_t grid, const world::SectorCoord& coord)
        {
            events::world::GetSectorContentsQuery query;
            query.gridIndex = grid;
            query.coord = coord;
            return events::EventDispatcher::instance().query(query);
        }

        services::EntitySectorInfo entitySector(const services::EntityHandle& entity)
        {
            events::world::GetEntitySectorQuery query;
            query.entity = entity;
            return events::EventDispatcher::instance().query(query);
        }

        std::string describeEntity(const services::EntityData& entity)
        {
            return "'" + entity.name + "' (entity " + std::to_string(toId(entity.handle)) + ")";
        }

        bool matchesFilter(const services::WorldSectorSummary& sector, const std::string& filter)
        {
            using State = world::SectorState;
            if (filter == "dirty")
            {
                return sector.dirty;
            }
            if (filter == "failed")
            {
                return sector.loadFailed;
            }
            if (filter == "prefetched")
            {
                return sector.state == State::Prefetched || sector.state == State::Prefetching;
            }
            if (filter == "unloaded")
            {
                return sector.state == State::Unloaded || sector.state == State::Unloading;
            }
            return filter.empty() || sectorStateName(sector) == filter; // loaded, loading
        }

        nlohmann::json listSectors(const events::world::WorldGridInfo& grid, const std::string& filter,
                                   std::size_t offset, std::size_t limit)
        {
            std::vector<services::WorldSectorSummary> sectors = gridSectors(grid.gridIndex);
            const std::size_t total = sectors.size();
            std::erase_if(sectors, [&filter](const services::WorldSectorSummary& sector)
            {
                return !matchesFilter(sector, filter);
            });

            nlohmann::json shown = nlohmann::json::array();
            for (std::size_t i = offset; i < sectors.size() && shown.size() < limit; ++i)
            {
                shown.push_back(sectorJson(sectors[i]));
            }
            return {
                {"grid", grid.gridIndex},
                {"total", total},
                {"matched", sectors.size()},
                {"sectors", std::move(shown)}
            };
        }

        nlohmann::json oneSector(const events::world::WorldGridInfo& grid, const world::SectorCoord& coord,
                                 std::size_t offset, std::size_t limit)
        {
            const services::WorldSectorContents contents = sectorContents(grid.gridIndex, coord);
            nlohmann::json notes = nlohmann::json::array();
            if (!contents.exists)
            {
                notes.push_back("Empty ground: no entity was assigned here, so the sector does not exist.");
                return {
                    {"grid", grid.gridIndex},
                    {"sector", coordJson(coord)},
                    {"exists", false},
                    {"bounds", sectorBoundsJson(coord, grid.sectorConfig)},
                    {"notes", std::move(notes)}
                };
            }

            nlohmann::json out = sectorJson(contents.summary);
            const bool inMemory = contents.summary.state == world::SectorState::Loaded;
            nlohmann::json entities = nlohmann::json::array();
            for (std::size_t i = offset; i < contents.entities.size() && entities.size() < limit; ++i)
            {
                const services::WorldSectorEntity& entity = contents.entities[i];
                entities.push_back({
                    {"entity", entityId(entity.entity)},
                    {"uuid", std::to_string(entity.uuid)}, // a JSON number loses digits above 2^53
                    {"name", entity.name},
                    {"isStatic", entity.isStatic}
                });
            }
            if (!inMemory)
            {
                notes.push_back("The entities of a sector that is not loaded are only counted. world_sector_load loads "
                                "them.");
            }
            if (entities.size() < contents.entities.size())
            {
                notes.push_back("Showing " + std::to_string(entities.size()) + " of " +
                                countText(contents.entities.size(), "entity", "entities") + "; use offset and limit.");
            }
            if (contents.summary.loadFailed)
            {
                notes.push_back("Its file could not be read (see logs_read). world_sector_load tries again.");
            }
            if (contents.summary.incomplete)
            {
                notes.push_back("An entity in its file could not be read and is missing here; logs_read names it and the "
                                "reason. The sector cannot be saved, because that would drop the entity from the file. "
                                "Repair the file, then run world_sector_unload {discardChanges:true} and "
                                "world_sector_load.");
            }
            out["grid"] = grid.gridIndex;
            out["exists"] = true;
            out["file"] = contents.filePath.empty() ? nlohmann::json(nullptr) : nlohmann::json(shownPath(contents.filePath));
            out["bounds"] = sectorBoundsJson(coord, grid.sectorConfig);
            out["entities"] = std::move(entities);
            out["notes"] = std::move(notes);
            return out;
        }

        std::string membershipNote(services::SectorMembership membership)
        {
            switch (membership)
            {
            case services::SectorMembership::Sector:
                return {};
            case services::SectorMembership::Waiting:
                return "It joins its sector in the next frame, or once that sector has loaded.";
            case services::SectorMembership::AlwaysLoaded:
                return "spatiallyLoaded is false: it never unloads, and only the scene file saves it.";
            case services::SectorMembership::NotStreamed:
                return "Terrain, ocean, IBL, cameras and UI canvases never belong to a sector.";
            case services::SectorMembership::Unassigned:
                return "No sector in memory lists it. When the file of a sector does, it joins that sector once the sector "
                       "loads; otherwise it never unloads, and only the scene file saves it.";
            }
            return {};
        }

        // Edit mode: why edits to this root entity are not safe yet, or "".
        std::string unloadedSectorNote(const services::EntityHandle& root)
        {
            const std::optional<UnloadedSector> sector = unloadedSectorOf(root);
            if (!sector.has_value() || sector->loading)
            {
                return {};
            }
            return "Sector " + describeSector(sector->gridIndex, sector->coord) + " is not loaded, so edits to this "
                "entity reach only the scene file, and an older copy in the sector's file comes back when it streams. "
                "Load the sector with world_sector_load before you edit.";
        }

        nlohmann::json sectorOfEntity(const services::EntityData& entity, std::size_t offset, std::size_t limit)
        {
            const services::EntitySectorInfo info = entitySector(entity.handle);
            const services::EntityHandle root = info.root.isValid() ? info.root : entity.handle;
            const undo::StreamingTraits own = undo::readStreamingTraits(entity.handle);
            const undo::StreamingTraits rootTraits = undo::readStreamingTraits(root);

            nlohmann::json out;
            if (info.membership == services::SectorMembership::Sector)
            {
                for (const events::world::WorldGridInfo& grid : worldGrids())
                {
                    if (grid.gridIndex == info.gridIndex)
                    {
                        out = oneSector(grid, info.coord, offset, limit);
                    }
                }
            }
            if (!out.is_object())
            {
                out = {{"grid", nullptr}, {"sector", nullptr}, {"notes", nlohmann::json::array()}};
            }
            if (const std::string note = isPlaying() ? std::string() : unloadedSectorNote(root); !note.empty())
            {
                out["notes"].push_back(note);
            }
            else if (const std::string other = membershipNote(info.membership); !other.empty())
            {
                out["notes"].push_back(other);
            }
            if (root != entity.handle)
            {
                out["notes"].push_back("It streams with its root, entity " + std::to_string(toId(root)) +
                                       ", whose spatiallyLoaded and streamingGrid are shown. Only the root's isStatic "
                                       "counts for streaming.");
            }
            out["entity"] = {
                {"entity", entityId(entity.handle)},
                {"uuid", std::to_string(info.uuid)},
                {"root", entityId(root)},
                {"membership", membershipName(info.membership)},
                {"isStatic", own.isStatic},
                {"spatiallyLoaded", rootTraits.spatiallyLoaded},
                {"streamingGrid", rootTraits.streamingGrid}
            };
            return out;
        }

        void registerSectorGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_sector_get";
            tool.title = "Get world sectors";
            tool.description =
                "The sectors of the open world. Without 'sector', 'position' and 'entity' it lists one grid's sectors "
                "sorted by z, then x: {grid, total, matched, sectors:[{sector:[x, z], state, ready, dirty, entityCount, "
                "hasFile, failed, incomplete}]}; 'state' filters the list. incomplete:true means loaded without an entity "
                "that its file holds but that could not be read, so the sector cannot be saved. With one of the three it "
                "returns that sector with its bounds in metres, its file (null when it was never saved) and its root "
                "entities ({entity, uuid, name, isStatic}); 'entity' adds how that entity streams (membership: sector, "
                "waiting, alwaysLoaded, notStreamed, unassigned), and grid and sector are null when it is in no sector. "
                "ready:true means loaded with nothing pending. Empty ground gives exists:false. The entities of an "
                "unloaded sector are only counted. Works in any mode.";
            tool.inputSchema = closedObject({
                {"grid", gridSchema()},
                {"sector", sectorSchema("[x, z] sector.")},
                {"position", schema::groundPoint("World [x, z] in metres: the sector under it.")},
                {"entity", schema::entity("The sector that holds this entity.")},
                {"state", schema::enumString("List filter.", stateFilters)},
                {"offset", schema::integerRange("Sectors or entities to skip. Default 0.", 0, INT32_MAX)},
                {"limit", schema::integerRange("Sectors or entities to return. Default 100.", 1, maxListed)}
            });
            tool.readOnly = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"grid", "sector", "position", "entity", "state", "offset", "limit"},
                                       "world_sector_get");
                const ArgReader reader(args);
                const std::string filter = reader.optEnum("state", stateFilters, "");
                const auto offset = static_cast<std::size_t>(reader.optIntInRange("offset", 0, INT32_MAX, 0));
                const auto limit = static_cast<std::size_t>(reader.optIntInRange("limit", 1, maxListed, defaultListed));
                const bool byPlace = reader.has("sector") || reader.has("position");
                if (reader.has("entity") && (byPlace || reader.has("grid")))
                {
                    throw ArgError("give 'entity' alone: its sector and grid follow from it");
                }
                if (!filter.empty() && (byPlace || reader.has("entity")))
                {
                    throw ArgError("'state' filters the list; leave it out when you ask for one sector");
                }
                requireWorld();

                if (reader.has("entity"))
                {
                    const services::EntityData entity = requireEntity(reader, "entity");
                    rejectRoot(entity, "give the sector of");
                    nlohmann::json out = sectorOfEntity(entity, offset, limit);
                    const nlohmann::json sector = out.at("sector");
                    return reply(std::move(out), describeEntity(entity) + (sector.is_null()
                                                     ? std::string(" is in no sector.")
                                                     : " is in sector " + sector.dump() + "."));
                }

                const events::world::WorldGridInfo grid = requireGrid(reader);
                if (const std::optional<world::SectorCoord> coord = optSector(reader, grid.sectorConfig))
                {
                    nlohmann::json out = oneSector(grid, *coord, offset, limit);
                    const std::string state = out.at("exists").get<bool>() ? out.at("state").get<std::string>()
                                                                           : std::string("empty ground");
                    return reply(std::move(out), "Sector " + describeSector(grid.gridIndex, *coord) + ": " + state + ".");
                }

                nlohmann::json out = listSectors(grid, filter, offset, limit);
                const std::string summary = std::to_string(out.at("sectors").size()) + " of " +
                    countText(out.at("matched").get<std::size_t>(), "matching sector", "matching sectors") + ".";
                return reply(std::move(out), summary);
            };
            registry.add(std::move(tool));
        }

        // The sector a load or unload is about.
        world::SectorCoord requireSector(const ArgReader& reader, const events::world::WorldGridInfo& grid)
        {
            const std::optional<world::SectorCoord> coord = optSector(reader, grid.sectorConfig);
            if (!coord.has_value())
            {
                throw ArgError("give 'sector' ([x, z]) or 'position' (world [x, z] in metres)");
            }
            return *coord;
        }

        bool isStreamerRunning()
        {
            const services::WorldStreamingStatus status = worldStreamingStatus();
            return status.streamingActive && !status.paused;
        }

        void registerSectorLoad(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_sector_load";
            tool.title = "Load world sector";
            tool.description =
                "Start loading a sector's entities into the scene. Returns at once; wait with world_streaming_status "
                "{waitMs}. In Play, or with editModeStreaming, the streamer unloads it again when it lies outside the "
                "unload radius. Give 'sector' or 'position'. Returns {grid, sector, started, state, notes}; "
                "started:false when it is loaded or loading already. Refused while a scene load is pending.";
            tool.inputSchema = closedObject({
                {"grid", gridSchema()},
                {"sector", sectorSchema("[x, z] sector.")},
                {"position", schema::groundPoint("World [x, z] in metres: the sector under it.")}
            });
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"grid", "sector", "position"}, "world_sector_load");
                const ArgReader reader(args);
                requireWorld();
                if (const std::optional<std::string> blocked = env::sceneLoadBlocker("load a sector"))
                {
                    return ToolResult::error(*blocked);
                }
                const events::world::WorldGridInfo grid = requireGrid(reader);
                const world::SectorCoord coord = requireSector(reader, grid);
                const std::string name = describeSector(grid.gridIndex, coord);

                const services::WorldSectorContents before = sectorContents(grid.gridIndex, coord);
                std::string state = sectorStateName(before.summary);
                const bool started = !before.exists ||
                    (before.summary.state != world::SectorState::Loaded &&
                     before.summary.state != world::SectorState::Loading);
                if (started)
                {
                    if (!before.exists || !before.summary.hasFile)
                    {
                        return ToolResult::error("Sector " + name + " has no file, so there is nothing to load. "
                                                 "world_sector_get lists the sectors that exist.");
                    }
                    events::world::LoadSectorCommand command;
                    command.gridIndex = grid.gridIndex;
                    command.coord = coord;
                    if (!events::EventDispatcher::instance().execute(command))
                    {
                        return ToolResult::error(engineFailure("Sector " + name + " did not start loading"));
                    }
                    state = sectorStateName(sectorContents(grid.gridIndex, coord).summary);
                }

                nlohmann::json notes = nlohmann::json::array();
                if (isStreamerRunning())
                {
                    notes.push_back("The streamer runs: it unloads this sector again when it lies outside the unload "
                                    "radius.");
                }
                nlohmann::json out{
                    {"grid", grid.gridIndex},
                    {"sector", coordJson(coord)},
                    {"started", started},
                    {"state", state},
                    {"notes", std::move(notes)}
                };
                return reply(std::move(out), "Sector " + name + (started ? " starts loading." : " is " + state + " already."));
            };
            registry.add(std::move(tool));
        }

        void registerSectorUnload(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_sector_unload";
            tool.title = "Unload world sector";
            tool.description =
                "Remove a sector's entities from memory; its file is untouched. Dynamic (isStatic false) and always-loaded "
                "entities stay. Refused in Edit mode when the sector has unsaved edits, unless discardChanges is true, and "
                "always when a saved entity moved into or out of it since the last save (run scene_save first). "
                "Give 'sector' or 'position'. The entities leave the scene over the next frames. Returns {grid, sector, "
                "unloaded, state, entitiesKept, notes}; unloaded:false when it is not loaded. Not undoable. Refused while "
                "a scene load is pending.";
            tool.inputSchema = closedObject({
                {"grid", gridSchema()},
                {"sector", sectorSchema("[x, z] sector.")},
                {"position", schema::groundPoint("World [x, z] in metres: the sector under it.")},
                {"discardChanges", schema::boolean("Unload even when unsaved edits are lost. Default false.")}
            });
            tool.destructive = true;
            tool.timeout = milliseconds(30000); // compares the sector with its file
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"grid", "sector", "position", "discardChanges"}, "world_sector_unload");
                const ArgReader reader(args);
                const bool discardChanges = reader.optBool("discardChanges", false);
                requireWorld();
                if (const std::optional<std::string> blocked = env::sceneLoadBlocker("unload a sector"))
                {
                    return ToolResult::error(*blocked);
                }
                const events::world::WorldGridInfo grid = requireGrid(reader);
                const world::SectorCoord coord = requireSector(reader, grid);
                const std::string name = describeSector(grid.gridIndex, coord);

                const services::WorldSectorContents before = sectorContents(grid.gridIndex, coord);
                const std::string state = before.exists ? sectorStateName(before.summary) : "unloaded";
                if (state == "loading")
                {
                    return ToolResult::error("Sector " + name + " is still loading; wait until it has loaded "
                                             "(world_streaming_status {waitMs}), then unload it.");
                }
                nlohmann::json notes = nlohmann::json::array();
                const bool wasLoaded = before.exists && before.summary.state == world::SectorState::Loaded;
                const bool unload = wasLoaded || state == "prefetched" || state == "prefetching";
                if (wasLoaded && !isPlaying())
                {
                    events::world::GetSectorUnloadCheckQuery query;
                    query.gridIndex = grid.gridIndex;
                    query.coord = coord;
                    const services::SectorUnloadCheck check = events::EventDispatcher::instance().query(query);
                    // The engine refuses whatever the caller gives up: no file would have the entity, or an old copy
                    // of it would come back.
                    if (!check.refusal.empty())
                    {
                        return ToolResult::error("Sector " + name + " cannot be unloaded, not even with discardChanges: " +
                                                 check.refusal + " (scene_save does that).");
                    }
                    const bool unsaved = !before.summary.hasFile || check.unsavedEdits;
                    if (unsaved && !discardChanges && before.summary.incomplete)
                    {
                        return ToolResult::error("Sector " + name + " has unsaved edits, and it cannot be saved: an entity "
                                                 "in its file could not be read (see logs_read), and a save would drop it. "
                                                 "Repair the file, then pass discardChanges:true and load the sector "
                                                 "again; that gives up the edits.");
                    }
                    if (unsaved && !discardChanges)
                    {
                        return ToolResult::error("Sector " + name + " has unsaved edits, which would be lost. Run "
                                                 "scene_save first (it writes the sector files and the scene file, which "
                                                 "has copies of these entities), or pass discardChanges:true.");
                    }
                    if (unsaved)
                    {
                        notes.push_back(before.summary.hasFile
                                            ? "The unsaved edits of the sector are lost."
                                            : "The sector was never saved, so its entities are lost.");
                    }
                }

                std::size_t kept = 0;
                std::string after = state;
                if (unload)
                {
                    events::world::UnloadSectorCommand command;
                    command.gridIndex = grid.gridIndex;
                    command.coord = coord;
                    if (!events::EventDispatcher::instance().execute(command))
                    {
                        return ToolResult::error(engineFailure("Sector " + name + " was not unloaded"));
                    }
                    // The sector lists only what stays alive now; the others are destroyed over the next frames.
                    const services::WorldSectorContents left = sectorContents(grid.gridIndex, coord);
                    kept = wasLoaded ? left.entities.size() : 0;
                    after = left.exists ? sectorStateName(left.summary) : "unloaded";
                    if (isStreamerRunning())
                    {
                        notes.push_back("The streamer runs: it loads this sector again when it lies inside the load "
                                        "radius. world_streaming_control {paused:true} holds it.");
                    }
                }
                nlohmann::json out{
                    {"grid", grid.gridIndex},
                    {"sector", coordJson(coord)},
                    {"unloaded", unload},
                    {"state", after},
                    {"entitiesKept", kept},
                    {"notes", std::move(notes)}
                };
                return reply(std::move(out), "Sector " + name + (unload ? " is unloaded." : " is not loaded."));
            };
            registry.add(std::move(tool));
        }

        // The 'centre' argument: [x, z], [x, y, z] or null (the camera again). Checked against every grid, because
        // all of them stream around it.
        std::optional<glm::vec3> readCentre(const nlohmann::json& value)
        {
            if (value.is_null())
            {
                return std::nullopt;
            }
            const glm::vec2 ground = ArgReader::toGroundPoint(value, "centre");
            for (const events::world::WorldGridInfo& grid : worldGrids())
            {
                sectorAt(ground, grid.sectorConfig, "centre");
            }
            const bool withHeight = value.is_array() ? value.size() == 3 : value.contains("y");
            const float height = !withHeight ? 0.0f
                : env::requireFloat(value.is_array() ? value.at(1) : value.at("y"), -ArgReader::maxGroundCoordinate,
                                    ArgReader::maxGroundCoordinate, "centre height");
            return glm::vec3(ground.x, height, ground.y);
        }

        void registerStreamingControl(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_streaming_control";
            tool.title = "Control world streaming";
            tool.description =
                "Test controls for this session, never saved. 'centre' streams around a point instead of the camera, "
                "null goes back to the camera; it moves only streaming, not the view, and does not fight a camera "
                "script. 'paused' freezes the streamer's decisions on every grid, 'step' lets one pass through while it "
                "is paused. Sources that scripts registered stay active. play_start, play_stop, a scene change and "
                "closing the world reset the centre; play_start also resumes a paused streamer, so pause after it. "
                "centre and step need something that streams: Play mode, or editModeStreaming (world_set_streaming). "
                "Returns the object of world_streaming_status.";
            tool.inputSchema = closedObject({
                {"centre", {
                    {"description", "[x, z] or [x, y, z] in metres: stream around this point instead of the camera. "
                                    "null = the camera again."},
                    {"anyOf", nlohmann::json::array({
                        {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 2}, {"maxItems", 3}},
                        {{"type", "null"}}
                    })}
                }},
                {"paused", schema::boolean("Freeze streaming decisions on every grid.")},
                {"step", schema::boolean("While paused: run one decision pass in the next frame.")}
            });
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"centre", "paused", "step"}, "world_streaming_control");
                const ArgReader reader(args);
                const bool hasCentre = args.is_object() && args.contains("centre"); // null means the camera
                if (!hasCentre && !reader.has("paused") && !reader.has("step"))
                {
                    throw ArgError("give 'centre', 'paused' or 'step'");
                }
                const bool step = reader.optBool("step", false);
                requireWorld();
                if (const std::optional<std::string> blocked = env::sceneLoadBlocker("control streaming"))
                {
                    return ToolResult::error(*blocked);
                }

                // Everything is checked before the first write.
                const services::WorldStreamingStatus status = worldStreamingStatus();
                const bool paused = reader.optBool("paused", status.paused);
                const std::optional<glm::vec3> centre = hasCentre ? readCentre(args.at("centre")) : std::nullopt;
                if ((centre.has_value() || step) && !status.streamingActive)
                {
                    return ToolResult::error(nothingStreams);
                }
                if (step && !paused)
                {
                    return ToolResult::error("step works only while the streamer is paused: pass paused:true with it.");
                }

                auto& dispatcher = events::EventDispatcher::instance();
                if (reader.has("paused"))
                {
                    events::world::SetStreamingPausedCommand command;
                    command.paused = paused;
                    dispatcher.execute(command);
                }
                if (hasCentre)
                {
                    events::world::SetStreamingTestCentreCommand command;
                    command.position = centre;
                    if (!dispatcher.execute(command))
                    {
                        return ToolResult::error("The engine refused 'centre': no sector address reaches that point.");
                    }
                }
                if (step)
                {
                    dispatcher.execute(events::world::StepStreamingFrameCommand{});
                }

                nlohmann::json out = statusJson(worldStreamingStatus());
                return reply(std::move(out), "Streaming control applied. world_streaming_status {waitMs} waits for the "
                                             "result.");
            };
            registry.add(std::move(tool));
        }

        void registerStreamingStatus(ToolRegistry& registry, const ToolContext& context)
        {
            ToolDef tool;
            tool.name = "world_streaming_status";
            tool.title = "World streaming status";
            tool.description =
                "What streaming is doing. settled:true means the last passes found nothing to load or unload around the "
                "current centre. waitMs waits until then (or until the time is over, settled:false), which saves "
                "polling. settled does not mean every sector in range is loaded: see heldActions (budget or the "
                "editor's selection), failedSectors (the first 20; failedSectorCount has the number) and dirtySectors "
                "(sectors with unsaved edits are never unloaded: scene_save before play_start, because world_save alone "
                "leaves older copies in the scene file). centre and centreSource are null while nothing streams; "
                "centreSource is test (world_streaming_control), camera (Play) or viewport (Edit). Works in any mode.";
            tool.inputSchema = closedObject({
                {"waitMs", schema::integerRange("Longest wait in milliseconds. Default 0: report at once.", 0, maxWaitMs)}
            });
            tool.readOnly = true;
            // Worker: the frames that stream run between two polls.
            tool.affinity = ThreadAffinity::Worker;
            tool.timeout = milliseconds(65000);
            tool.handler = [context](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"waitMs"}, "world_streaming_status");
                const milliseconds wait{ArgReader(args).optIntInRange("waitMs", 0, maxWaitMs, 0)};
                const auto started = std::chrono::steady_clock::now();
                while (true)
                {
                    nlohmann::json poll = context.runOnMain([]() -> nlohmann::json
                    {
                        const services::WorldStreamingStatus status =
                            isWorldModeActive() ? worldStreamingStatus() : services::WorldStreamingStatus{};
                        return {
                            {"status", statusJson(status)},
                            {"done", status.settled || !status.worldMode}
                        };
                    });
                    const auto waited =
                        std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - started);
                    if (poll.at("done").get<bool>() || waited >= wait)
                    {
                        nlohmann::json out = std::move(poll.at("status"));
                        out["waitedMs"] = waited.count();
                        const std::string sectors = out.at("sectors").at("loaded").dump() + " of " +
                            out.at("sectors").at("total").dump() + " sectors loaded";
                        const std::string summary = !out.at("worldMode").get<bool>() ? std::string("No world is open.")
                            : (out.at("settled").get<bool>() ? "Settled, " : "Not settled, ") + sectors + ".";
                        return reply(std::move(out), summary);
                    }
                    std::this_thread::sleep_for(std::min(statusPollInterval, wait - waited));
                }
            };
            registry.add(std::move(tool));
        }

        // The entity below the scene root that `entity` belongs to: itself, or its topmost parent.
        services::EntityData streamingRoot(const services::EntityData& entity)
        {
            const services::EntityHandle scene = sceneRoot();
            services::EntityData root = entity;
            while (root.parent.has_value() && root.parent->isValid() && *root.parent != scene)
            {
                std::optional<services::EntityData> parent = findEntity(*root.parent);
                if (!parent.has_value())
                {
                    break;
                }
                root = std::move(*parent);
            }
            return root;
        }

        // Why the traits that place an entity cannot be set on it, or "".
        std::string placementProblem(const services::EntityData& entity)
        {
            const services::EntityData root = streamingRoot(entity);
            if (root.handle != entity.handle)
            {
                return describeEntity(entity) + " streams with its root " + describeEntity(root) +
                    "; set spatiallyLoaded or streamingGrid there.";
            }
            const char* kind = entity.hasComponent(services::ComponentTypeId::Camera) ? "a camera"
                : entity.hasComponent(services::ComponentTypeId::IBL) ? "the IBL"
                : entity.hasComponent(services::ComponentTypeId::UICanvas) ? "a UI canvas" : nullptr;
            if (kind != nullptr)
            {
                return describeEntity(entity) + " is " + kind + ", which is never streamed: spatiallyLoaded and "
                       "streamingGrid would do nothing.";
            }
            return {};
        }

        void registerEntitySetStreaming(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "entity_set_streaming";
            tool.title = "Set entity streaming";
            tool.description =
                "How an entity takes part in World mode's sector streaming; give at least one trait. isStatic: true (the "
                "default of new entities) unloads with its sector, false stays alive once it is loaded. spatiallyLoaded: "
                "false is always loaded and saved only in the scene file. streamingGrid: the grid it streams on "
                "(world_get lists them). A child streams with its root, so set all three on the root entity: a child "
                "refuses the last two, and its isStatic does not change how it streams. Cameras, the IBL and UI canvases "
                "never stream, and terrain and ocean are refused. Works without a world too, except a grid above 0. One "
                "undo step, none when nothing changes. Refused in Play mode, while a scene load is pending, and when "
                "spatiallyLoaded or streamingGrid takes the entity out of a sector whose file is not loaded (load it first "
                "with world_sector_load). Returns {entity, changed, isStatic, spatiallyLoaded, streamingGrid, "
                "membership (null without a world), sector "
                "(null when it is in none), next, notes}; next is scene_save after a change, because the world and the "
                "scene file both hold the entity, else null.";
            tool.inputSchema = closedObject({
                {"entity", schema::entity()},
                {"isStatic", schema::boolean("true (default of new entities): unloads with its sector. false: stays alive "
                                             "once loaded.")},
                {"spatiallyLoaded", schema::boolean("false: always loaded, saved only in the scene file.")},
                {"streamingGrid", schema::integerRange("The grid it streams on.", 0, world::kMaxGrids - 1)}
            }, {"entity"});
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"entity", "isStatic", "spatiallyLoaded", "streamingGrid"},
                                       "entity_set_streaming");
                const ArgReader reader(args);
                const bool placement = reader.has("spatiallyLoaded") || reader.has("streamingGrid");
                if (!placement && !reader.has("isStatic"))
                {
                    throw ArgError("give 'isStatic', 'spatiallyLoaded' or 'streamingGrid'");
                }
                const services::EntityData entity = requireEntity(reader, "entity");
                const undo::StreamingTraits before = undo::readStreamingTraits(entity.handle);
                undo::StreamingTraits after;
                after.isStatic = reader.optBool("isStatic", before.isStatic);
                after.spatiallyLoaded = reader.optBool("spatiallyLoaded", before.spatiallyLoaded);
                after.streamingGrid = static_cast<uint8_t>(
                    reader.optIntInRange("streamingGrid", 0, world::kMaxGrids - 1, before.streamingGrid));

                if (const std::optional<std::string> blocked = env::editBlocker("change how an entity streams"))
                {
                    return ToolResult::error(*blocked);
                }
                rejectRoot(entity, "change the streaming of");
                rejectTerrain(entity, "change the streaming of", "The terrain loads its own tiles around the sectors.");
                rejectOcean(entity, "change the streaming of", "The ocean never streams.");
                if (placement)
                {
                    if (const std::string problem = placementProblem(entity); !problem.empty())
                    {
                        return ToolResult::error(problem);
                    }
                }
                const bool worldMode = isWorldModeActive();
                if (reader.has("streamingGrid") && after.streamingGrid != world::kPrimaryGridIndex)
                {
                    if (!worldMode)
                    {
                        return ToolResult::error("Without an open world there is only grid 0. world_create makes a world, "
                                                 "world_set_grid adds a grid.");
                    }
                    std::vector<events::world::WorldGridInfo> grids = worldGrids();
                    if (after.streamingGrid >= grids.size())
                    {
                        return ToolResult::error("The world has no grid " + std::to_string(after.streamingGrid) + ", only " +
                                                 countText(grids.size(), "grid", "grids") + " (world_get lists them). "
                                                 "world_set_grid adds one.");
                    }
                }

                const services::EntityData root = streamingRoot(entity);
                std::string unloadedNote = unloadedSectorNote(root.handle); // always loaded, it has no sector
                const bool changed = after != before;
                if (after.spatiallyLoaded != before.spatiallyLoaded || after.streamingGrid != before.streamingGrid)
                {
                    SectorExit leaving = checkSectorExit(entity, "change the streaming of");
                    if (!leaving.refusal.empty())
                    {
                        return ToolResult::error(leaving.refusal);
                    }
                    if (!leaving.warning.empty())
                    {
                        unloadedNote = std::move(leaving.warning);
                    }
                }
                if (changed)
                {
                    try
                    {
                        undo::applyStreamingTraits(entity.handle, after);
                    }
                    catch (const std::exception&)
                    {
                        undo::applyStreamingTraits(entity.handle, before);
                        throw;
                    }
                    undo::UndoRecorder recorder("MCP: Set streaming (" + entity.name + ")");
                    recorder.add(std::make_unique<undo::StreamingTraitsUndo>(toId(entity.handle), entity.name, before,
                                                                             after));
                    recorder.push();
                }

                nlohmann::json membership = nullptr;
                nlohmann::json sector = nullptr;
                nlohmann::json notes = nlohmann::json::array();
                if (worldMode)
                {
                    const services::EntitySectorInfo info = entitySector(entity.handle);
                    membership = membershipName(info.membership);
                    if (info.membership == services::SectorMembership::Sector)
                    {
                        sector = coordJson(info.coord);
                    }
                }
                if (!unloadedNote.empty())
                {
                    notes.push_back(unloadedNote);
                }
                if (root.handle != entity.handle && reader.has("isStatic"))
                {
                    notes.push_back("It streams with its root " + describeEntity(root) + ", and only the root's isStatic "
                                    "counts for that.");
                }
                nlohmann::json out{
                    {"entity", entityId(entity.handle)},
                    {"changed", changed},
                    {"isStatic", after.isStatic},
                    {"spatiallyLoaded", after.spatiallyLoaded},
                    {"streamingGrid", after.streamingGrid},
                    {"membership", std::move(membership)},
                    {"sector", std::move(sector)},
                    {"next", changed ? nlohmann::json("scene_save") : nlohmann::json(nullptr)},
                    {"notes", std::move(notes)}
                };
                return reply(std::move(out), (changed ? "Changed the streaming of " : "Nothing changed for ") +
                                                 describeEntity(entity) + ".");
            };
            registry.add(std::move(tool));
        }
    }

    void registerWorldSectorTools(ToolRegistry& registry, const ToolContext& context)
    {
        registerSectorGet(registry);
        registerSectorLoad(registry);
        registerSectorUnload(registry);
        registerStreamingControl(registry);
        registerStreamingStatus(registry, context);
        registerEntitySetStreaming(registry);
    }
}
