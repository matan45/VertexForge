#include "CoreTools.hpp"
#include "EnvironmentToolSupport.hpp"
#include "NavigationToolSupport.hpp"
#include "PathSandbox.hpp"
#include "TerrainToolSupport.hpp"
#include "ToolHelpers.hpp"
#include "WorldToolSupport.hpp"

#include "events/EventDispatcher.hpp"
#include "events/scene/EntityTransformEvents.hpp"
#include "events/scene/ScenePersistenceEvents.hpp"
#include "events/terrain/OceanEvents.hpp"
#include "events/terrain/TerrainEvents.hpp"
#include "events/world/HLODEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"
#include "string/FileNameSanitize.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// VK-1845: the open world as a whole - its files, grids and streaming config. The sectors, the streamer and the
// per-entity traits are in WorldSectorTools.cpp.
namespace mcp::tools
{
    void registerWorldSectorTools(ToolRegistry& registry, const ToolContext& context); // WorldSectorTools.cpp

    namespace
    {
        using namespace worldtool;
        namespace fs = std::filesystem;

        constexpr double minSectorSize = 8.0;    // the World Sectors window's slider
        constexpr double maxSectorSize = 8192.0;

        const std::vector<std::string> unsavedModes{"refuse", "save", "discard"};
        const std::vector<std::string> scopeNames{"world", "session"};

        bool hasExtension(const fs::path& path, const char* extension)
        {
            return detail::componentEquals(path.extension(), fs::path(extension));
        }

        // Another .vfworld beside `worldFile`, or empty.
        fs::path siblingWorld(const fs::path& worldFile)
        {
            std::error_code ec;
            for (const fs::directory_entry& entry : fs::directory_iterator(worldFile.parent_path(), ec))
            {
                std::error_code statError;
                if (entry.is_regular_file(statError) && hasExtension(entry.path(), ".vfworld") &&
                    !detail::componentEquals(entry.path().filename(), worldFile.filename()))
                {
                    return entry.path();
                }
            }
            return {};
        }

        bool holdsSectorFiles(const fs::path& folder)
        {
            std::error_code ec;
            for (const fs::directory_entry& entry : fs::directory_iterator(folder / "sectors", ec))
            {
                if (hasExtension(entry.path(), ".vfsector"))
                {
                    return true;
                }
            }
            return false;
        }

        // Why a new world cannot be written to `worldFile`, or "". Two worlds in one folder would share 'sectors',
        // whose files are named by grid and coordinate only.
        std::string newWorldPathProblem(const fs::path& worldFile)
        {
            const std::string ownFolder = " Each world needs its own folder: its sector files are named by coordinate "
                                          "only. Choose another 'name' or 'path'.";
            const std::string folder = shownPath(worldFile.parent_path().string());
            std::error_code ec;
            if (fs::exists(worldFile, ec))
            {
                return "'" + shownPath(worldFile.string()) + "' already exists. Choose another 'name' or 'path', or open "
                       "it with world_load.";
            }
            if (const fs::path other = siblingWorld(worldFile); !other.empty())
            {
                return "'" + folder + "' already holds the world '" + pathToUtf8(other.filename()) + "'." + ownFolder;
            }
            if (holdsSectorFiles(worldFile.parent_path()))
            {
                return "'" + folder + "/sectors' already holds the sector files of a world." + ownFolder;
            }
            return {};
        }

        // Metres per terrain tile, 0 without a terrain.
        float terrainTileSize()
        {
            try
            {
                return events::EventDispatcher::instance().query(events::terrain::GetActiveTerrainTileSizeQuery{});
            }
            catch (const std::runtime_error&)
            {
                return 0.0f; // no terrain service
            }
        }

        bool isBakeRunning()
        {
            return events::EventDispatcher::instance().query(events::world::hlod::GetHLODBakeProgressQuery{}).running;
        }

        // The names of the roots in a sector that hold a patrol route or a water body. route_create and
        // water_create_body keep theirs always loaded.
        std::vector<std::string> streamedRoutesAndWater()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            std::vector<services::EntityHandle> holders;
            for (const services::EntityData& route : navtool::entitiesWith(services::ComponentTypeId::NavRoute))
            {
                holders.push_back(route.handle);
            }
            try
            {
                for (const services::WaterBodyEntry& body : dispatcher.query(events::ocean::GetWaterBodiesQuery{}))
                {
                    holders.push_back(body.entity);
                }
            }
            catch (const std::runtime_error&)
            {
                // no ocean service
            }

            std::vector<std::string> names;
            std::vector<services::EntityHandle> roots;
            for (const services::EntityHandle& holder : holders)
            {
                events::world::GetEntitySectorQuery query;
                query.entity = holder;
                const services::EntitySectorInfo info = dispatcher.query(query);
                if (info.membership != services::SectorMembership::Sector ||
                    std::find(roots.begin(), roots.end(), info.root) != roots.end())
                {
                    continue;
                }
                roots.push_back(info.root);
                const std::optional<services::EntityData> root = findEntity(info.root);
                names.push_back(root.has_value() ? root->name : std::string());
            }
            return names;
        }

        nlohmann::json gridJson(const events::world::WorldGridInfo& grid)
        {
            return {
                {"grid", grid.gridIndex},
                {"name", grid.name},
                {"sectorSize", env::floatJson(grid.sectorConfig.sectorWorldSize)},
                {"tilesPerSector", grid.sectorConfig.tilesPerSector},
                {"alignedToTerrain", grid.sectorConfig.alignedToTerrain},
                {"drivesWorldSystems", grid.drivesWorldSystems},
                {"sectors", {{"total", grid.sectorCount}, {"loaded", grid.loadedSectorCount}}}
            };
        }

        nlohmann::json gridsJson()
        {
            nlohmann::json out = nlohmann::json::array();
            for (const events::world::WorldGridInfo& grid : worldGrids())
            {
                out.push_back(gridJson(grid));
            }
            return out;
        }

        world::SectorStreamingConfig savedConfig(uint8_t gridIndex)
        {
            events::world::GetPersistedStreamingConfigQuery query;
            query.gridIndex = gridIndex;
            return events::EventDispatcher::instance().query(query);
        }

        std::optional<world::SectorStreamingConfig> sessionConfig(uint8_t gridIndex)
        {
            events::world::GetStreamingConfigOverrideQuery query;
            query.gridIndex = gridIndex;
            return events::EventDispatcher::instance().query(query);
        }

        // {streaming, sessionOverride, effective}
        void addStreamingConfigs(nlohmann::json& out, uint8_t gridIndex)
        {
            events::world::GetWorldStreamingStatsQuery effective;
            effective.gridIndex = gridIndex;
            const std::optional<world::SectorStreamingConfig> session = sessionConfig(gridIndex);
            out["streaming"] = streamingJson(savedConfig(gridIndex));
            out["sessionOverride"] = session.has_value() ? streamingJson(*session) : nlohmann::json(nullptr);
            out["effective"] = streamingJson(events::EventDispatcher::instance().query(effective));
        }

        nlohmann::json hlodJson()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            const world::HLODConfig config = dispatcher.query(events::world::hlod::GetHLODConfigQuery{});
            const events::world::hlod::HLODBakeProgress bake =
                dispatcher.query(events::world::hlod::GetHLODBakeProgressQuery{});

            nlohmann::json tiers = nlohmann::json::array();
            for (const world::HLODTierConfig& tier : config.tiers)
            {
                tiers.push_back({
                    {"tier", tier.tier},
                    {"cellSize", tier.cellSize},
                    {"displayRadius", env::floatJson(tier.displayRadius)},
                    {"simplificationRatio", env::floatJson(tier.simplificationRatio)}
                });
            }
            return {
                {"enabled", config.enabled},
                {"tiers", std::move(tiers)},
                {"bake", {
                    {"running", bake.running},
                    {"cellsDone", bake.cellsDone},
                    {"cellsTotal", bake.cellsTotal},
                    {"cellsFailed", bake.cellsFailed},
                    {"tier", bake.currentTier}
                }}
            };
        }

        // Does loading the scene open this world by its name alone? The world service looks for <scene name>.vfworld
        // beside a scene that names no world.
        bool opensWithScene(const std::string& worldFile)
        {
            const std::string scene = events::EventDispatcher::instance().query(events::scene::GetCurrentScenePathQuery{});
            if (scene.empty())
            {
                return false;
            }
            std::error_code ec;
            return fs::equivalent(fs::path(scene).replace_extension(".vfworld"), fs::path(worldFile), ec);
        }

        std::string openWorldText()
        {
            return "World '" + shownPath(worldFileStatus(false).filePath) + "' is open.";
        }

        void registerWorldGet(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_get";
            tool.title = "Get world";
            tool.description =
                "World mode state: the open .vfworld and what is unsaved in it, every grid (sector size in metres, "
                "sector counts, the saved streaming config, the session override and the effective config), pause, and "
                "HLOD config with bake progress. Radii count sectors, not metres. unassignedEntities (null in Play "
                "mode) counts root entities whose sector has a file that is not loaded, as after every scene_load: a "
                "note names the sectors to load before you edit them. outsideSectors (null in Play mode) counts root "
                "entities that no sector has. ranges:true adds the valid ranges of "
                "world_set_streaming. Works in any mode; returns worldMode:false in an ordinary scene.";
            tool.inputSchema = closedObject({
                {"ranges", schema::boolean("Add the valid ranges of every streaming key. Default false.")}
            });
            tool.readOnly = true;
            tool.timeout = std::chrono::milliseconds(30000); // compares the loaded sectors with their files
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"ranges"}, "world_get");
                const ArgReader reader(args);
                const bool ranges = reader.optBool("ranges", false);
                const bool playing = isPlaying();

                nlohmann::json out{
                    {"worldMode", false},
                    {"playMode", playing},
                    {"world", nullptr},
                    {"grids", nlohmann::json::array()},
                    {"paused", false},
                    {"streamingActive", false},
                    {"hlod", nullptr},
                    {"notes", nlohmann::json::array()}
                };
                if (ranges)
                {
                    out["ranges"] = env::rangesJson(streamingTable());
                }
                if (!isWorldModeActive())
                {
                    return reply(std::move(out), "No world is open: this is an ordinary scene.");
                }

                // In Play the loaded sectors hold gameplay positions, not edits.
                const services::WorldFileStatus status = worldFileStatus(!playing);
                const services::WorldStreamingStatus streaming = worldStreamingStatus();
                nlohmann::json notes = nlohmann::json::array();
                const std::string path = shownPath(status.filePath);
                if (pathFromUtf8(path).is_absolute())
                {
                    notes.push_back("The world file lies outside the project: world_load cannot open it, and an exported "
                                    "game does not contain it.");
                }
                if (status.alwaysLoadedMigrations > 0)
                {
                    notes.push_back(countText(status.alwaysLoadedMigrations, "entity has", "entities have") +
                                    " become always loaded since the last scene_save. Only the scene file keeps them: "
                                    "run scene_save.");
                }
                // Play saves nothing, so nothing can get lost there.
                const RootCounts roots = playing ? RootCounts{} : countRoots();
                for (std::string& note : sectorWarnings(roots))
                {
                    notes.push_back(std::move(note));
                }

                out["worldMode"] = true;
                out["world"] = {
                    {"name", status.name},
                    {"path", path},
                    {"unsaved", {
                        {"sectors", dirtySectorCount(status)},
                        {"entities", status.unsavedEntities},
                        {"waitingEntities", status.waitingEntities},
                        {"settings", status.settingsEdited},
                        {"alwaysLoadedMigrations", status.alwaysLoadedMigrations}
                    }},
                    {"unassignedEntities", playing ? nlohmann::json(nullptr)
                                                   : nlohmann::json(roots.unassignedNames.size())},
                    {"outsideSectors", playing ? nlohmann::json(nullptr) : nlohmann::json(roots.outsideNames.size())},
                    {"saveBlocked", status.saveRefusal.empty() ? nlohmann::json(nullptr)
                                                               : nlohmann::json(status.saveRefusal)}
                };
                for (const events::world::WorldGridInfo& grid : worldGrids())
                {
                    nlohmann::json entry = gridJson(grid);
                    addStreamingConfigs(entry, grid.gridIndex);
                    out["grids"].push_back(std::move(entry));
                }
                out["paused"] = streaming.paused;
                out["streamingActive"] = streaming.streamingActive;
                out["hlod"] = hlodJson();
                out["notes"] = std::move(notes);

                const std::string unsaved = unsavedText(status);
                const std::size_t loose = roots.unassignedNames.size() + roots.outsideNames.size();
                const std::string unassigned =
                    loose == 0 ? std::string() : ", " + countText(loose, "entity", "entities") + " in no loaded sector";
                return reply(std::move(out), "World '" + status.name + "': " +
                                                 std::to_string(streaming.loadedSectors) + " of " +
                                                 countText(streaming.totalSectors, "sector", "sectors") + " loaded, " +
                                                 (unsaved.empty() ? std::string("nothing unsaved")
                                                                  : "unsaved: " + unsaved) + unassigned + ".");
            };
            registry.add(std::move(tool));
        }

        // The sector grid of a new world: cut to the terrain's tiles when there is a terrain, else as given.
        world::SectorConfig newSectorConfig(const ArgReader& reader, float tileSize)
        {
            const auto tiles = static_cast<int32_t>(reader.optIntInRange("tilesPerSector", 1, 64, 4));
            const double size = reader.optNumberInRange("sectorSize", minSectorSize, maxSectorSize,
                                                        world::SectorConfig{}.sectorWorldSize);
            if (!reader.optBool("alignToTerrain", true) || tileSize <= 0.0f)
            {
                world::SectorConfig config;
                config.sectorWorldSize = static_cast<float>(size);
                config.tilesPerSector = tiles;
                return config;
            }

            const world::SectorConfig config = world::alignSectorConfigToTerrain(tileSize, tiles);
            const std::string sum = std::format("the terrain's tiles are {} metres, so {} per sector edge make sectors "
                                                "of {} metres", tileSize, tiles, config.sectorWorldSize);
            if (reader.has("sectorSize") && std::abs(size - config.sectorWorldSize) > 0.001)
            {
                throw ArgError(std::format("sectorSize {} does not fit the terrain: {}. Leave sectorSize out, change "
                                           "tilesPerSector, or pass alignToTerrain:false", size, sum));
            }
            if (config.sectorWorldSize < minSectorSize || config.sectorWorldSize > maxSectorSize)
            {
                throw ArgError(std::format("{}, outside {} to {}. Change tilesPerSector, or pass alignToTerrain:false",
                                           sum, minSectorSize, maxSectorSize));
            }
            return config;
        }

        // The radii of a new world or grid over `config`. Throws ArgError when they do not fit together.
        world::SectorStreamingConfig withRadii(const world::SectorStreamingConfig& config, const ArgReader& reader)
        {
            StreamingSettings settings = streamingSettings(config);
            settings.loadRadius = static_cast<float>(reader.optNumberInRange("loadRadius", 1, 32, config.loadRadius));
            settings.prefetchRadius =
                static_cast<float>(reader.optNumberInRange("prefetchRadius", 0, 40, config.prefetchRadius));
            const float outer = std::max(settings.loadRadius, settings.prefetchRadius);
            settings.unloadRadius = static_cast<float>(reader.optNumberInRange("unloadRadius", 2, 48, outer + 1.0f));
            if (const std::string problem = radiusProblem(settings); !problem.empty())
            {
                throw ArgError(problem);
            }
            return withStreamingSettings(config, settings);
        }

        // Leaves World mode after a world_create or world_load that failed halfway.
        void leaveBrokenWorld()
        {
            if (isWorldModeActive())
            {
                events::EventDispatcher::instance().execute(events::world::ClearWorldCommand{});
            }
        }

        void registerWorldCreate(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_create";
            tool.title = "Create world";
            tool.description =
                "Turn the open scene into a world with sector streaming. Every root entity goes to the sector under its "
                "position, except terrain, ocean, IBL, cameras, UI canvases and entities with spatiallyLoaded false "
                "(entity_set_streaming). sectorSize is in metres, the radii count sectors. With a terrain, "
                "alignToTerrain (default true) makes sectorSize = terrain tile size x tilesPerSector. Unsaved terrains "
                "are saved first. Writes the .vfworld and one file per sector, by default to "
                "worlds/<name>/<name>.vfworld; each world needs its own folder. Run scene_save afterwards: the scene "
                "file names its world. Not undoable (world_convert_to_flat reverses it). Refused in Play mode, while a "
                "scene load is pending, while a world is open and while an HLOD bake runs.";
            tool.inputSchema = closedObject({
                {"name", schema::string("The world's name.")},
                {"path", schema::string("Project-relative .vfworld path in a folder without another world. Optional.")},
                {"sectorSize", schema::numberRange("Metres per sector edge. Default 128, or from the terrain.",
                                                   minSectorSize, maxSectorSize)},
                {"tilesPerSector", schema::integerRange("Terrain tiles per sector edge. Default 4.", 1, 64)},
                {"alignToTerrain", schema::boolean("Cut the sectors to the terrain's tiles. Default true; without a "
                                                   "terrain it does nothing.")},
                {"loadRadius", schema::numberRange("Sectors. Default 4.", 1, 32)},
                {"prefetchRadius", schema::numberRange("Sectors. 0 (default) = loadRadius.", 0, 40)},
                {"unloadRadius", schema::numberRange("Sectors. Default: the larger of the two + 1.", 2, 48)}
            }, {"name"});
            tool.timeout = std::chrono::milliseconds(300000);
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"name", "path", "sectorSize", "tilesPerSector", "alignToTerrain",
                                              "loadRadius", "prefetchRadius", "unloadRadius"}, "world_create");
                const ArgReader reader(args);
                auto& dispatcher = events::EventDispatcher::instance();

                events::world::CreateWorldCommand command;
                command.name = reader.requireString("name");
                if (command.name.find_first_not_of(" \t\r\n") == std::string::npos)
                {
                    throw ArgError("argument 'name' must not be empty");
                }
                const float tileSize = terrainTileSize();
                command.sectorConfig = newSectorConfig(reader, tileSize);

                // The creation wizard's choices: read ahead along the motion, and load faster after a jump.
                world::SectorStreamingConfig streaming;
                streaming.lookaheadSeconds = 1.0f;
                streaming.burstFrames = 30;
                command.streamingConfig = withRadii(streaming, reader);

                if (const std::optional<std::string> blocked = env::editBlocker("create a world"))
                {
                    return ToolResult::error(*blocked);
                }
                if (isWorldModeActive())
                {
                    return ToolResult::error(openWorldText() + " world_clear closes it, world_convert_to_flat turns it "
                                             "back into an ordinary scene.");
                }
                // VK-1845: closing a world cancels its bake, but the cells already started still finish.
                if (isBakeRunning())
                {
                    return ToolResult::error("Cannot create a world yet: the HLOD bake of the world that was closed is "
                                             "still finishing its last cells. Try again in a moment.");
                }

                fs::path target;
                if (reader.has("path"))
                {
                    std::string error;
                    const std::optional<fs::path> inside =
                        resolveInside(terrainProjectRoot(), reader.requireString("path"), error, ".vfworld");
                    if (!inside.has_value())
                    {
                        throw ArgError("argument 'path': " + error);
                    }
                    target = *inside;
                }
                else
                {
                    const fs::path stem = pathFromUtf8(strutil::toSafeFileStem(command.name, "World"));
                    target = mcpAssetFolder() / "worlds" / stem / stem;
                    target += ".vfworld";
                }
                if (const std::string problem = newWorldPathProblem(target); !problem.empty())
                {
                    return ToolResult::error("World NOT created: " + problem);
                }

                // The scene file written afterwards refers to the terrains, as scene_save's does.
                TerrainSaveReport terrains = saveUnsavedTerrains();
                if (!terrains.ok)
                {
                    return ToolResult::error("World NOT created: " + terrains.error);
                }

                std::error_code ec;
                const fs::path folder = target.parent_path();
                const bool folderExisted = fs::exists(folder, ec);
                fs::create_directories(folder, ec);
                if (ec)
                {
                    return ToolResult::error("World NOT created: cannot create directory '" + pathToUtf8(folder) +
                                             "': " + ec.message());
                }

                command.filePath = target.string();
                std::string failure;
                try
                {
                    if (!dispatcher.execute(command))
                    {
                        failure = "the engine could not write its files";
                    }
                }
                catch (const std::exception& e)
                {
                    failure = e.what();
                }
                if (!failure.empty())
                {
                    leaveBrokenWorld();
                    if (!folderExisted)
                    {
                        fs::remove(folder / "sectors", ec); // both only when nothing was written into them
                        fs::remove(folder, ec);
                    }
                    return ToolResult::error(engineFailure("World NOT created: " + failure));
                }

                const RootCounts roots = countRoots();
                std::vector<std::string> warnings = std::move(terrains.warnings);
                if (reader.has("alignToTerrain") && reader.optBool("alignToTerrain", true) && tileSize <= 0.0f)
                {
                    warnings.push_back("alignToTerrain did nothing: the scene has no terrain. A terrain made later is not "
                                       "aligned, so create the terrain before the world.");
                }
                if (dispatcher.query(events::scene::GetCurrentScenePathQuery{}).empty())
                {
                    warnings.push_back("The scene has no file yet, so nothing names this world: run scene_save with a "
                                       "'path'.");
                }
                if (!roots.dynamicNames.empty())
                {
                    warnings.push_back(countText(roots.dynamicNames.size(), "entity has", "entities have") +
                                       " isStatic false (" + namesText(roots.dynamicNames) + "): such an entity stays "
                                       "alive when its sector unloads. entity_set_streaming changes it.");
                }
                if (const std::vector<std::string> streamed = streamedRoutesAndWater(); !streamed.empty())
                {
                    warnings.push_back(countText(streamed.size(), "entity holds", "entities hold") +
                                       " a patrol route or a water body and went to a sector (" + namesText(streamed) +
                                       "): it disappears when that sector unloads. Keep it loaded with "
                                       "entity_set_streaming {spatiallyLoaded:false}.");
                }

                const float sectorSize = command.sectorConfig.sectorWorldSize;
                const std::size_t sectors = gridSectors(world::kPrimaryGridIndex).size();
                nlohmann::json out{
                    {"created", true},
                    {"name", command.name},
                    {"path", shownPath(command.filePath)},
                    {"sectorSize", env::floatJson(sectorSize)},
                    {"tilesPerSector", command.sectorConfig.tilesPerSector},
                    {"alignedToTerrain", command.sectorConfig.alignedToTerrain},
                    // How far sectors reach from the origin on each axis.
                    {"extentMetres", static_cast<double>(world::kMaxSectorCoord) * sectorSize},
                    {"sectors", sectors},
                    {"entitiesAssigned", roots.inSectors},
                    {"alwaysLoaded", roots.alwaysLoaded},
                    {"terrains", std::move(terrains.saved)},
                    {"next", "Run scene_save so the scene file names this world."},
                    {"warnings", warnings}
                };
                return reply(std::move(out), "Created world '" + command.name + "' with " +
                                                 countText(sectors, "sector", "sectors") +
                                                 ". Run scene_save so the scene file names it.");
            };
            registry.add(std::move(tool));
        }

        void registerWorldLoad(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_load";
            tool.title = "Load world";
            tool.description =
                "Open a .vfworld in the current scene. Usually not needed: scene_load opens the world a scene was saved "
                "with. No sector is in memory afterwards: use world_sector_load, or turn on editModeStreaming with "
                "world_set_streaming. An entity already in the scene joins a sector only when that sector loads and its file "
                "lists the entity. Refused in Play mode, while a scene load is pending and while a world is open.";
            tool.inputSchema = closedObject({
                {"path", schema::string("Project-relative path of an existing .vfworld.")}
            }, {"path"});
            tool.timeout = std::chrono::milliseconds(120000);
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"path"}, "world_load");
                const ArgReader reader(args);
                const std::string requested = reader.requireString("path");

                if (const std::optional<std::string> blocked = env::editBlocker("open a world"))
                {
                    return ToolResult::error(*blocked);
                }
                if (isWorldModeActive())
                {
                    return ToolResult::error(openWorldText() + " world_clear closes it; scene_load opens another scene "
                                             "with its own world.");
                }

                std::string error;
                const std::optional<fs::path> file = resolveInside(terrainProjectRoot(), requested, error, ".vfworld");
                if (!file.has_value())
                {
                    throw ArgError("argument 'path': " + error);
                }
                std::error_code ec;
                if (!fs::is_regular_file(*file, ec))
                {
                    return ToolResult::error("There is no world file '" + requested + "'. assets_list {type:\"World\"} "
                                             "lists the project's worlds.");
                }

                events::world::LoadWorldCommand command;
                command.filePath = file->string();
                std::string failure;
                try
                {
                    if (!events::EventDispatcher::instance().execute(command))
                    {
                        failure = "the file could not be read";
                    }
                }
                catch (const std::exception& e)
                {
                    failure = e.what();
                }
                if (!failure.empty())
                {
                    leaveBrokenWorld();
                    return ToolResult::error(engineFailure("World NOT opened: " + failure));
                }

                const services::WorldFileStatus status = worldFileStatus(false);
                const RootCounts roots = countRoots();
                nlohmann::json grids = nlohmann::json::array();
                std::size_t sectors = 0;
                for (const events::world::WorldGridInfo& grid : worldGrids())
                {
                    sectors += grid.sectorCount;
                    grids.push_back({{"grid", grid.gridIndex}, {"name", grid.name}, {"sectors", grid.sectorCount}});
                }
                const std::vector<std::string> warnings = sectorWarnings(roots);
                const std::string next = "Load sectors with world_sector_load, or stream around the viewport with "
                                         "world_set_streaming {config:{editModeStreaming:true}}. scene_save writes this "
                                         "world's name into the scene file.";
                nlohmann::json out{
                    {"loaded", true},
                    {"path", shownPath(status.filePath)},
                    {"name", status.name},
                    {"grids", std::move(grids)},
                    {"unassignedEntities", roots.unassignedNames.size()},
                    {"next", next},
                    {"warnings", warnings}
                };
                return reply(std::move(out), "Opened world '" + status.name + "' with " +
                                                 countText(sectors, "sector", "sectors") + ", none in memory yet.");
            };
            registry.add(std::move(tool));
        }

        void registerWorldSave(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_save";
            tool.title = "Save world";
            tool.description =
                "Write the open world: the .vfworld (grids, streaming, HLOD config) and the file of every changed sector "
                "in memory. Entities created since the last save get their sector now. Not written: terrain "
                "(terrain_save) and the scene file, which names the world and holds the always-loaded entities. The scene "
                "file can also hold older copies of the entities in loaded sectors, and at the next scene_load those win "
                "over what world_save wrote. scene_save writes all three in the right order, so prefer it; after "
                "world_save run it to finish. Refused in Play mode, while a scene load is pending and while an HLOD bake "
                "runs.";
            tool.inputSchema = closedObject(nlohmann::json::object());
            tool.timeout = std::chrono::milliseconds(300000);
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {}, "world_save");
                requireWorld();
                if (const std::optional<std::string> blocked = env::editBlocker("save the world"))
                {
                    return ToolResult::error(*blocked);
                }

                const WorldSaveReport report = saveOpenWorld();
                if (!report.ok)
                {
                    return ToolResult::error(report.error);
                }
                nlohmann::json out{
                    {"saved", true},
                    {"path", report.path},
                    {"sectorsWritten", report.sectorsWritten},
                    {"waitingEntities", report.after.waitingEntities},
                    {"alwaysLoadedMigrations", report.after.alwaysLoadedMigrations},
                    {"next", finishWithSceneSave},
                    {"warnings", report.warnings}
                };
                return reply(std::move(out), "Saved the world, " +
                                                 countText(report.sectorsWritten, "sector file", "sector files") +
                                                 " written. Run scene_save to finish.");
            };
            registry.add(std::move(tool));
        }

        void registerWorldClear(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_clear";
            tool.title = "Close world";
            tool.description =
                "Close the open world. The scene goes back to an ordinary scene that keeps only the entities in memory "
                "now; entities of unloaded sectors stay in the .vfsector files. No file is deleted, and world_load opens "
                "it again. To keep every entity in the scene use world_convert_to_flat. Run scene_save afterwards or the "
                "next scene_load opens the world again. 'unsaved' decides about edits the world's files do not have yet: "
                "refuse (default), save (world_save first), discard (close without writing them). Refused in Play mode, "
                "while a scene load is pending, while sectors load or unload and while an HLOD bake runs.";
            tool.inputSchema = closedObject({
                {"unsaved", schema::enumString("Unsaved edits: refuse (default), save, discard.", unsavedModes)}
            });
            tool.destructive = true;
            tool.timeout = std::chrono::milliseconds(300000);
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"unsaved"}, "world_clear");
                const ArgReader reader(args);
                const std::string mode = reader.optEnum("unsaved", unsavedModes, "refuse");
                requireWorld();
                if (const std::optional<std::string> blocked = env::editBlocker("close the world"))
                {
                    return ToolResult::error(*blocked);
                }
                if (isBakeRunning())
                {
                    return ToolResult::error("Cannot close the world while an HLOD bake runs. Finish or cancel it in the "
                                             "World Sectors window.");
                }
                // Closing drops what is queued: an entity that should leave would stay, and a sector would stay half
                // spawned.
                const services::WorldStreamingStatus streaming = worldStreamingStatus();
                if (streaming.pendingFileLoads + streaming.pendingEntitySpawns + streaming.pendingEntityUnloads +
                        streaming.loadingSectors > 0)
                {
                    return ToolResult::error("World NOT closed: sectors are still loading or unloading. " +
                                             std::string(waitUntilSettled));
                }

                const services::WorldFileStatus status = worldFileStatus(true);
                const std::string path = shownPath(status.filePath);
                const std::string unsaved = unsavedText(status);
                std::vector<std::string> warnings;
                const bool save = mode == "save" && !unsaved.empty();
                if (!unsaved.empty() && mode == "refuse")
                {
                    return ToolResult::error("World NOT closed: its files miss " + unsaved + ". Pass unsaved:\"save\" to "
                                             "write them first, or unsaved:\"discard\" to close without writing them.");
                }
                if (save)
                {
                    WorldSaveReport report = saveOpenWorld();
                    if (!report.ok)
                    {
                        return ToolResult::error("World NOT closed: " + report.error);
                    }
                    if (report.after.waitingEntities > 0)
                    {
                        return ToolResult::error("World NOT closed: " +
                                                 countText(report.after.waitingEntities, "entity is", "entities are") +
                                                 " not in a sector file yet: the sector is still loading, or its file "
                                                 "could not be read (failedSectors in world_streaming_status). Try again "
                                                 "when streaming is settled, or pass unsaved:\"discard\", which leaves "
                                                 "them in the scene.");
                    }
                }
                else if (!unsaved.empty())
                {
                    warnings.push_back("The world's files miss " + unsaved + ". What is in memory stays in the scene as "
                                       "it is.");
                }

                // After a scene_load the copies from the scene file are alive while their sectors are not loaded: they
                // stay in the scene too, although the header of the sector's file counts them.
                const uint64_t copies = countRoots().unassignedNames.size();
                uint64_t kept = copies + (save ? 0 : status.waitingEntities); // waiting: in the scene, in no sector yet
                uint64_t left = 0;
                for (const events::world::WorldGridInfo& grid : worldGrids())
                {
                    for (const services::WorldSectorSummary& sector : gridSectors(grid.gridIndex))
                    {
                        (sector.state == world::SectorState::Loaded ? kept : left) += sector.entityCount;
                    }
                }
                left -= std::min(left, copies);

                events::EventDispatcher::instance().execute(events::world::ClearWorldCommand{});
                if (isWorldModeActive())
                {
                    return ToolResult::error(engineFailure("The engine did not close the world"));
                }

                if (opensWithScene(status.filePath))
                {
                    warnings.push_back("The world file lies beside the scene file and has its name, so every scene_load "
                                       "opens it, whatever the scene file says. Move or rename the .vfworld to stop that.");
                }
                if (left > 0)
                {
                    warnings.push_back(countText(left, "entity is", "entities are") + " only in the .vfsector files of '" +
                                       path + "' now. world_load opens the world again.");
                }
                nlohmann::json out{
                    {"closed", true},
                    {"path", path},
                    {"saved", save},
                    {"entitiesKept", kept},
                    {"entitiesLeftInFiles", left},
                    {"next", "Run scene_save, or the next scene_load opens the world again."},
                    {"warnings", warnings}
                };
                return reply(std::move(out), "Closed the world '" + path + "'.");
            };
            registry.add(std::move(tool));
        }

        void registerWorldConvertToFlat(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_convert_to_flat";
            tool.title = "Convert world to an ordinary scene";
            tool.description =
                "Load every sector into the scene and close the world for good. The world is saved first, then its files "
                "move to sectors.bak beside it. Per-sector data layers, and an entity that could not be read (logs_read "
                "names it), survive only in that backup. The scene is unsaved afterwards: run scene_save, or the "
                "entities exist only in memory. Refused in Play mode, while a scene load is pending, while "
                "sectors load or unload and while an HLOD bake runs.";
            tool.inputSchema = closedObject({
                {"replaceBackup", schema::boolean("Delete an older sectors.bak. Default false: its presence is an error.")}
            });
            tool.destructive = true;
            tool.timeout = std::chrono::milliseconds(600000);
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"replaceBackup"}, "world_convert_to_flat");
                const ArgReader reader(args);
                const bool replaceBackup = reader.optBool("replaceBackup", false);
                requireWorld();
                if (const std::optional<std::string> blocked = env::editBlocker("convert the world"))
                {
                    return ToolResult::error(*blocked);
                }

                // The engine checks most of this too, but only logs its reason.
                const services::WorldFileStatus status = worldFileStatus(false);
                if (!status.saveRefusal.empty())
                {
                    return ToolResult::error("Cannot convert the world: " + status.saveRefusal);
                }
                const services::WorldStreamingStatus streaming = worldStreamingStatus();
                if (streaming.pendingFileLoads + streaming.pendingHlodLoads + streaming.pendingEntitySpawns +
                        streaming.pendingEntityUnloads + streaming.loadingSectors + streaming.prefetchingSectors > 0)
                {
                    return ToolResult::error("Cannot convert the world while sectors load or unload. " +
                                             std::string(waitUntilSettled));
                }
                const std::optional<fs::path> root = tryTerrainProjectRoot();
                const fs::path worldFile = terrainEnginePath(root, status.filePath);
                if (const fs::path other = siblingWorld(worldFile); !other.empty())
                {
                    return ToolResult::error("Cannot convert the world: '" + pathToUtf8(other.filename()) + "' lies in the "
                                             "same folder, and both use its 'sectors' folder. Move one of them away.");
                }
                std::error_code ec;
                const fs::path backup = worldFile.parent_path() / "sectors.bak";
                if (!replaceBackup && fs::exists(backup, ec))
                {
                    return ToolResult::error("'" + projectRelativeUtf8(root, backup) + "' already holds a backup of an "
                                             "earlier conversion or repartition. Pass replaceBackup:true to delete it, or "
                                             "move it away first.");
                }

                uint32_t entities = 0;
                std::string backupFolder;
                auto& dispatcher = events::EventDispatcher::instance();
                const events::ScopedSubscription subscription(
                    dispatcher.subscribe<events::world::WorldFlattenedNotification>(
                        [&entities, &backupFolder](const events::world::WorldFlattenedNotification& notification)
                        {
                            entities = notification.entityCount;
                            backupFolder = notification.backupDirectory;
                        }));
                if (!dispatcher.execute(events::world::ConvertWorldToFlatCommand{}))
                {
                    return ToolResult::error(engineFailure("World NOT converted. It is still open, and no entity was "
                                                           "added to the scene"));
                }

                nlohmann::json out{
                    {"flattened", true},
                    {"entities", entities},
                    {"backup", shownPath(backupFolder)},
                    {"next", "Run scene_save now: the entities exist only in memory and in the backup."}
                };
                return reply(std::move(out), countText(entities, "entity is", "entities are") +
                                                 " now part of the ordinary scene. Run scene_save now.");
            };
            registry.add(std::move(tool));
        }

        void registerWorldSetStreaming(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_set_streaming";
            tool.title = "Set world streaming";
            tool.description =
                "Change how one grid of the open world streams. 'config' holds only the keys to change; radii count "
                "sectors, not metres, and world_get {ranges:true} lists every range. scope world (default) changes the "
                "config that world_save writes; it is refused in Play mode, because play_stop brings the saved settings "
                "back. scope session sets a temporary override that also works in Play mode, is never saved and hides "
                "the world's config until clearSession:true or another world opens. editModeStreaming:true streams "
                "around the viewport camera in Edit mode. Not undoable. Returns {grid, scope, changed, changes, "
                "streaming, sessionOverride, effective, notes}.";
            tool.inputSchema = closedObject({
                {"grid", schema::integerRange("Default 0.", 0, world::kMaxGrids - 1)},
                {"scope", schema::enumString("world (default) = saved with world_save. session = a temporary override.",
                                             scopeNames)},
                {"config", env::schemaJson(streamingTable(), "Keys to change.")},
                {"clearSession", schema::boolean("Drop the session override. Not together with scope session.")}
            });
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"grid", "scope", "config", "clearSession"}, "world_set_streaming");
                const ArgReader reader(args);
                const std::string scope = reader.optEnum("scope", scopeNames, "world");
                const bool session = scope == "session";
                const bool clearSession = reader.optBool("clearSession", false);
                if (!reader.has("config") && !clearSession)
                {
                    throw ArgError("give 'config' with the keys to change, or clearSession:true");
                }
                if (session && clearSession)
                {
                    throw ArgError("clearSession drops the override that scope session sets; use only one of them");
                }

                requireWorld();
                if (const std::optional<std::string> blocked = env::sceneLoadBlocker("change the streaming config"))
                {
                    return ToolResult::error(*blocked);
                }
                const uint8_t grid = requireGrid(reader).gridIndex;
                if (reader.has("config") && !session && isPlaying())
                {
                    return ToolResult::error("Cannot change the world's config in Play mode: play_stop brings the saved "
                                             "settings back. Use scope:\"session\" to try values now, or call play_stop "
                                             "first.");
                }

                auto& dispatcher = events::EventDispatcher::instance();
                const world::SectorStreamingConfig savedBefore = savedConfig(grid);
                const std::optional<world::SectorStreamingConfig> sessionBefore = sessionConfig(grid);
                world::SectorStreamingConfig base = savedBefore;
                if (session)
                {
                    base = sessionBefore.value_or(savedBefore);
                    world::normalizeStreamingConfig(base); // the form the engine keeps an override in
                }

                bool wanted = false;
                if (reader.has("config"))
                {
                    const StreamingSettings current = streamingSettings(base);
                    const StreamingSettings staged = patchStreaming(current, reader.raw("config"));
                    if (session && (staged.maxTerrainLoadsPerFrame != current.maxTerrainLoadsPerFrame ||
                                    staged.maxTerrainUnloadsPerFrame != current.maxTerrainUnloadsPerFrame))
                    {
                        throw ArgError("maxTerrainLoadsPerFrame and maxTerrainUnloadsPerFrame work only with scope "
                                       "world: the terrain reads them when a world loads, and that drops the override");
                    }
                    world::SectorStreamingConfig config = withStreamingSettings(base, staged);
                    if (session)
                    {
                        world::normalizeStreamingConfig(config);
                    }
                    wanted = !env::diffJson(streamingTable(), current, streamingSettings(config)).empty();
                    if (wanted && session)
                    {
                        events::world::SetStreamingConfigOverrideCommand command;
                        command.gridIndex = grid;
                        command.config = config;
                        dispatcher.execute(command);
                    }
                    else if (wanted)
                    {
                        events::world::SetStreamingConfigCommand command;
                        command.gridIndex = grid;
                        command.config = config;
                        dispatcher.execute(command);
                    }
                }
                const bool cleared = clearSession && sessionBefore.has_value();
                if (cleared)
                {
                    events::world::ClearStreamingConfigOverrideCommand command;
                    command.gridIndex = grid;
                    dispatcher.execute(command);
                }

                const std::optional<world::SectorStreamingConfig> sessionAfter = sessionConfig(grid);
                const world::SectorStreamingConfig after = session ? sessionAfter.value_or(base) : savedConfig(grid);
                nlohmann::json changes =
                    env::diffJson(streamingTable(), streamingSettings(base), streamingSettings(after));
                if (wanted && changes.empty())
                {
                    return ToolResult::error(engineFailure("The engine did not take the new config"));
                }

                nlohmann::json notes = nlohmann::json::array();
                if (wanted && !session)
                {
                    notes.push_back("Not saved yet: run world_save.");
                    if (sessionAfter.has_value())
                    {
                        notes.push_back("This grid has a session override, which hides the change until clearSession:true.");
                    }
                    if (changes.contains("maxTerrainLoadsPerFrame") || changes.contains("maxTerrainUnloadsPerFrame"))
                    {
                        notes.push_back("The terrain budgets take effect the next time the world loads.");
                    }
                }
                if (wanted && session)
                {
                    notes.push_back("Session only: world_save does not write it.");
                }

                const bool changed = wanted || cleared;
                nlohmann::json out{
                    {"grid", grid},
                    {"scope", scope},
                    {"changed", changed},
                    {"changes", std::move(changes)}
                };
                addStreamingConfigs(out, grid);
                out["notes"] = std::move(notes);
                return reply(std::move(out), !changed ? std::string("Nothing changed.")
                                                      : "Changed the streaming of grid " + std::to_string(grid) + ".");
            };
            registry.add(std::move(tool));
        }

        std::string describeGrid(const events::world::WorldGridInfo& grid)
        {
            return "grid " + std::to_string(grid.gridIndex) + " '" + grid.name + "'";
        }

        uint8_t addGrid(const ArgReader& reader)
        {
            if (!reader.has("name") || !reader.has("sectorSize"))
            {
                throw ArgError("a new grid needs 'name' and 'sectorSize'; to change one, give its 'grid' index");
            }
            events::world::AddWorldGridCommand command;
            command.name = reader.requireString("name");
            if (command.name.empty())
            {
                throw ArgError("argument 'name' must not be empty");
            }
            command.sectorConfig.sectorWorldSize =
                static_cast<float>(reader.requireNumberInRange("sectorSize", minSectorSize, maxSectorSize));
            command.streamingConfig = withRadii(command.streamingConfig, reader);
            if (worldGrids().size() >= world::kMaxGrids)
            {
                throw std::runtime_error("The world already has " + std::to_string(world::kMaxGrids) +
                                         " grids, the most it can have.");
            }
            const uint8_t added = events::EventDispatcher::instance().execute(command);
            if (added >= world::kMaxGrids)
            {
                throw std::runtime_error(engineFailure("The engine did not add the grid"));
            }
            return added;
        }

        // Rename and / or resize. Returns false when nothing differs.
        bool changeGrid(const ArgReader& reader, const events::world::WorldGridInfo& grid)
        {
            events::world::SetWorldGridCommand command;
            command.gridIndex = grid.gridIndex;
            command.name = reader.optString("name", grid.name);
            command.sectorConfig = grid.sectorConfig;
            if (command.name.empty())
            {
                throw ArgError("argument 'name' must not be empty");
            }
            command.sectorConfig.sectorWorldSize = static_cast<float>(reader.optNumberInRange(
                "sectorSize", minSectorSize, maxSectorSize, grid.sectorConfig.sectorWorldSize));
            const bool resized = command.sectorConfig.sectorWorldSize != grid.sectorConfig.sectorWorldSize;
            if (resized && grid.sectorCount > 0)
            {
                throw std::runtime_error("Cannot change the sector size of " + describeGrid(grid) + ": it has " +
                                         countText(grid.sectorCount, "sector", "sectors") + ", cut to the old size. "
                                         "Repartition it in the World Sectors window.");
            }
            if (!resized && command.name == grid.name)
            {
                return false;
            }
            command.sectorConfig.alignedToTerrain = !resized && grid.sectorConfig.alignedToTerrain;
            if (!events::EventDispatcher::instance().execute(command))
            {
                throw std::runtime_error(engineFailure("The engine did not change " + describeGrid(grid)));
            }
            return true;
        }

        void registerWorldSetGrid(ToolRegistry& registry)
        {
            ToolDef tool;
            tool.name = "world_set_grid";
            tool.title = "Add, change or remove a world grid";
            tool.description =
                "A world can have up to 8 grids over the same ground, for example small sectors for clutter. Without "
                "'grid' a new one is added ('name' and 'sectorSize' required); with 'grid' that one is renamed, resized "
                "(only while it has no sectors) or removed (remove:true, only while it has no sector files or "
                "entities). Removing one moves the indices above it down by one, for its entities too. Grid 0 "
                "'Default' drives terrain, ocean, navmesh and HLOD and cannot be removed. Put an entity on a grid with "
                "entity_set_streaming, and change a grid's streaming with world_set_streaming. Not undoable. Refused in "
                "Play mode and while a scene load is pending. Returns {action, grid, grids, next}.";
            tool.inputSchema = closedObject({
                {"grid", schema::integerRange("The grid to change or remove. Omit to add one.", 0, world::kMaxGrids - 1)},
                {"name", schema::string("The grid's name.")},
                {"sectorSize", schema::numberRange("Metres per sector edge.", minSectorSize, maxSectorSize)},
                {"loadRadius", schema::numberRange("Sectors. New grid only. Default 4.", 1, 32)},
                {"unloadRadius", schema::numberRange("Sectors. New grid only. Default loadRadius + 1.", 2, 48)},
                {"remove", schema::boolean("Remove the grid.")}
            });
            tool.destructive = true;
            tool.handler = [](const nlohmann::json& args) -> ToolResult
            {
                env::rejectUnknownArgs(args, {"grid", "name", "sectorSize", "loadRadius", "unloadRadius", "remove"},
                                       "world_set_grid");
                const ArgReader reader(args);
                const bool remove = reader.optBool("remove", false);
                const bool existing = reader.has("grid");
                if (remove && !existing)
                {
                    throw ArgError("remove needs 'grid', the index of the grid to remove");
                }
                if (existing && (reader.has("loadRadius") || reader.has("unloadRadius")))
                {
                    throw ArgError("loadRadius and unloadRadius are only for a new grid; use world_set_streaming for an "
                                   "existing one");
                }
                if (remove && (reader.has("name") || reader.has("sectorSize")))
                {
                    throw ArgError("remove goes only with 'grid'");
                }
                if (existing && !remove && !reader.has("name") && !reader.has("sectorSize"))
                {
                    throw ArgError("give 'name', 'sectorSize' or remove:true");
                }
                requireWorld();
                if (const std::optional<std::string> blocked = env::editBlocker("change the world's grids"))
                {
                    return ToolResult::error(*blocked);
                }

                std::string action;
                uint8_t index = 0;
                if (!existing)
                {
                    index = addGrid(reader);
                    action = "added";
                }
                else
                {
                    const events::world::WorldGridInfo grid = requireGrid(reader);
                    index = grid.gridIndex;
                    if (remove)
                    {
                        events::world::RemoveWorldGridCommand command;
                        command.gridIndex = index;
                        const std::string refusal = events::EventDispatcher::instance().execute(command);
                        if (!refusal.empty())
                        {
                            return ToolResult::error(refusal);
                        }
                        action = "removed";
                    }
                    else
                    {
                        action = changeGrid(reader, grid) ? "changed" : "unchanged";
                    }
                }

                const std::string summary = "Grid " + std::to_string(index) + " " + action + ".";
                nlohmann::json out{
                    {"action", action},
                    {"grid", index},
                    {"grids", gridsJson()},
                    // Removing a grid renumbered entities too, and the scene file has copies of those.
                    {"next", action == "unchanged" ? nlohmann::json(nullptr)
                                                   : nlohmann::json(action == "removed" ? "Run scene_save."
                                                                                        : "Run world_save.")}
                };
                return reply(std::move(out), summary);
            };
            registry.add(std::move(tool));
        }
    }

    void registerWorldTools(ToolRegistry& registry, const ToolContext& context)
    {
        registerWorldGet(registry);
        registerWorldCreate(registry);
        registerWorldLoad(registry);
        registerWorldSave(registry);
        registerWorldClear(registry);
        registerWorldConvertToFlat(registry);
        registerWorldSetStreaming(registry);
        registerWorldSetGrid(registry);
        registerWorldSectorTools(registry, context);
    }
}
