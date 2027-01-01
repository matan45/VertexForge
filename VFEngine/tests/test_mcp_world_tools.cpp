#include <doctest.h>
#include <ostream> // doctest stringifies nlohmann::json through operator<<

#include "test_scene_stubs.hpp"
#include "test_world_service_fixture.hpp"

#include "dispatch/MainThreadQueue.hpp"
#include "protocol/ArgReader.hpp"
#include "protocol/ToolRegistry.hpp"
#include "tools/CoreTools.hpp"
#include "undo/EntityIdRemap.hpp"

#include "asset/AssetDatabase.hpp"
#include "data/UndoTypes.hpp"
#include "events/editor/UndoRedoEvents.hpp"
#include "events/scripting/ScriptingEvents.hpp"
#include "events/terrain/OceanEvents.hpp"
#include "events/terrain/TerrainEvents.hpp"
#include "events/world/HLODEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "impl/components/CameraComponentService.hpp"
#include "impl/editor/EditorModeServiceImpl.hpp"
#include "serialization/SceneSerialization.hpp"

#include <array>
#include <cstddef>
#include <fstream>
#include <future>
#include <set>

// VK-1845: the world tools over the REAL world, scene and editor-mode services (test_world_service_fixture). Only the
// terrain's tile size, the script build and the undo stack are fakes. Sectors are 100 m unless a test says otherwise,
// so an entity at (250, 0, 150) belongs to sector [2, 1].
namespace
{
    namespace fs = std::filesystem;
    using json = nlohmann::json;
    using services::EditorMode;

    bool contains(const std::string& text, const std::string& needle)
    {
        return text.find(needle) != std::string::npos;
    }

    bool anyContains(const json& lines, const std::string& needle)
    {
        for (const json& line : lines)
        {
            if (line.is_string() && contains(line.get<std::string>(), needle))
            {
                return true;
            }
        }
        return false;
    }

    uint32_t idOf(const services::EntityHandle& entity)
    {
        return static_cast<uint32_t>(entity.id);
    }

    void writeFile(const fs::path& path)
    {
        fs::create_directories(path.parent_path());
        std::ofstream(path) << "x";
    }

    struct WorldToolFixture : world_test::WorldServiceFixture
    {
        services::EditorModeServiceImpl mode;
        services::CameraComponentService cameras{sceneGraph};
        mcp::MainThreadQueue queue;
        mcp::ToolRegistry registry;
        std::vector<std::shared_ptr<services::IUndoableCommand>> undoStack;
        float terrainTileSize = 0.0f; // 0 = no terrain

        explicit WorldToolFixture(const char* directory) : WorldServiceFixture(directory), mode(sceneGraph)
        {
            mcp::undo::EntityIdRemap::instance().clear();
            asset::AssetDatabase::instance().clear(); // else a project of an earlier test chooses the assets folder
            test_scene_stubs::stubSceneLoadCommands();
            mode.registerEventHandlers(); // after the stubs: it answers GetCurrentScenePathQuery itself

            auto& d = events::EventDispatcher::instance();
            test_scene_stubs::stubCommand<events::scripting::StopScriptDebuggerCommand>();
            d.registerQueryHandler<events::scripting::IsScriptsCompiledQuery>(
                [](const events::scripting::IsScriptsCompiledQuery&) { return true; });
            d.registerQueryHandler<events::terrain::GetActiveTerrainTileSizeQuery>(
                [this](const events::terrain::GetActiveTerrainTileSizeQuery&) { return terrainTileSize; });
            d.registerCommandHandler<events::undoredo::PushUndoableCommand>(
                [this](const events::undoredo::PushUndoableCommand& command) { undoStack.push_back(command.command); });

            const mcp::tools::ToolContext context{queue};
            mcp::tools::registerWorldTools(registry, context);
            mcp::tools::registerSceneTools(registry, context);
            mcp::tools::registerPlayModeTools(registry, context);
            mcp::tools::registerEntityTools(registry, context);

            REQUIRE(persistence.newScene());
            undoStack.clear();
        }

        ~WorldToolFixture()
        {
            worldService.clearWorld();
            events::EventDispatcher::instance().clear(); // the handlers above capture this object
            undoStack.clear();
            mcp::undo::EntityIdRemap::instance().clear();
            asset::AssetDatabase::instance().clear();
        }

        // component_add {type:"Camera"} over the real camera service.
        void useCameras()
        {
            cameras.registerEventHandlers(events::EventDispatcher::instance());
            mcp::tools::registerComponentTools(registry, mcp::tools::ToolContext{queue});
        }

        std::shared_ptr<const mcp::ToolDef> tool(const std::string& name) const
        {
            std::shared_ptr<const mcp::ToolDef> def = registry.find(name);
            INFO("tool " << name);
            REQUIRE(def.get() != nullptr);
            return def;
        }

        json callOk(const std::string& name, const json& args = json::object())
        {
            const auto def = tool(name);
            REQUIRE(def->affinity == mcp::ThreadAffinity::Main);
            const mcp::ToolResult result = def->handler(args);
            INFO(name << " failed: " << result.text);
            REQUIRE_FALSE(result.isError);
            return result.structured;
        }

        // The failure of a call, whether reported in-band (isError) or thrown.
        std::string failure(const std::string& name, const json& args = json::object())
        {
            try
            {
                const mcp::ToolResult result = tool(name)->handler(args);
                return result.isError ? result.text : std::string("<no error>");
            }
            catch (const std::exception& e)
            {
                return e.what();
            }
        }

        // world_streaming_status blocks on runOnMain: play the editor's main thread, frames included.
        json waitForStreaming(int64_t waitMs)
        {
            const auto def = tool("world_streaming_status");
            REQUIRE(def->affinity == mcp::ThreadAffinity::Worker);
            auto future = std::async(std::launch::async, [def, waitMs]() { return def->handler({{"waitMs", waitMs}}); });
            while (future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
            {
                queue.drain(std::chrono::milliseconds(8));
                worldService.update();
            }
            const mcp::ToolResult result = future.get();
            INFO("world_streaming_status failed: " << result.text);
            REQUIRE_FALSE(result.isError);
            return result.structured;
        }

        json settle()
        {
            const json status = waitForStreaming(20000);
            INFO("status " << status.dump());
            REQUIRE(status.at("settled").get<bool>());
            return status;
        }

        // A world of 100 m sectors through the tool; the scene's roots join it. Returns its path.
        std::string createIsland()
        {
            return callOk("world_create", {{"name", "Island"}, {"sectorSize", 100}}).at("path").get<std::string>();
        }

        json grid(std::size_t index) { return callOk("world_get").at("grids").at(index); }

        // [isStatic, spatiallyLoaded, streamingGrid]
        json traits(uint32_t entity)
        {
            const json info = callOk("world_sector_get", {{"entity", entity}}).at("entity");
            return json::array({info.at("isStatic"), info.at("spatiallyLoaded"), info.at("streamingGrid")});
        }

        // Reads the scene from its file, as the next editor session does.
        void reloadScene()
        {
            callOk("scene_load", {{"path", "Level.vfScene"}});
            persistence.update();
        }

        // The files as they were before VK-1950: the scene file has a copy of every entity and names no open sector.
        void reloadOldScene()
        {
            callOk("scene_save", {{"path", "Level.vfScene"}});
            scene::Entity root = sceneGraph->GetRoot();
            root.getComponent<components::WorldSectorComponent>().openSectors.clear();
            REQUIRE(serialization::SceneSerialization::saveScene(*sceneGraph, (project / "Level.vfScene").string()));
            reloadScene();
        }

        // The uuids of the root entities in the scene file.
        std::vector<uint64_t> savedRoots()
        {
            std::ifstream file(project / "Level.vfScene");
            const json scene = json::parse(file);
            std::vector<uint64_t> uuids;
            for (const json& child : scene.at("root").value("children", json::array()))
            {
                uuids.push_back(child.at("uuid").get<uint64_t>());
            }
            return uuids;
        }

        void loadSector(int32_t x, int32_t z)
        {
            callOk("world_sector_load", {{"sector", {x, z}}});
            REQUIRE(updateUntil([this, x, z] { return sectorState(x, z) == "loaded"; }));
        }

        static uint32_t liveId(uint64_t uuid)
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            REQUIRE(entity != entt::null);
            return idOf(services::internal::toHandle(entity));
        }

        static float positionX(uint64_t uuid)
        {
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            REQUIRE(entity != entt::null);
            return scene::Entity(entity).getComponent<components::TransformComponent>().position.x;
        }

        std::string sectorState(int32_t x, int32_t z)
        {
            return callOk("world_sector_get", {{"sector", {x, z}}}).at("state").get<std::string>();
        }

        world::SectorStreamingConfig persisted()
        {
            return events::EventDispatcher::instance().query(events::world::GetPersistedStreamingConfigQuery{});
        }

        void stop()
        {
            mode.setMode(EditorMode::Edit);
            persistence.update();
        }
    };
}

TEST_CASE("mcp world tools: the group registers 14 tools with their hints")
{
    mcp::MainThreadQueue queue;
    mcp::ToolRegistry registry;
    mcp::tools::registerWorldTools(registry, mcp::tools::ToolContext{queue});
    CHECK(registry.size() == 14);

    const std::set<std::string> readOnly{"world_get", "world_sector_get", "world_streaming_status"};
    const std::set<std::string> destructive{"world_clear", "world_convert_to_flat", "world_set_grid",
                                            "world_sector_unload"};
    for (const char* name : {"world_get", "world_create", "world_load", "world_save", "world_clear",
                             "world_convert_to_flat", "world_set_streaming", "world_set_grid", "world_sector_get",
                             "world_sector_load", "world_sector_unload", "world_streaming_control",
                             "world_streaming_status", "entity_set_streaming"})
    {
        CAPTURE(name);
        const auto def = registry.find(name);
        REQUIRE(def.get() != nullptr);
        CHECK(def->readOnly == readOnly.contains(name));
        CHECK(def->destructive == destructive.contains(name));
        CHECK((def->affinity == mcp::ThreadAffinity::Worker) == (std::string(name) == "world_streaming_status"));
        CHECK_FALSE(def->inputSchema.at("additionalProperties").get<bool>());
    }
}

TEST_CASE("mcp world tools: world_create uses the wizard's defaults and its own folder")
{
    WorldToolFixture f("VertexForge_McpWorld_Create");
    f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    const auto camera = f.createEntity("Camera", glm::vec3(0.0f));
    scene::Entity(services::internal::fromHandle(camera)).addComponent<components::CameraComponent>();

    const json created = f.callOk("world_create", {{"name", "Island"}});
    CHECK(created.at("path") == "worlds/Island/Island.vfworld");
    CHECK(fs::is_regular_file(f.project / "worlds" / "Island" / "Island.vfworld"));
    CHECK(created.at("sectorSize") == 128);
    CHECK(created.at("tilesPerSector") == 4);
    CHECK_FALSE(created.at("alignedToTerrain").get<bool>());
    CHECK(created.at("extentMetres") == 4194176); // 32767 sectors of 128 m
    CHECK(created.at("sectors") == 1);
    CHECK(created.at("entitiesAssigned") == 1);
    CHECK(created.at("alwaysLoaded") == 1); // the camera
    CHECK(anyContains(created.at("warnings"), "no file yet"));

    // The scene names the world relative to the project, so it still opens elsewhere.
    const auto& root = f.sceneGraph->GetRoot();
    REQUIRE(root.hasComponent<components::WorldSectorComponent>());
    CHECK(fs::path(root.getComponent<components::WorldSectorComponent>().worldFilePath).generic_string() ==
          "worlds/Island/Island.vfworld");

    const json world = f.callOk("world_get");
    CHECK(world.at("worldMode").get<bool>());
    CHECK(world.at("world").at("name") == "Island");
    CHECK(world.at("world").at("path") == "worlds/Island/Island.vfworld");
    CHECK(world.at("world").at("unsaved").at("sectors") == 0);
    CHECK(world.at("world").at("saveBlocked").is_null());
    REQUIRE(world.at("grids").size() == 1);
    const json& grid = world.at("grids").at(0);
    CHECK(grid.at("name") == "Default");
    CHECK(grid.at("sectors") == json({{"total", 1}, {"loaded", 1}}));
    CHECK(grid.at("streaming").at("loadRadius") == 4);
    CHECK(grid.at("streaming").at("prefetchRadius") == 0); // saved as "same as loadRadius"
    CHECK(grid.at("streaming").at("lookaheadSeconds") == 1);
    CHECK(grid.at("streaming").at("burstFrames") == 30);
    CHECK(grid.at("sessionOverride").is_null());
    CHECK(grid.at("effective").at("prefetchRadius") == 4);
    CHECK(grid.at("effective").at("unloadRadius") == 5);
    CHECK_FALSE(world.contains("ranges"));
    CHECK(f.callOk("world_get", {{"ranges", true}}).at("ranges").contains("loadRadius"));
}

TEST_CASE("mcp world tools: world_create aligns the sectors to the terrain's tiles")
{
    WorldToolFixture f("VertexForge_McpWorld_Align");
    f.terrainTileSize = 32.0f;

    SUBCASE("the size follows from the tiles")
    {
        const json created = f.callOk("world_create", {{"name", "Island"}, {"tilesPerSector", 8}});
        CHECK(created.at("sectorSize") == 256);
        CHECK(created.at("alignedToTerrain").get<bool>());
    }
    SUBCASE("a size that fits is accepted")
    {
        CHECK(f.callOk("world_create", {{"name", "Island"}, {"sectorSize", 128}}).at("alignedToTerrain").get<bool>());
    }
    SUBCASE("alignToTerrain:false takes any size")
    {
        const json created =
            f.callOk("world_create", {{"name", "Island"}, {"sectorSize", 100}, {"alignToTerrain", false}});
        CHECK(created.at("sectorSize") == 100);
        CHECK_FALSE(created.at("alignedToTerrain").get<bool>());
    }
}

TEST_CASE("mcp world tools: world_create refuses what it cannot do and leaves nothing behind")
{
    WorldToolFixture f("VertexForge_McpWorld_Refuse");
    const std::string scene = (f.project / "Flat.vfScene").string();
    REQUIRE(f.persistence.saveScene(scene));
    f.writeOtherWorld(); // Other.vfworld in the project folder
    writeFile(f.project / "Used" / "sectors" / "a.vfsector");

    const auto refused = [&f](const json& extra = json::object()) // {} would be null, which update() refuses
    {
        json args{{"name", "Island"}};
        args.update(extra);
        const std::string text = f.failure("world_create", args);
        CHECK_FALSE(f.worldService.isWorldMode());
        CHECK_FALSE(fs::exists(f.project / "worlds"));
        return text;
    };

    CHECK(contains(refused({{"name", "  "}}), "'name' must not be empty"));
    CHECK(contains(refused({{"path", "../x.vfworld"}}), "'path'"));
    CHECK(contains(refused({{"path", "Island.txt"}}), "'path'"));
    CHECK(contains(refused({{"path", "Other.vfworld"}}), "already exists"));
    CHECK(contains(refused({{"path", "New.vfworld"}}), "already holds the world 'Other.vfworld'"));
    CHECK(contains(refused({{"path", "Used/New.vfworld"}}), "already holds the sector files"));
    CHECK(contains(refused({{"loadRadius", 4}, {"unloadRadius", 3}}), "unloadRadius 3 must be above 4"));
    CHECK(contains(refused({{"sectorSize", 4}}), "sectorSize"));
    CHECK(contains(refused({{"colour", "red"}}), "colour"));

    f.terrainTileSize = 32.0f;
    CHECK(contains(refused({{"sectorSize", 100}}), "does not fit the terrain"));
    f.terrainTileSize = 0.0f;

    REQUIRE(f.persistence.loadScene(scene)); // finishes in update()
    CHECK(contains(refused(), "scene load"));
    f.persistence.update();

    f.mode.setMode(EditorMode::Play);
    CHECK(contains(refused(), "Play mode"));
    f.stop();

    // A cancelled bake runs on without a world until its last cells are done.
    const auto setBaking = [](bool running)
    {
        events::EventDispatcher::instance().registerQueryHandler<events::world::hlod::GetHLODBakeProgressQuery>(
            [running](const events::world::hlod::GetHLODBakeProgressQuery&)
            {
                events::world::hlod::HLODBakeProgress progress;
                progress.running = running;
                return progress;
            });
    };
    setBaking(true);
    CHECK(contains(refused(), "HLOD bake"));
    setBaking(false);

    const std::string island = f.createIsland();
    const std::string open = f.failure("world_create", {{"name", "Second"}});
    CHECK(contains(open, "World '" + island + "' is open"));
    CHECK(contains(open, "world_clear"));
    CHECK(contains(open, "world_convert_to_flat"));
    CHECK_FALSE(fs::exists(f.project / "worlds" / "Second"));
}

TEST_CASE("mcp world tools: build a world, save it, reload the scene and stream it around a test centre")
{
    WorldToolFixture f("VertexForge_McpWorld_Acceptance");
    const world::SectorCoord sector(2, 1);
    const std::string path = f.createIsland();
    f.callOk("entity_create", {{"name", "Tower"}, {"position", {250, 0, 150}}});

    // Whoever hears of the save finds both files written.
    auto& dispatcher = events::EventDispatcher::instance();
    std::size_t savedWithTheScene = 0;
    const auto token = dispatcher.subscribe<events::scene::SceneSavedNotification>(
        [&f, &savedWithTheScene, sector](const events::scene::SceneSavedNotification&)
        { savedWithTheScene = f.savedUUIDs(sector).size(); });
    const json saved = f.callOk("scene_save", {{"path", "Level.vfScene"}});
    dispatcher.unsubscribe(token);
    CHECK(savedWithTheScene == 1);
    CHECK(saved.at("world") == json({{"path", path}, {"sectorsWritten", 1}}));

    const json found = f.callOk("world_sector_get", {{"position", {250, 150}}});
    CHECK(found.at("sector") == json({2, 1}));
    CHECK(found.at("state") == "loaded");
    CHECK(found.at("bounds") == json({{"min", {200, 100}}, {"max", {300, 200}}}));
    CHECK(found.at("hasFile").get<bool>());
    REQUIRE(found.at("entities").size() == 1);
    CHECK(found.at("entities").at(0).at("name") == "Tower");
    const std::string uuidText = found.at("entities").at(0).at("uuid").get<std::string>();
    const uint64_t uuid = std::stoull(uuidText);
    CHECK(f.alive(uuid));

    f.callOk("scene_load", {{"path", "Level.vfScene"}});
    f.persistence.update();
    const json reloaded = f.callOk("world_get");
    CHECK(reloaded.at("worldMode").get<bool>());
    CHECK(reloaded.at("world").at("path") == path);

    // Nothing streams in Edit mode, so a centre would look like a hang.
    CHECK(contains(f.failure("world_streaming_control", {{"centre", {2000, 2000}}}), "Nothing streams"));

    f.callOk("play_start");
    json status = f.settle(); // no camera entity: the last camera position, the origin
    CHECK(status.at("centreSource") == "camera");
    CHECK(f.sectorState(2, 1) == "loaded");
    CHECK(f.alive(uuid));

    status = f.callOk("world_streaming_control", {{"centre", {2000, 2000}}});
    CHECK_FALSE(status.at("settled").get<bool>());
    status = f.settle();
    CHECK(status.at("centreSource") == "test");
    CHECK(status.at("centre") == json({2000, 0, 2000}));
    CHECK(f.sectorState(2, 1) == "unloaded");
    CHECK_FALSE(f.alive(uuid));

    f.callOk("world_streaming_control", {{"centre", nullptr}});
    status = f.settle();
    CHECK(status.at("centreSource") == "camera");
    CHECK(f.sectorState(2, 1) == "loaded");
    CHECK(f.alive(uuid));
    CHECK(f.callOk("world_sector_get", {{"sector", {2, 1}}}).at("entities").at(0).at("uuid") == uuidText);
    f.stop();
}

TEST_CASE("mcp world tools: scene_save writes the world only when asked, and says when it did not")
{
    WorldToolFixture f("VertexForge_McpWorld_SceneSave");
    CHECK(f.callOk("scene_save", {{"path", "Level.vfScene"}}).at("world").is_null()); // an ordinary scene

    f.createIsland();
    const auto tower = f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    f.updateFrames(1);
    const json skipped = f.callOk("scene_save", {{"saveWorld", false}});
    CHECK(skipped.at("world").is_null());
    CHECK(anyContains(skipped.at("warnings"), "scene_save without saveWorld:false"));

    const json saved = f.callOk("scene_save");
    CHECK(saved.at("world").at("sectorsWritten") == 1);
    CHECK(f.savedUUIDs(world::SectorCoord(2, 1)) == std::vector<uint64_t>{f.uuidOf(tower)});
    CHECK(f.callOk("scene_save").at("world").at("sectorsWritten") == 0);
}

TEST_CASE("mcp world tools: streaming settings and grids survive world_save and world_load, a session does not")
{
    WorldToolFixture f("VertexForge_McpWorld_Persist");
    const std::string path = f.createIsland();

    const json changed = f.callOk("world_set_streaming", {{"config", {{"loadRadius", 6}, {"unloadRadius", 8}}}});
    CHECK(changed.at("changed").get<bool>());
    CHECK(changed.at("changes").size() == 2);
    CHECK(changed.at("streaming").at("loadRadius") == 6);
    CHECK(changed.at("streaming").at("prefetchRadius") == 0);
    CHECK(anyContains(changed.at("notes"), "world_save"));

    const json added = f.callOk("world_set_grid", {{"name", "Clutter"}, {"sectorSize", 32}});
    CHECK(added.at("action") == "added");
    CHECK(added.at("grid") == 1);

    const json session =
        f.callOk("world_set_streaming", {{"scope", "session"}, {"config", {{"loadRadius", 2}}}});
    CHECK(session.at("sessionOverride").at("loadRadius") == 2);
    CHECK(session.at("effective").at("loadRadius") == 2);
    CHECK(session.at("effective").at("prefetchRadius") == 2); // no read-ahead stays no read-ahead
    CHECK(session.at("streaming").at("loadRadius") == 6);

    CHECK(f.callOk("world_get").at("world").at("unsaved").at("settings").get<bool>());
    f.callOk("world_save");
    CHECK_FALSE(f.callOk("world_get").at("world").at("unsaved").at("settings").get<bool>());

    f.callOk("world_clear");
    const json loaded = f.callOk("world_load", {{"path", path}});
    CHECK(loaded.at("name") == "Island");
    REQUIRE(loaded.at("grids").size() == 2);
    CHECK(f.grid(0).at("streaming").at("loadRadius") == 6);
    CHECK(f.grid(0).at("streaming").at("unloadRadius") == 8);
    CHECK(f.grid(0).at("sessionOverride").is_null());
    CHECK(f.grid(1).at("name") == "Clutter");
    CHECK(f.grid(1).at("sectorSize") == 32);
    CHECK_FALSE(f.grid(1).at("drivesWorldSystems").get<bool>());
}

TEST_CASE("mcp world tools: world_set_streaming takes back what world_get reports and refuses bad patches whole")
{
    WorldToolFixture f("VertexForge_McpWorld_Streaming");
    CHECK(contains(f.failure("world_set_streaming", {{"clearSession", true}}), "No world is open"));
    f.createIsland();

    const json reported = f.grid(0).at("streaming");
    for (const char* scope : {"world", "session"})
    {
        const json same = f.callOk("world_set_streaming", {{"scope", scope}, {"config", reported}});
        CHECK_FALSE(same.at("changed").get<bool>());
        CHECK(same.at("sessionOverride").is_null());
    }

    CHECK(contains(f.failure("world_set_streaming"), "'config'"));
    CHECK(contains(f.failure("world_set_streaming", {{"config", {{"loadRadius", 3}, {"radius", 3}}}}), "radius"));
    CHECK(contains(f.failure("world_set_streaming", {{"config", {{"loadRadius", 0}}}}), "loadRadius"));
    CHECK(contains(f.failure("world_set_streaming", {{"config", {{"maxLoadsPerFrame", 9}, {"unloadRadius", 4}}}}),
                   "unloadRadius 4 must be above 4"));
    CHECK(contains(f.failure("world_set_streaming", {{"scope", "session"}, {"clearSession", true}}), "clearSession"));
    CHECK(contains(f.failure("world_set_streaming",
                             {{"scope", "session"}, {"config", {{"maxTerrainLoadsPerFrame", 9}}}}),
                   "maxTerrainLoadsPerFrame"));
    CHECK(f.grid(0).at("streaming") == reported);

    f.callOk("world_set_streaming", {{"config", {{"maxPrefetchMB", 256}}}});
    CHECK(f.persisted().maxPrefetchBytes == 268435456ull);

    f.callOk("world_save");
    f.mode.setMode(EditorMode::Play);
    CHECK(contains(f.failure("world_set_streaming", {{"config", {{"loadRadius", 3}}}}), "scope:\"session\""));
    CHECK(f.callOk("world_set_streaming", {{"scope", "session"}, {"config", {{"loadRadius", 3}}}})
              .at("effective").at("loadRadius") == 3);
    const json cleared = f.callOk("world_set_streaming", {{"clearSession", true}});
    CHECK(cleared.at("changed").get<bool>());
    CHECK(cleared.at("sessionOverride").is_null());
    CHECK(cleared.at("effective").at("loadRadius") == 4);
    CHECK_FALSE(f.callOk("world_set_streaming", {{"clearSession", true}}).at("changed").get<bool>());
    f.stop();
}

TEST_CASE("mcp world tools: a grid the world does not have is an error that names the grids")
{
    WorldToolFixture f("VertexForge_McpWorld_BadGrid");
    f.createIsland();
    const auto tower = f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));

    const std::array<std::pair<const char*, json>, 6> calls{{
        {"world_set_streaming", {{"grid", 3}, {"config", {{"loadRadius", 3}}}}},
        {"world_set_grid", {{"grid", 3}, {"name", "X"}}},
        {"world_sector_get", {{"grid", 3}}},
        {"world_sector_load", {{"grid", 3}, {"sector", {2, 1}}}},
        {"world_sector_unload", {{"grid", 3}, {"sector", {2, 1}}}},
        {"world_set_grid", {{"grid", 3}, {"remove", true}}}
    }};
    for (const auto& [name, args] : calls)
    {
        CAPTURE(name);
        CHECK(contains(f.failure(name, args), "grid 3 does not exist; the world has 0 'Default'"));
    }
    CHECK(contains(f.failure("entity_set_streaming", {{"entity", idOf(tower)}, {"streamingGrid", 3}}), "no grid 3"));
}

TEST_CASE("mcp world tools: world_set_grid renames, resizes and removes a grid")
{
    WorldToolFixture f("VertexForge_McpWorld_Grid");
    f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    f.createIsland();

    CHECK(contains(f.failure("world_set_grid", {{"name", "Clutter"}}), "'sectorSize'"));
    CHECK(contains(f.failure("world_set_grid", {{"grid", 0}, {"loadRadius", 3}}), "world_set_streaming"));
    CHECK(contains(f.failure("world_set_grid", {{"grid", 0}, {"remove", true}}), "Default grid cannot be removed"));
    CHECK(contains(f.failure("world_set_grid", {{"grid", 0}, {"sectorSize", 200}}), "World Sectors window"));

    f.callOk("world_set_grid", {{"name", "Clutter"}, {"sectorSize", 32}, {"loadRadius", 2}});
    CHECK(f.grid(1).at("streaming").at("loadRadius") == 2);
    CHECK(f.grid(1).at("streaming").at("unloadRadius") == 3);

    CHECK(f.callOk("world_set_grid", {{"grid", 1}, {"name", "Props"}, {"sectorSize", 50}}).at("action") == "changed");
    CHECK(f.grid(1).at("name") == "Props");
    CHECK(f.grid(1).at("sectorSize") == 50);
    CHECK(f.callOk("world_set_grid", {{"grid", 1}, {"name", "Props"}}).at("action") == "unchanged");

    const json removed = f.callOk("world_set_grid", {{"grid", 1}, {"remove", true}});
    CHECK(removed.at("action") == "removed");
    CHECK(removed.at("grids").size() == 1);
}

TEST_CASE("mcp world tools: world_set_grid resizes a grid whose sectors have no files yet (VK-1946)")
{
    WorldToolFixture f("VertexForge_McpWorld_GridResize");
    f.createIsland();
    f.callOk("world_set_grid", {{"name", "Clutter"}, {"sectorSize", 50}});
    const uint32_t bush = idOf(f.createEntity("Bush", glm::vec3(60.0f, 0.0f, 60.0f)));
    f.callOk("entity_set_streaming", {{"entity", bush}, {"streamingGrid", 1}});
    f.updateFrames(1);
    REQUIRE(f.grid(1).at("sectors").at("total") == 1);

    CHECK(f.callOk("world_set_grid", {{"grid", 1}, {"sectorSize", 25}}).at("action") == "changed");
    CHECK(f.callOk("world_sector_get", {{"entity", bush}}).at("sector") == json({2, 2}));

    f.callOk("world_save");
    CHECK(contains(f.failure("world_set_grid", {{"grid", 1}, {"sectorSize", 50}}), "1 sector file, cut to the old size"));
}

TEST_CASE("mcp world tools: world_sector_get lists, filters and finds by entity")
{
    WorldToolFixture f("VertexForge_McpWorld_SectorGet");
    CHECK(contains(f.failure("world_sector_get"), "No world is open"));
    f.createEntity("Far", glm::vec3(350.0f, 0.0f, 50.0f));
    const auto tower = f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    const auto roof = f.createEntity("Roof", glm::vec3(0.0f, 10.0f, 0.0f), tower);
    f.createEntity("Near", glm::vec3(250.0f, 0.0f, 50.0f));
    f.createIsland();

    const json all = f.callOk("world_sector_get");
    CHECK(all.at("total") == 3);
    REQUIRE(all.at("sectors").size() == 3); // by z, then x
    CHECK(all.at("sectors").at(0).at("sector") == json({2, 0}));
    CHECK(all.at("sectors").at(1).at("sector") == json({3, 0}));
    CHECK(all.at("sectors").at(2).at("sector") == json({2, 1}));

    const json page = f.callOk("world_sector_get", {{"offset", 1}, {"limit", 1}});
    CHECK(page.at("matched") == 3);
    REQUIRE(page.at("sectors").size() == 1);
    CHECK(page.at("sectors").at(0).at("sector") == json({3, 0}));

    f.callOk("world_sector_unload", {{"sector", {3, 0}}});
    CHECK(f.callOk("world_sector_get", {{"state", "loaded"}}).at("matched") == 2);
    const json unloaded = f.callOk("world_sector_get", {{"state", "unloaded"}});
    REQUIRE(unloaded.at("sectors").size() == 1);
    CHECK(unloaded.at("sectors").at(0).at("entityCount") == 1); // from the file
    CHECK(f.callOk("world_sector_get", {{"sector", {3, 0}}}).at("entities").empty());

    // A child streams with its root.
    const json byChild = f.callOk("world_sector_get", {{"entity", idOf(roof)}});
    CHECK(byChild.at("sector") == json({2, 1}));
    CHECK(byChild.at("entity").at("membership") == "sector");
    CHECK(byChild.at("entity").at("root") == idOf(tower));
    CHECK(anyContains(byChild.at("notes"), "streams with its root"));

    const json ground = f.callOk("world_sector_get", {{"position", {-150, 20}}});
    CHECK_FALSE(ground.at("exists").get<bool>());
    CHECK(ground.at("sector") == json({-2, 0}));
    CHECK(ground.at("bounds") == json({{"min", {-200, 0}}, {"max", {-100, 100}}}));

    CHECK(contains(f.failure("world_sector_get", {{"sector", {2, 1}}, {"position", {0, 0}}}), "not both"));
    CHECK(contains(f.failure("world_sector_get", {{"sector", {2, 1}}, {"state", "dirty"}}), "'state'"));
    CHECK(contains(f.failure("world_sector_get", {{"entity", idOf(tower)}, {"grid", 0}}), "'entity' alone"));
    CHECK(contains(f.failure("world_sector_get", {{"sector", {2.5, 1}}}), "'sector'"));
}

TEST_CASE("mcp world tools: world_sector_unload protects unsaved edits, and world_sector_load brings a sector back")
{
    WorldToolFixture f("VertexForge_McpWorld_Unload");
    const auto tower = f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    const uint64_t uuid = f.uuidOf(tower);
    f.createIsland();
    const json args{{"sector", {2, 1}}};

    f.moveTo(tower, glm::vec3(260.0f, 0.0f, 150.0f));
    CHECK(contains(f.failure("world_sector_unload", args), "unsaved edits"));
    CHECK(f.alive(uuid));
    CHECK(f.sectorState(2, 1) == "loaded");

    json discard = args;
    discard["discardChanges"] = true;
    const json unloaded = f.callOk("world_sector_unload", discard);
    CHECK(unloaded.at("unloaded").get<bool>());
    CHECK(unloaded.at("state") == "unloaded");
    CHECK(unloaded.at("entitiesKept") == 0);
    CHECK(anyContains(unloaded.at("notes"), "lost"));
    REQUIRE(f.updateUntil([uuid] { return !WorldToolFixture::alive(uuid); }));
    CHECK_FALSE(f.callOk("world_sector_unload", args).at("unloaded").get<bool>());

    // The lost edit must not block the next save.
    CHECK(f.callOk("world_get").at("world").at("unsaved").at("sectors") == 0);
    CHECK(f.callOk("world_save").at("sectorsWritten") == 0);

    CHECK(f.callOk("world_sector_load", args).at("started").get<bool>());
    REQUIRE(f.updateUntil([&f] { return f.sectorState(2, 1) == "loaded"; }));
    CHECK(f.alive(uuid));
    CHECK_FALSE(f.callOk("world_sector_load", args).at("started").get<bool>());
    CHECK(contains(f.failure("world_sector_load", {{"sector", {9, 9}}}), "has no file"));
    CHECK(contains(f.failure("world_sector_load"), "'sector'"));

    // Play has nothing to lose. A dynamic entity stays alive.
    f.callOk("entity_set_streaming",
             {{"entity", idOf(services::internal::toHandle(scene::EntityRegistry::findByUUID(uuid)))},
              {"isStatic", false}});
    f.callOk("world_save");
    f.mode.setMode(EditorMode::Play);
    f.settle();
    const json inPlay = f.callOk("world_sector_unload", args);
    CHECK(inPlay.at("unloaded").get<bool>());
    CHECK(inPlay.at("entitiesKept") == 1);
    CHECK(anyContains(inPlay.at("notes"), "The streamer runs"));
    CHECK(f.alive(uuid));
    f.stop();
}

TEST_CASE("mcp world tools: world_sector_unload gives the engine's reason when an entity changed its sector")
{
    WorldToolFixture f("VertexForge_McpWorld_UnloadMoved");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createEntity("Hut", glm::vec3(310.0f, 0.0f, 10.0f));
    f.createIsland();
    f.callOk("world_save");
    f.callOk("entity_set_transform", {{"entity", f.liveId(tower)}, {"position", {350, 0, 50}}});
    f.updateFrames(2);

    // Its old file still has it, and the file of its new sector does not have it yet.
    for (const bool discard : {false, true})
    {
        CAPTURE(discard);
        const std::string left =
            f.failure("world_sector_unload", {{"sector", {2, 1}}, {"discardChanges", discard}});
        CHECK(contains(left, "Sector [2, 1] cannot be unloaded"));
        CHECK(contains(left, "entity 'Tower' left this sector"));
        CHECK(contains(left, "scene_save"));
        const std::string came =
            f.failure("world_sector_unload", {{"sector", {3, 0}}, {"discardChanges", discard}});
        CHECK(contains(came, "Sector [3, 0] cannot be unloaded"));
        CHECK(contains(came, "entity 'Tower' came here from sector"));
    }
    CHECK(f.alive(tower));
    CHECK(f.sectorState(2, 1) == "loaded");
    CHECK(f.sectorState(3, 0) == "loaded");

    f.callOk("scene_save", {{"path", "Level.vfScene"}});
    CHECK(f.callOk("world_sector_unload", {{"sector", {2, 1}}}).at("unloaded").get<bool>());
    CHECK(f.callOk("world_sector_unload", {{"sector", {3, 0}}}).at("unloaded").get<bool>());
    f.settle();
    CHECK_FALSE(f.alive(tower));
    f.loadSector(3, 0);
    CHECK(f.positionX(tower) == 350.0f);
}

TEST_CASE("mcp world tools: a sector that was read only in part says why it cannot be saved and how to repair it")
{
    WorldToolFixture f("VertexForge_McpWorld_Incomplete");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    const uint64_t rock = f.uuidOf(f.createEntity("Rock", glm::vec3(210.0f, 0.0f, 110.0f)));
    f.createIsland();
    const json save{{"path", "Level.vfScene"}};
    f.callOk("scene_save", save);
    const json args{{"sector", {2, 1}}};
    CHECK_FALSE(f.callOk("world_sector_get", args).at("incomplete").get<bool>());
    f.callOk("world_sector_unload", args);
    f.settle();

    // The deserializer throws at this name.
    const std::string file = f.worldService.getSectorManager().getSector(world::SectorCoord(2, 1))->filePath;
    std::vector<json> healthy;
    REQUIRE(world::WorldSectorSerialization::loadSector(file, healthy));
    REQUIRE(healthy.size() == 2);
    std::vector<json> broken = healthy;
    for (json& entity : broken)
    {
        if (entity.at("uuid").get<uint64_t>() == tower)
        {
            entity["name"] = 5;
        }
    }
    REQUIRE(world::WorldSectorSerialization::saveSectorFromEntityData(world::SectorCoord(2, 1), broken, {}, file));
    f.loadSector(2, 1);
    CHECK_FALSE(f.alive(tower));

    const json sector = f.callOk("world_sector_get", args);
    CHECK(sector.at("incomplete").get<bool>());
    CHECK_FALSE(sector.at("failed").get<bool>());
    CHECK(anyContains(sector.at("notes"), "cannot be saved"));
    CHECK(anyContains(sector.at("notes"), "logs_read names it"));
    CHECK(f.callOk("world_sector_get").at("sectors").at(0).at("incomplete").get<bool>());

    f.callOk("scene_save", save); // nothing was edited
    f.callOk("entity_set_transform", {{"entity", f.liveId(rock)}, {"position", {220, 0, 110}}});
    const std::string notSaved = f.failure("scene_save", save);
    CHECK(contains(notSaved, "the save did not finish. The save failed: ")); // the scene file is written and has the rock
    CHECK(contains(notSaved, "could not be read and a save would drop it: [2, 1]. Repair the file"));
    CHECK(contains(notSaved, "world_sector_unload {discardChanges:true}"));

    const std::string kept = f.failure("world_sector_unload", args);
    CHECK(contains(kept, "cannot be saved"));
    CHECK_FALSE(contains(kept, "scene_save")); // it would fail
    CHECK(f.alive(rock));

    // The way out that the texts name.
    REQUIRE(world::WorldSectorSerialization::saveSectorFromEntityData(world::SectorCoord(2, 1), healthy, {}, file));
    json discard = args;
    discard["discardChanges"] = true;
    CHECK(f.callOk("world_sector_unload", discard).at("unloaded").get<bool>());
    f.settle();
    f.loadSector(2, 1);
    CHECK(f.alive(tower));
    CHECK(f.positionX(rock) == 210.0f);
    CHECK_FALSE(f.callOk("world_sector_get", args).at("incomplete").get<bool>());
    f.callOk("entity_set_transform", {{"entity", f.liveId(rock)}, {"position", {220, 0, 110}}});
    CHECK(f.callOk("scene_save", save).at("world").at("sectorsWritten") == 1);
}

TEST_CASE("mcp world tools: world_clear asks about unsaved edits and keeps what is in memory")
{
    WorldToolFixture f("VertexForge_McpWorld_Clear");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    const std::string path = f.createIsland();
    const uint64_t hut = f.uuidOf(f.createEntity("Hut", glm::vec3(50.0f, 0.0f, 50.0f)));

    const std::string refusal = f.failure("world_clear");
    CHECK(contains(refusal, "World NOT closed"));
    CHECK(contains(refusal, "1 entity without a sector yet"));
    CHECK(contains(refusal, "unsaved:\"save\""));
    CHECK(f.worldService.isWorldMode());

    const json discarded = f.callOk("world_clear", {{"unsaved", "discard"}});
    CHECK(discarded.at("path") == path);
    CHECK_FALSE(discarded.at("saved").get<bool>());
    CHECK(discarded.at("entitiesKept") == 2);
    CHECK(discarded.at("entitiesLeftInFiles") == 0);
    CHECK_FALSE(f.worldService.isWorldMode());
    CHECK(f.alive(tower));
    CHECK(f.alive(hut));
    CHECK(fs::is_regular_file(f.project / path));
    CHECK(contains(f.failure("world_clear"), "No world is open"));

    // Opened again, the files still hold only the tower. Both entities of the scene join their sectors.
    const json opened = f.callOk("world_load", {{"path", path}});
    CHECK(opened.at("waitingEntities") == 2);
    CHECK(f.callOk("world_sector_get").at("total") == 1);
    REQUIRE(f.updateUntil([&] { return f.assigned(tower) && f.assigned(hut); }));
    CHECK(f.sectorState(2, 1) == "loaded");

    f.createEntity("Shed", glm::vec3(350.0f, 0.0f, 50.0f));
    const json saved = f.callOk("world_clear", {{"unsaved", "save"}});
    CHECK(saved.at("saved").get<bool>());
    CHECK(saved.at("entitiesKept") == 3);
    CHECK(saved.at("warnings").empty());
    world::WorldDefinition definition;
    REQUIRE(world::WorldDefinitionSerialization::load((f.project / path).string(), definition));
    CHECK(definition.primaryGrid().sectorFilePaths.contains(world::SectorCoord(0, 0)));
    CHECK(definition.primaryGrid().sectorFilePaths.contains(world::SectorCoord(3, 0)));
}

TEST_CASE("mcp world tools: world_load asks before the scene's entities join another world")
{
    WorldToolFixture f("VertexForge_McpWorld_Join");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland();
    f.writeOtherWorld(); // Other.vfworld
    f.callOk("world_clear");

    const std::string refusal = f.failure("world_load", {{"path", "Other.vfworld"}});
    CHECK(contains(refusal, "World NOT opened: 1 entity of the scene"));
    CHECK(contains(refusal, "sceneEntities:\"join\""));
    CHECK_FALSE(f.worldService.isWorldMode());
    CHECK(f.alive(tower));

    const json opened = f.callOk("world_load", {{"path", "Other.vfworld"}, {"sceneEntities", "join"}});
    CHECK(opened.at("waitingEntities") == 1);
    REQUIRE(f.updateUntil([&] { return f.assigned(tower); }));
}

TEST_CASE("mcp world tools: world_create asks before it takes over the entities of a closed world")
{
    WorldToolFixture f("VertexForge_McpWorld_CreateAfterClose");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland(); // an ordinary scene needs no question
    f.callOk("world_clear");

    json args{{"name", "Second"}, {"sectorSize", 100}};
    const std::string refusal = f.failure("world_create", args);
    CHECK(contains(refusal, "World NOT created: the scene still has entities of the world 'worlds/Island/Island.vfworld'"));
    CHECK(contains(refusal, "sceneEntities:\"join\""));
    CHECK_FALSE(f.worldService.isWorldMode());
    CHECK_FALSE(fs::exists(f.project / "worlds" / "Second"));

    args["sceneEntities"] = "join";
    CHECK(f.callOk("world_create", args).at("entitiesAssigned") == 1);
    CHECK(f.assigned(tower));
}

TEST_CASE("mcp world tools: world_clear counts what stays in the files, and scene_save keeps the world closed")
{
    WorldToolFixture f("VertexForge_McpWorld_ClearFiles");
    const auto tower = f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    const uint64_t uuid = f.uuidOf(tower);
    f.callOk("world_create", {{"name", "Level"}, {"path", "Level.vfworld"}, {"sectorSize", 100}});
    f.callOk("scene_save", {{"path", "Level.vfScene"}});
    f.callOk("world_sector_unload", {{"sector", {2, 1}}});
    REQUIRE(f.updateUntil([uuid] { return !WorldToolFixture::alive(uuid); }));

    const json closed = f.callOk("world_clear");
    CHECK(closed.at("entitiesKept") == 0);
    CHECK(closed.at("entitiesLeftInFiles") == 1);
    CHECK(anyContains(closed.at("warnings"), "1 entity is only in the .vfsector files"));
    CHECK(contains(closed.at("next").get<std::string>(), "scene_save"));

    // VK-1947: although the world file lies beside the scene file and has its name.
    f.callOk("scene_save");
    f.reloadScene();
    CHECK_FALSE(f.worldService.isWorldMode());
}

TEST_CASE("mcp world tools: world_convert_to_flat brings every entity back and keeps an older backup")
{
    WorldToolFixture f("VertexForge_McpWorld_Flat");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    const uint64_t hut = f.uuidOf(f.createEntity("Hut", glm::vec3(50.0f, 0.0f, 50.0f)));
    const fs::path world = f.project / f.createIsland();
    f.callOk("world_sector_unload", {{"sector", {2, 1}}});
    REQUIRE(f.updateUntil([tower] { return !WorldToolFixture::alive(tower); }));
    f.updateFrames(3);

    const fs::path oldBackup = world.parent_path() / "sectors.bak" / "old.txt";
    writeFile(oldBackup);
    const std::string refusal = f.failure("world_convert_to_flat");
    CHECK(contains(refusal, "worlds/Island/sectors.bak"));
    CHECK(contains(refusal, "replaceBackup:true"));
    CHECK(fs::exists(oldBackup));
    CHECK(f.worldService.isWorldMode());

    const json flat = f.callOk("world_convert_to_flat", {{"replaceBackup", true}});
    CHECK(flat.at("flattened").get<bool>());
    CHECK(flat.at("entities") == 2);
    CHECK(flat.at("backup") == "worlds/Island/sectors.bak");
    CHECK(contains(flat.at("next").get<std::string>(), "Run scene_save now")); // the scene has no file
    CHECK_FALSE(f.worldService.isWorldMode());
    CHECK(f.alive(tower));
    CHECK(f.alive(hut));
    CHECK_FALSE(fs::exists(oldBackup));
    CHECK_FALSE(fs::exists(world));
}

TEST_CASE("mcp world tools: entity_set_streaming is one undo step, and a refusal changes nothing")
{
    WorldToolFixture f("VertexForge_McpWorld_Traits");
    const auto tower = f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    const auto roof = f.createEntity("Roof", glm::vec3(0.0f, 10.0f, 0.0f), tower);
    const auto camera = f.createEntity("Camera", glm::vec3(0.0f));
    scene::Entity(services::internal::fromHandle(camera)).addComponent<components::CameraComponent>();
    const auto canvas = f.createEntity("Hud", glm::vec3(0.0f));
    scene::Entity(services::internal::fromHandle(canvas)).addComponent<components::UICanvasComponent>();

    // An ordinary scene has the traits too, for the world it may become.
    const json flat = f.callOk("entity_set_streaming", {{"entity", idOf(tower)}, {"isStatic", false}});
    CHECK(flat.at("membership").is_null());
    CHECK(flat.at("next") == "scene_save");
    CHECK(contains(f.failure("entity_set_streaming", {{"entity", idOf(tower)}, {"streamingGrid", 1}}), "only grid 0"));
    f.callOk("entity_set_streaming", {{"entity", idOf(tower)}, {"isStatic", true}});

    f.createIsland();
    f.callOk("world_set_grid", {{"name", "Clutter"}, {"sectorSize", 50}});
    f.undoStack.clear();

    const auto traits = [&f](const services::EntityHandle& entity) { return f.traits(idOf(entity)); };
    const json before = json::array({true, true, 0});
    const json after = json::array({false, true, 1});

    const json changed =
        f.callOk("entity_set_streaming", {{"entity", idOf(tower)}, {"isStatic", false}, {"streamingGrid", 1}});
    CHECK(changed.at("changed").get<bool>());
    CHECK(changed.at("next") == "scene_save");
    CHECK(traits(tower) == after);
    REQUIRE(f.undoStack.size() == 1);
    f.undoStack[0]->undo();
    CHECK(traits(tower) == before);
    f.undoStack[0]->execute();
    CHECK(traits(tower) == after);
    f.undoStack[0]->undo();
    f.updateFrames(1);

    CHECK_FALSE(f.callOk("entity_set_streaming", {{"entity", idOf(tower)}, {"isStatic", true}}).at("changed").get<bool>());
    CHECK(f.undoStack.size() == 1);

    // A child takes isStatic, but it does not decide about streaming.
    const json child = f.callOk("entity_set_streaming", {{"entity", idOf(roof)}, {"isStatic", false}});
    CHECK(anyContains(child.at("notes"), "only the root's isStatic"));
    REQUIRE(f.undoStack.size() == 2);
    f.undoStack.back()->undo();
    f.undoStack.pop_back();

    const auto refused = [&f](const services::EntityHandle& entity, json args)
    {
        args["entity"] = idOf(entity);
        return f.failure("entity_set_streaming", args);
    };
    CHECK(contains(refused(tower, json::object()), "'isStatic'"));
    CHECK(contains(refused(tower, {{"isStatic", false}, {"streamingGrid", 3}}), "no grid 3"));
    CHECK(contains(refused(roof, {{"isStatic", false}, {"spatiallyLoaded", false}}), "streams with its root 'Tower'"));
    CHECK(contains(refused(camera, {{"spatiallyLoaded", false}}), "is a camera"));
    CHECK(contains(refused(canvas, {{"streamingGrid", 1}}), "is a UI canvas"));
    CHECK(contains(refused(services::internal::toHandle(f.sceneGraph->GetRoot().getHandle()), {{"isStatic", false}}),
                   "root"));
    CHECK(traits(tower) == before);
    CHECK(traits(roof) == before);
    CHECK(f.undoStack.size() == 1);

    // Always loaded: no sector may list it, so only the scene file has it.
    const json pinned = f.callOk("entity_set_streaming", {{"entity", idOf(tower)}, {"spatiallyLoaded", false}});
    CHECK(pinned.at("membership") == "alwaysLoaded");
    CHECK(pinned.at("sector").is_null());
    CHECK(pinned.at("next") == "scene_save");
    CHECK_FALSE(f.assigned(f.uuidOf(tower)));

    f.callOk("scene_save", {{"path", "Level.vfScene"}});
    f.mode.setMode(EditorMode::Play);
    CHECK(contains(refused(tower, {{"isStatic", false}}), "Play mode"));
    f.stop();
}

TEST_CASE("mcp world tools: world_streaming_control checks everything before it changes anything")
{
    WorldToolFixture f("VertexForge_McpWorld_Control");
    CHECK(contains(f.failure("world_streaming_control", {{"paused", true}}), "No world is open"));
    f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    f.createIsland();
    f.callOk("world_set_grid", {{"name", "Clutter"}, {"sectorSize", 8}}); // reaches 262144 m
    f.callOk("world_save");
    CHECK(contains(f.failure("world_streaming_control"), "'centre', 'paused' or 'step'"));
    CHECK(contains(f.failure("world_streaming_control", {{"paused", true}, {"step", true}}), "Nothing streams"));

    f.mode.setMode(EditorMode::Play);
    f.settle();
    CHECK(contains(f.failure("world_streaming_control", {{"step", true}}), "paused:true"));
    CHECK(contains(f.failure("world_streaming_control", {{"paused", true}, {"centre", {500000, 0}}}),
                   "outside the world"));
    CHECK_FALSE(f.callOk("world_get").at("paused").get<bool>());

    // Paused, the streamer decides nothing until a step lets one pass through.
    const json paused = f.callOk("world_streaming_control", {{"paused", true}, {"centre", {2000, 2000}}});
    CHECK(paused.at("paused").get<bool>());
    CHECK(paused.at("centreSource") == "test");
    f.updateFrames(20);
    CHECK(f.sectorState(2, 1) == "loaded");
    f.callOk("world_streaming_control", {{"step", true}});
    f.updateFrames(3);
    CHECK(f.sectorState(2, 1) == "unloaded");
    f.stop();
}

TEST_CASE("mcp world tools: world_streaming_status does not wait where nothing can happen")
{
    WorldToolFixture f("VertexForge_McpWorld_Status");
    const json none = f.waitForStreaming(20000);
    CHECK_FALSE(none.at("worldMode").get<bool>());
    CHECK(none.at("waitedMs").get<int64_t>() < 20000);

    f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    f.createIsland();
    const json edit = f.waitForStreaming(20000);
    CHECK_FALSE(edit.at("streamingActive").get<bool>());
    CHECK(edit.at("centre").is_null());
    CHECK(edit.at("sectors").at("loaded") == 1);
    CHECK(anyContains(edit.at("notes"), "editModeStreaming"));
    CHECK(edit.at("waitedMs").get<int64_t>() < 20000);
}

TEST_CASE("mcp world tools: play_start warns about sectors that cannot stream")
{
    WorldToolFixture f("VertexForge_McpWorld_PlayWarning");
    f.createIsland();
    f.createEntity("Hut", glm::vec3(50.0f, 0.0f, 50.0f));
    f.updateFrames(1);

    const json started = f.callOk("play_start");
    REQUIRE(started.contains("warnings"));
    CHECK(anyContains(started.at("warnings"), "1 sector has unsaved edits"));
    CHECK(anyContains(started.at("warnings"), "run scene_save first"));
    f.callOk("play_stop");
    f.persistence.update();
    f.updateFrames(1);

    f.callOk("world_save");
    CHECK_FALSE(f.callOk("play_start").contains("warnings"));
    f.stop();
}

TEST_CASE("mcp world tools: a scene that has a file is written by world_create, world_save and world_convert_to_flat")
{
    WorldToolFixture f("VertexForge_McpWorld_SceneFile");
    const uint64_t camera = f.uuidOf(f.createEntity("Camera", glm::vec3(0.0f)));
    scene::Entity(scene::EntityRegistry::findByUUID(camera)).addComponent<components::CameraComponent>();
    const auto tower = f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    const uint64_t uuid = f.uuidOf(tower);
    f.callOk("scene_save", {{"path", "Level.vfScene"}});
    REQUIRE(f.savedRoots() == std::vector<uint64_t>{camera, uuid});

    const json created = f.callOk("world_create", {{"name", "Island"}, {"sectorSize", 100}});
    CHECK(created.at("next").is_null());
    CHECK(created.at("warnings").empty());
    CHECK(f.savedRoots() == std::vector<uint64_t>{camera});
    CHECK(f.savedUUIDs(world::SectorCoord(2, 1)) == std::vector<uint64_t>{uuid});

    // One save is enough: the next session has the new position.
    f.moveTo(tower, glm::vec3(260.0f, 0.0f, 150.0f));
    const json saved = f.callOk("world_save");
    CHECK(saved.at("sectorsWritten") == 1);
    CHECK(saved.at("warnings").empty());
    f.reloadScene();
    REQUIRE(f.updateUntil([&] { return f.assigned(uuid); }));
    CHECK(f.positionX(uuid) == 260.0f);

    CHECK(f.callOk("world_convert_to_flat").at("next").is_null());
    CHECK(f.savedRoots() == std::vector<uint64_t>{camera, uuid});
}

TEST_CASE("mcp world tools: an entity of an old scene file waits until its sector is loaded")
{
    WorldToolFixture f("VertexForge_McpWorld_AfterLoad");
    const uint64_t uuid = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland();
    CHECK(f.callOk("world_get").at("world").at("unsaved").at("waitingEntities") == 0);
    f.reloadOldScene();

    // The scene file brought the tower back, but its sector is not loaded.
    CHECK(f.callOk("world_get").at("world").at("unsaved").at("waitingEntities") == 1);
    const json membership = f.callOk("world_sector_get", {{"entity", f.liveId(uuid)}});
    CHECK(membership.at("entity").at("membership") == "waiting");
    CHECK(anyContains(membership.at("notes"), "Sector [2, 1] is not loaded"));

    const std::string refusal = f.failure("entity_delete", {{"entity", f.liveId(uuid)}});
    CHECK(contains(refusal, "its sector [2, 1] is not loaded"));
    CHECK(contains(refusal, "world_sector_load {sector:[2, 1]}"));
    CHECK(f.alive(uuid));

    f.callOk("entity_set_transform", {{"entity", f.liveId(uuid)}, {"position", {260, 0, 150}}});
    const json early = f.callOk("scene_save");
    CHECK(early.at("world").at("sectorsWritten") == 0);
    CHECK(anyContains(early.at("warnings"), "1 entity is not in a sector file yet"));
    CHECK(f.savedRoots() == std::vector<uint64_t>{uuid});
    CHECK(anyContains(f.callOk("scene_save", {{"saveWorld", false}}).at("warnings"), "1 entity without a sector yet"));

    // Its sector loads by itself. Then the edit counts, and a save moves the entity there.
    REQUIRE(f.updateUntil([&] { return f.assigned(uuid); }));
    CHECK(f.positionX(uuid) == 260.0f);
    CHECK(f.callOk("world_get").at("world").at("unsaved").at("waitingEntities") == 0);
    CHECK(f.callOk("world_get").at("world").at("unsaved").at("sectors") == 1);
    const json saved = f.callOk("scene_save");
    CHECK(saved.at("world").at("sectorsWritten") == 1);
    CHECK(saved.at("warnings").empty());
    CHECK(f.savedRoots().empty());

    f.callOk("entity_delete", {{"entity", f.liveId(uuid)}});
    f.callOk("scene_save");
    CHECK(f.savedUUIDs(world::SectorCoord(2, 1)).empty());
}

TEST_CASE("mcp world tools: after a scene_load an entity leaves its sector only once that is loaded")
{
    WorldToolFixture f("VertexForge_McpWorld_LeaveSector");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    const uint64_t shed = f.uuidOf(f.createEntity("Shed", glm::vec3(210.0f, 0.0f, 110.0f)));
    const uint64_t camp = f.uuidOf(f.createEntity("Camp", glm::vec3(50.0f, 0.0f, 50.0f)));
    f.createIsland();
    f.reloadOldScene();
    f.undoStack.clear();

    const json move{{"entity", f.liveId(tower)}, {"position", {350, 0, 50}}};
    const std::string moved = f.failure("entity_set_transform", move);
    CHECK(contains(moved, "Cannot move 'Tower' to another sector: its sector [2, 1] is not loaded"));
    CHECK(contains(moved, "world_sector_load {sector:[2, 1]}"));
    CHECK(f.positionX(tower) == 250.0f);

    const json reparent{{"entity", f.liveId(shed)}, {"parent", f.liveId(camp)}};
    const std::string nested = f.failure("entity_set_parent", reparent);
    CHECK(contains(nested, "Cannot reparent 'Shed': its sector [2, 1] is not loaded"));
    CHECK(f.callOk("entity_get", {{"entity", f.liveId(camp)}}).at("entity").at("children").empty());

    const json pin{{"entity", f.liveId(tower)}, {"spatiallyLoaded", false}};
    CHECK(contains(f.failure("entity_set_streaming", pin), "Cannot change the streaming of 'Tower'"));
    CHECK(f.traits(f.liveId(tower)) == json::array({true, true, 0}));
    CHECK(f.undoStack.empty());

    // What stays in the sector is free: loading the sector finds it.
    f.callOk("entity_set_transform", {{"entity", f.liveId(tower)}, {"position", {260, 0, 150}}});
    f.callOk("entity_set_transform", {{"entity", f.liveId(tower)}, {"rotationEuler", {0, 90, 0}}});
    f.callOk("entity_set_parent", {{"entity", f.liveId(shed)}});
    f.callOk("entity_set_streaming", {{"entity", f.liveId(shed)}, {"isStatic", true}});

    f.loadSector(2, 1);
    f.loadSector(0, 0);
    CHECK_FALSE(f.callOk("entity_set_transform", move).contains("warnings"));
    CHECK_FALSE(f.callOk("entity_set_parent", reparent).contains("warnings"));
    f.updateFrames(2);
    CHECK(f.callOk("scene_save").at("warnings").empty());
    CHECK(f.savedUUIDs(world::SectorCoord(2, 1)).empty());
    CHECK(f.savedUUIDs(world::SectorCoord(3, 0)) == std::vector<uint64_t>{tower});
}

TEST_CASE("mcp world tools: after a scene_load an entity gets a camera only once its sector is loaded")
{
    WorldToolFixture f("VertexForge_McpWorld_AddCamera");
    f.useCameras();
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland();
    f.reloadOldScene();
    f.undoStack.clear();

    const std::string refusal = f.failure("component_add", {{"entity", f.liveId(tower)}, {"type", "Camera"}});
    CHECK(contains(refusal, "Cannot add a Camera to 'Tower': its sector [2, 1] is not loaded"));
    CHECK(contains(refusal, "world_sector_load {sector:[2, 1]}"));
    CHECK_FALSE(f.cameras.hasCameraComponent(services::internal::toHandle(scene::EntityRegistry::findByUUID(tower))));
    CHECK(f.undoStack.empty());

    // Loaded, the sector gives the entity up: the next save takes it out of the file.
    f.loadSector(2, 1);
    CHECK_FALSE(f.callOk("component_add", {{"entity", f.liveId(tower)}, {"type", "Camera"}}).contains("warnings"));
    CHECK(f.cameras.hasCameraComponent(services::internal::toHandle(scene::EntityRegistry::findByUUID(tower))));
    CHECK(f.undoStack.size() == 1);
    f.updateFrames(2);
    CHECK(f.callOk("scene_save").at("warnings").empty());
    CHECK(f.savedUUIDs(world::SectorCoord(2, 1)).empty());
}

TEST_CASE("mcp world tools: in Play mode an entity may leave a sector that is not loaded")
{
    WorldToolFixture f("VertexForge_McpWorld_LeaveInPlay");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland();
    f.reloadOldScene();

    f.mode.setMode(EditorMode::Play);
    f.callOk("entity_set_transform", {{"entity", f.liveId(tower)}, {"position", {350, 0, 50}}});
    CHECK(f.positionX(tower) == 350.0f);
    f.stop();
}

TEST_CASE("mcp world tools: a move in the viewport while the sector still loads leaves no copy behind")
{
    WorldToolFixture f("VertexForge_McpWorld_Outside");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland();
    f.reloadOldScene();
    f.updateFrames(2); // asks for the sector

    f.moveTo(services::internal::toHandle(scene::EntityRegistry::findByUUID(tower)), glm::vec3(350.0f, 0.0f, 50.0f));
    REQUIRE(f.updateUntil([&f] { return f.sectorState(2, 1) == "loaded"; }));
    REQUIRE(f.updateUntil([&] { return f.assigned(tower); }));
    CHECK(f.callOk("scene_save").at("warnings").empty());
    CHECK(f.savedUUIDs(world::SectorCoord(2, 1)).empty());
    CHECK(f.savedUUIDs(world::SectorCoord(3, 0)) == std::vector<uint64_t>{tower});
    CHECK(f.savedRoots().empty());
}

TEST_CASE("mcp world tools: an unreadable sector file stops no edit, and the reply says what it can bring back")
{
    WorldToolFixture f("VertexForge_McpWorld_Unreadable");
    f.useCameras();
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    const uint64_t shed = f.uuidOf(f.createEntity("Shed", glm::vec3(210.0f, 0.0f, 110.0f)));
    const uint64_t mast = f.uuidOf(f.createEntity("Mast", glm::vec3(220.0f, 0.0f, 120.0f)));
    f.createIsland();
    f.reloadOldScene();
    writeFile(f.worldService.getSectorManager().getSector(world::SectorCoord(2, 1))->filePath);
    f.callOk("world_sector_load", {{"sector", {2, 1}}});
    REQUIRE(f.updateUntil([&f] { return f.callOk("world_sector_get", {{"sector", {2, 1}}}).at("failed").get<bool>(); }));

    const json moved = f.callOk("entity_set_transform", {{"entity", f.liveId(shed)}, {"position", {350, 0, 50}}});
    REQUIRE(moved.contains("warnings"));
    CHECK(anyContains(moved.at("warnings"), "It may still hold 'Shed'"));
    const json seeing = f.callOk("component_add", {{"entity", f.liveId(mast)}, {"type", "Camera"}});
    REQUIRE(seeing.contains("warnings"));
    CHECK(anyContains(seeing.at("warnings"), "It may still hold 'Mast'"));
    const json deleted = f.callOk("entity_delete", {{"entity", f.liveId(tower)}});
    CHECK_FALSE(f.alive(tower));
    REQUIRE(deleted.contains("warnings"));
    CHECK(anyContains(deleted.at("warnings"), "The file of sector [2, 1] could not be read"));
    CHECK(anyContains(deleted.at("warnings"), "It may still hold 'Tower'"));
}

TEST_CASE("mcp world tools: world_clear after a scene_load keeps the entities of the sectors that opened with it")
{
    WorldToolFixture f("VertexForge_McpWorld_ClearCopies");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    const uint64_t hut = f.uuidOf(f.createEntity("Hut", glm::vec3(50.0f, 0.0f, 50.0f)));
    f.createIsland();
    f.callOk("scene_save", {{"path", "Level.vfScene"}});
    f.callOk("world_sector_unload", {{"sector", {0, 0}}});
    f.settle();
    REQUIRE_FALSE(f.alive(hut));
    f.callOk("scene_save");
    f.reloadScene();
    CHECK(contains(f.failure("world_clear"), "still loading or unloading"));
    REQUIRE(f.updateUntil([&f] { return f.sectorState(2, 1) == "loaded"; }));
    CHECK(f.sectorState(0, 0) == "unloaded");

    const json closed = f.callOk("world_clear");
    CHECK(f.alive(tower));
    CHECK(closed.at("entitiesKept") == 1);
    CHECK(closed.at("entitiesLeftInFiles") == 1);
    CHECK(anyContains(closed.at("warnings"), "1 entity is only in the .vfsector files"));
}

TEST_CASE("mcp world tools: an entity without a sector file is deleted at once")
{
    WorldToolFixture f("VertexForge_McpWorld_DeleteFree");
    const uint64_t tower = f.uuidOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.callOk("scene_save", {{"path", "Level.vfScene"}});
    const uint64_t flat = f.uuidOf(f.createEntity("Flat", glm::vec3(0.0f)));
    f.callOk("entity_delete", {{"entity", f.liveId(flat)}}); // an ordinary scene
    CHECK_FALSE(f.alive(flat));

    f.createIsland();
    const auto hut = f.createEntity("Hut", glm::vec3(50.0f, 0.0f, 50.0f)); // still waits for sector [0, 0]
    const uint64_t hutUuid = f.uuidOf(hut);
    f.callOk("entity_delete", {{"entity", idOf(hut)}});
    CHECK_FALSE(f.alive(hutUuid));
    f.callOk("entity_delete", {{"entity", f.liveId(tower)}}); // its sector is loaded
    CHECK_FALSE(f.alive(tower));
}

TEST_CASE("mcp world tools: nothing closes the world while an unloaded sector's entities leave, and no save keeps them")
{
    WorldToolFixture f("VertexForge_McpWorld_Leaving");
    const auto tower = f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f));
    const uint64_t uuid = f.uuidOf(tower);
    f.createIsland();
    f.callOk("scene_save", {{"path", "Level.vfScene"}});
    f.moveTo(tower, glm::vec3(260.0f, 0.0f, 150.0f));
    f.callOk("world_sector_unload", {{"sector", {2, 1}}, {"discardChanges", true}});
    REQUIRE(f.alive(uuid)); // no frame ran since

    for (const char* unsaved : {"refuse", "save", "discard"})
    {
        CAPTURE(unsaved);
        const std::string refusal = f.failure("world_clear", {{"unsaved", unsaved}});
        CHECK(contains(refusal, "still loading or unloading"));
        CHECK(contains(refusal, "world_streaming_status {waitMs}"));
    }
    CHECK(contains(f.failure("world_convert_to_flat"), "while sectors load or unload"));
    CHECK(f.worldService.isWorldMode());

    // VK-1950: a save now does not bring the discarded edit back.
    f.callOk("scene_save", {{"saveWorld", false}});
    CHECK(f.savedRoots().empty());
    f.callOk("scene_save");
    CHECK(f.savedRoots().empty());

    f.settle();
    CHECK_FALSE(f.alive(uuid));
    CHECK(f.callOk("world_clear").at("entitiesKept") == 0);
    CHECK_FALSE(f.alive(uuid));
}

TEST_CASE("mcp world tools: undoing a trait leaves the others alone, also after world_set_grid removed a grid")
{
    WorldToolFixture f("VertexForge_McpWorld_TraitUndo");
    const uint32_t tower = idOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland();
    f.callOk("world_set_grid", {{"name", "Clutter"}, {"sectorSize", 50}});
    f.callOk("world_set_grid", {{"name", "Props"}, {"sectorSize", 25}});
    f.undoStack.clear();

    f.callOk("entity_set_streaming", {{"entity", tower}, {"streamingGrid", 2}});
    f.updateFrames(1);
    f.callOk("entity_set_streaming", {{"entity", tower}, {"isStatic", false}});
    REQUIRE(f.undoStack.size() == 2);

    // The world numbers its grids anew: Props is grid 1 now, and the tower follows.
    const json removed = f.callOk("world_set_grid", {{"grid", 1}, {"remove", true}});
    CHECK(removed.at("next") == "Run scene_save.");
    REQUIRE(f.traits(tower) == json::array({false, true, 1}));

    f.undoStack[1]->undo();
    CHECK(f.traits(tower) == json::array({true, true, 1}));
    f.undoStack[0]->undo();
    f.updateFrames(1);
    CHECK(f.traits(tower) == json::array({true, true, 0}));
    f.undoStack[0]->execute(); // there is no grid 2 to go to: the step is logged and changes nothing
    CHECK(f.traits(tower) == json::array({true, true, 0}));
}

TEST_CASE("mcp world tools: a redo does not put an entity on a grid that only took over the number")
{
    WorldToolFixture f("VertexForge_McpWorld_TraitGrid");
    const uint32_t tower = idOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland();
    f.callOk("world_set_grid", {{"name", "Clutter"}, {"sectorSize", 50}});
    f.callOk("world_set_grid", {{"name", "Props"}, {"sectorSize", 25}});
    f.callOk("world_set_grid", {{"name", "Rocks"}, {"sectorSize", 200}});
    f.undoStack.clear();

    f.callOk("entity_set_streaming", {{"entity", tower}, {"streamingGrid", 2}});
    REQUIRE(f.undoStack.size() == 1);
    f.undoStack[0]->undo();
    CHECK(f.traits(tower) == json::array({true, true, 0}));
    f.undoStack[0]->execute();
    CHECK(f.traits(tower) == json::array({true, true, 2}));
    f.undoStack[0]->undo();
    f.updateFrames(1);

    f.callOk("world_set_grid", {{"grid", 1}, {"remove", true}}); // Rocks is grid 2 now
    REQUIRE(f.grid(2).at("name") == "Rocks");
    f.undoStack[0]->execute();
    CHECK(f.traits(tower) == json::array({true, true, 0}));
}

TEST_CASE("mcp world tools: the traits undo reaches an entity that came back from a delete")
{
    WorldToolFixture f("VertexForge_McpWorld_TraitRemap");
    const uint32_t tower = idOf(f.createEntity("Tower", glm::vec3(250.0f, 0.0f, 150.0f)));
    f.createIsland();
    f.undoStack.clear();
    f.callOk("entity_set_streaming", {{"entity", tower}, {"isStatic", false}, {"spatiallyLoaded", false}});
    f.callOk("entity_delete", {{"entity", tower}});
    REQUIRE(f.undoStack.size() == 2);

    f.undoStack[1]->undo();
    f.updateFrames(1);
    const uint32_t again = mcp::undo::EntityIdRemap::instance().resolve(tower);
    CHECK(f.traits(again) == json::array({false, false, 0})); // the snapshot carries them
    f.undoStack[0]->undo();
    CHECK(f.traits(again) == json::array({true, true, 0}));
    f.undoStack[0]->execute();
    CHECK(f.traits(again) == json::array({false, false, 0}));
}

TEST_CASE("mcp world tools: world_create names the routes and lakes that will unload with their sector")
{
    WorldToolFixture f("VertexForge_McpWorld_Routes");
    const auto patrol = f.createEntity("Patrol", glm::vec3(0.0f));
    scene::Entity(services::internal::fromHandle(patrol)).addComponent<components::NavRouteComponent>();
    const auto pinned = f.createEntity("Pinned", glm::vec3(0.0f));
    scene::Entity(services::internal::fromHandle(pinned)).addComponent<components::NavRouteComponent>();
    f.callOk("entity_set_streaming", {{"entity", idOf(pinned)}, {"spatiallyLoaded", false}});
    const auto lake = f.createEntity("Lake", glm::vec3(250.0f, 0.0f, 150.0f));
    events::EventDispatcher::instance().registerQueryHandler<events::ocean::GetWaterBodiesQuery>(
        [lake](const events::ocean::GetWaterBodiesQuery&)
        {
            services::WaterBodyEntry body;
            body.entity = lake;
            return std::vector<services::WaterBodyEntry>{body};
        });

    const json created = f.callOk("world_create", {{"name", "Island"}, {"sectorSize", 100}});
    CHECK(anyContains(created.at("warnings"), "2 entities hold a patrol route or a water body"));
    CHECK(anyContains(created.at("warnings"), "('Patrol', 'Lake')"));
    CHECK(anyContains(created.at("warnings"), "entity_set_streaming {spatiallyLoaded:false}"));
}
