#include <doctest.h>

#include "test_repo_scan_helpers.hpp"
#include "test_world_inspection_fixture.hpp"
#include "test_hlod_mesh_helper.hpp" // after Components.hpp: it brings in windows.h

#include "events/render/HLODMeshEvents.hpp"
#include "events/world/HLODEvents.hpp"
#include "world/HLODSerialization.hpp"
#include "world/WorldDefinitionSerialization.hpp"

#include <cstddef>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <regex>

// VK-1848: GetHLODStatusQuery was declared and exported in the SDK, but nothing handled it, so every
// caller threw.

namespace hlod = events::world::hlod;
using world_test::InspectionFixture;
using world_test::WorldServiceFixture;

namespace
{
    world::HLODProxyInfo statusOf(const world::HLODCellCoord& cell)
    {
        hlod::GetHLODStatusQuery query;
        query.coord = cell;
        return events::EventDispatcher::instance().query(query);
    }

    uint32_t staleCount() { return events::EventDispatcher::instance().query(hlod::GetStaleHLODCountQuery{}); }

    // A saved world with a crate and a lamp in sector (0,0), baked at every tier.
    struct BakedWorld
    {
        WorldServiceFixture f;
        std::string meshPath;
        std::optional<hlod_test::Asset> mesh;
        services::EntityHandle crate;
        services::EntityHandle lamp;
        world::HLODConfig config;

        // Every tier keeps all triangles, so the bounds of a bake are those of the crate.
        explicit BakedWorld(const char* directory, std::initializer_list<world::HLODTierConfig> tiers =
                                {{0, 1, 10.0f, 1.0f}, {1, 2, 20.0f, 1.0f}, {2, 4, 40.0f, 1.0f}})
            : f(directory)
        {
            meshPath = (f.project / "crate.vfMesh").generic_string();
            hlod_test::writeBoxes(meshPath, {1.0f});
            mesh.emplace(meshPath, resource::AssetType::Mesh);

            f.createWorld();
            crate = f.createEntity("Crate", {50.0f, 0.0f, 50.0f});
            entity(crate).addComponent<components::MeshComponent>().meshRef = mesh->ref;
            lamp = f.createEntity("Lamp", {20.0f, 0.0f, 20.0f});
            entity(lamp).addComponent<components::PointLightComponent>();
            f.updateFrames(1);
            config.tiers = tiers;
            applyConfig();
            REQUIRE(f.worldService.saveWorld());
            REQUIRE(bake() == 0);
            REQUIRE(f.worldService.saveWorld());
        }

        static scene::Entity entity(services::EntityHandle handle)
        {
            return scene::Entity(services::internal::fromHandle(handle));
        }

        void applyConfig()
        {
            hlod::SetHLODConfigCommand command;
            command.config = config;
            events::EventDispatcher::instance().execute(command);
        }

        // The number of cells that failed.
        uint32_t bake(bool missingOnly = false)
        {
            hlod::GenerateAllHLODCommand command;
            command.missingOnly = missingOnly;
            auto& dispatcher = events::EventDispatcher::instance();
            REQUIRE(dispatcher.execute(command));
            REQUIRE(f.updateUntil([&] { return !dispatcher.query(hlod::GetHLODBakeProgressQuery{}).running; }));
            return dispatcher.query(hlod::GetHLODBakeProgressQuery{}).cellsFailed;
        }
    };

    const std::vector<world::HLODCellCoord> kCells{{0, 0, 0}, {0, 0, 1}, {0, 0, 2}};
}

TEST_SUITE("HLODStatusQuery")
{
    TEST_CASE("VK-1848: every HLOD command and query has a handler")
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const std::string events = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine/services/events/world/HLODEvents.hpp"));
        const std::string service = repo_scan::stripComments(
            repo_scan::readFile(*root / "VFEngine/services/impl/world/WorldSectorServiceImpl.cpp"));
        REQUIRE_FALSE(service.empty());

        const std::regex declaration(R"(struct\s+(\w+(Command|Query))\s*:)");
        int count = 0;
        for (std::sregex_iterator it(events.begin(), events.end(), declaration), end; it != end; ++it, ++count)
        {
            const std::string name = (*it)[1].str();
            CAPTURE(name);
            CHECK(service.find("Handler<::events::world::hlod::" + name + ">") != std::string::npos);
        }
        CHECK(count >= 9);
    }

    TEST_CASE("VK-1848: a cell without a bake is a normal answer")
    {
        WorldServiceFixture f("VertexForge_VK1848_NoBake");
        const world::HLODCellCoord cell(3, -4, 1);

        const auto closed = statusOf(cell); // no world open
        CHECK(closed.cellCoord == cell);
        CHECK_FALSE(closed.generated);
        CHECK(closed.hlodFilePath.empty());

        f.createWorld();
        CHECK_FALSE(statusOf(cell).generated);
        const world::HLODCellCoord unknownTier(0, 0, 200);
        CHECK(statusOf(unknownTier).cellCoord == unknownTier);
        CHECK_FALSE(statusOf(unknownTier).generated);
    }

    TEST_CASE("VK-1848: a baked cell reports its file, bounds and counts")
    {
        WorldServiceFixture f("VertexForge_VK1848_Baked");
        const world::HLODCellCoord cell(0, 0, 1);
        const std::string bakePath = (f.project / "cell_0_0_hlod1.vfHLOD").string();

        world::HLODFileData bake = hlod_test::triangleBake();
        bake.header.tier = 1;
        bake.header.cellSize = 2;
        bake.header.aabbMinX = -1.0f;
        bake.header.aabbMinY = -2.0f;
        bake.header.aabbMinZ = -3.0f;
        bake.header.aabbMaxX = 4.0f;
        bake.header.aabbMaxY = 5.0f;
        bake.header.aabbMaxZ = 6.0f;
        REQUIRE(world::HLODSerialization::save(bakePath, bake));

        world::WorldDefinition definition;
        definition.name = "Baked";
        definition.hlodConfig = world::HLODConfig::defaultConfig();
        definition.hlodConfig.enabled = true;
        definition.hlodCells[cell] = bakePath;
        REQUIRE(world::WorldDefinitionSerialization::save(definition, f.worldPath()));
        REQUIRE(f.worldService.loadWorld(f.worldPath()));

        const auto status = statusOf(cell);
        CHECK(status.generated);
        CHECK(status.cellCoord == cell);
        CHECK(std::filesystem::equivalent(status.hlodFilePath, bakePath));
        CHECK(status.totalVertices == 3);
        CHECK(status.totalIndices == 3);
        CHECK(status.submeshCount == 1);
        CHECK(status.bounds.min.z == doctest::Approx(-3.0f));
        CHECK(status.bounds.max.x == doctest::Approx(4.0f));

        CHECK_FALSE(statusOf(world::HLODCellCoord(5, 5, 1)).generated);

        // The world still records the bake, but its file is gone.
        std::filesystem::remove(bakePath);
        const auto missing = statusOf(cell);
        CHECK(missing.generated);
        CHECK(missing.totalVertices == 0);

        f.worldService.clearWorld();
        CHECK_FALSE(statusOf(cell).generated);
    }

    TEST_CASE("VK-1955: an edit that a bake does not show keeps the bake")
    {
        BakedWorld w("VertexForge_VK1955_LightEdit");
        w.entity(w.lamp).getComponent<components::PointLightComponent>().color = {1.0f, 0.0f, 0.0f};
        w.f.moveTo(w.lamp, {30.0f, 5.0f, 20.0f});
        REQUIRE(w.f.worldService.saveWorld());

        CHECK(staleCount() == 0);
        for (const auto& cell : kCells)
        {
            CAPTURE(cell.tier);
            const auto status = statusOf(cell);
            CHECK(status.generated);
            CHECK_FALSE(status.stale);
            CHECK(status.bounds.min.x == doctest::Approx(49.0f));
            CHECK(status.bounds.max.x == doctest::Approx(51.0f));
        }
        hlod::GenerateAllHLODCommand missing;
        missing.missingOnly = true;
        CHECK_FALSE(events::EventDispatcher::instance().execute(missing)); // nothing to do
    }

    TEST_CASE("VK-1955: a moved mesh makes the bakes stale, and they stay until they are replaced")
    {
        BakedWorld w("VertexForge_VK1955_MeshMoved");
        w.f.moveTo(w.crate, {70.0f, 0.0f, 50.0f});
        REQUIRE(w.f.worldService.saveWorld());

        const auto checkStale = []
        {
            CHECK(staleCount() == 3);
            for (const auto& cell : kCells)
            {
                CAPTURE(cell.tier);
                const auto status = statusOf(cell);
                CHECK(status.generated);
                CHECK(status.stale);
                CHECK(std::filesystem::exists(status.hlodFilePath));
                CHECK(status.bounds.max.x == doctest::Approx(51.0f)); // the old place
            }
        };
        checkStale();
        w.f.reopenWorld({w.crate, w.lamp});
        checkStale();
        w.f.updateFrames(5); // HLOD is off, so nothing bakes by itself
        checkStale();

        SUBCASE("HLOD is switched on")
        {
            w.config.enabled = true;
            w.applyConfig();
            CHECK(w.f.updateUntil([] { return staleCount() == 0; }));
        }
        SUBCASE("a world that has HLOD on is opened, which changes no file")
        {
            w.config.enabled = true;
            w.applyConfig();
            REQUIRE(w.f.worldService.saveWorld());
            w.f.worldService.clearWorld();
            CHECK(staleCount() == 0); // no world
            const std::string before = world_test::bytesOf(w.f.worldPath());
            REQUIRE(w.f.worldService.loadWorld(w.f.worldPath()));
            w.f.updateFrames(20);
            checkStale();
            CHECK(world_test::bytesOf(w.f.worldPath()) == before);
            CHECK(w.bake(true) == 0);
        }
        SUBCASE("Generate Missing") { CHECK(w.bake(true) == 0); }

        CHECK(staleCount() == 0);
        for (const auto& cell : kCells)
        {
            CAPTURE(cell.tier);
            CHECK_FALSE(statusOf(cell).stale);
            CHECK(statusOf(cell).bounds.min.x == doctest::Approx(69.0f));
            CHECK(statusOf(cell).bounds.max.x == doctest::Approx(71.0f));
        }
    }

    TEST_CASE("VK-1955: the re-bake that follows a save leaves the world saved")
    {
        BakedWorld w("VertexForge_VK1955_RebakeSaved");
        const auto onDisk = [&]
        {
            world::WorldDefinition definition;
            REQUIRE(world::WorldDefinitionSerialization::load(w.f.worldPath(), definition));
            return definition;
        };
        w.config.enabled = true;
        w.applyConfig();
        w.f.moveTo(w.crate, {70.0f, 0.0f, 50.0f});
        REQUIRE(w.f.worldService.saveWorld());
        CHECK_FALSE(InspectionFixture::fileStatus().settingsEdited);
        CHECK(onDisk().staleHlodCells.size() == 3);

        SUBCASE("")
        {
            REQUIRE(w.f.updateUntil([] { return staleCount() == 0; }));
            CHECK_FALSE(InspectionFixture::fileStatus().settingsEdited);
            CHECK(onDisk().staleHlodCells.empty());
            CHECK(onDisk().hlodCells.size() == 3);
        }
        SUBCASE("but does not save what the user has not saved")
        {
            w.config.tiers[0].displayRadius = 12.0f;
            w.applyConfig();
            REQUIRE(w.f.updateUntil([] { return staleCount() == 0; }));
            CHECK(InspectionFixture::fileStatus().settingsEdited);
            CHECK(onDisk().staleHlodCells.size() == 3);
            CHECK(onDisk().hlodConfig.tiers[0].displayRadius == doctest::Approx(10.0f));
        }
        SUBCASE("with one write of the world file behind the last cell, or when the queue ends early")
        {
            REQUIRE(w.f.updateUntil([] { return staleCount() == 2; }));
            CHECK_FALSE(InspectionFixture::fileStatus().settingsEdited);
            CHECK(onDisk().staleHlodCells.size() == 3); // not one write for each cell

            size_t left = 2;
            SUBCASE("the world is closed") { w.f.worldService.clearWorld(); }
            SUBCASE("a new scene") { w.f.switchScene(); }
            SUBCASE("another world is opened") { REQUIRE(w.f.worldService.loadWorld(w.f.writeOtherWorld())); }
            SUBCASE("Play starts") { w.f.setMode(services::EditorMode::Edit, services::EditorMode::Play); }
            SUBCASE("HLOD is switched off, and that is not saved yet")
            {
                w.config.enabled = false;
                w.applyConfig();
                w.f.updateFrames(3);
                CHECK(InspectionFixture::fileStatus().settingsEdited);
                left = 3;
            }
            CHECK(onDisk().staleHlodCells.size() == left);
        }
    }

    TEST_CASE("VK-1955: Play and Stop bake what a save left to bake, and nothing else")
    {
        BakedWorld w("VertexForge_VK1955_RebakePlay");
        w.config.enabled = true;
        w.applyConfig();
        w.f.moveTo(w.crate, {70.0f, 0.0f, 50.0f});
        REQUIRE(w.f.worldService.saveWorld());
        const auto playAndStop = [&w]
        {
            w.f.setMode(services::EditorMode::Edit, services::EditorMode::Play);
            w.f.updateFrames(3);
            w.f.setMode(services::EditorMode::Play, services::EditorMode::Edit);
            w.f.switchScene(w.f.worldPath()); // the restore
            CHECK(staleCount() == 3);
        };

        SUBCASE("after the save")
        {
            w.f.moveTo(w.lamp, {25.0f, 0.0f, 20.0f}); // edited, so Play keeps both alive as the restore would
            playAndStop();
            CHECK(w.f.updateUntil([] { return staleCount() == 0; }));
        }
        SUBCASE("after the world was opened again")
        {
            w.f.reopenWorld({w.crate, w.lamp});
            playAndStop();
            w.f.updateFrames(20);
            CHECK(staleCount() == 3);
        }
    }

    TEST_CASE("VK-1955: Generate Missing also bakes what cannot be drawn")
    {
        BakedWorld w("VertexForge_VK1955_Unusable");
        auto& dispatcher = events::EventDispatcher::instance();
        const std::string file = statusOf(kCells[0]).hlodFilePath;
        hlod::GenerateAllHLODCommand missing;
        missing.missingOnly = true;
        REQUIRE_FALSE(dispatcher.execute(missing));

        SUBCASE("a file of an older format")
        {
            std::fstream stream(file, std::ios::binary | std::ios::in | std::ios::out);
            stream.seekp(offsetof(world::HLODFileHeader, version));
            stream.put(1);
        }
        SUBCASE("a file that is gone") { std::filesystem::remove(file); }
        SUBCASE("a file that is cut off") { std::filesystem::resize_file(file, world::HLOD_HEADER_SIZE + 200); }
        SUBCASE("a file that is no bake") { std::ofstream(file, std::ios::binary) << std::string(5000, 'x'); }

        CHECK(w.bake(true) == 0);
        CHECK(dispatcher.query(hlod::GetHLODBakeProgressQuery{}).cellsTotal == 1);
        world::HLODFileData bake;
        CHECK(world::HLODSerialization::load(file, bake));
        CHECK_FALSE(dispatcher.execute(missing));
    }

    TEST_CASE("VK-1955: Generate Missing reads a bake to its end when it could not be shown")
    {
        using Register = events::render::hlodmesh::RegisterHLODMeshCommand;
        BakedWorld w("VertexForge_VK1955_NotShown");
        auto& dispatcher = events::EventDispatcher::instance();
        const std::string file = statusOf(kCells[0]).hlodFilePath;
        w.f.reopenWorld({w.crate, w.lamp}); // now its sector is not loaded
        int uploads = 0;
        dispatcher.registerCommandHandler<Register>([&uploads](const Register&) { ++uploads; return false; });
        const world_test::LoggedErrors errors;

        bool isDamaged = false;
        SUBCASE("the last meshlets are missing") { isDamaged = true; }
        SUBCASE("the renderer had no room") {}
        if (isDamaged)
            std::filesystem::resize_file(file, std::filesystem::file_size(file) - 4);

        hlod::GenerateAllHLODCommand missing;
        missing.missingOnly = true;
        REQUIRE_FALSE(dispatcher.execute(missing)); // nobody knows yet

        w.config.enabled = true;
        w.applyConfig();
        InspectionFixture::setEditModeStreaming();
        REQUIRE(InspectionFixture::setCentre(glm::vec3(850.0f, 0.0f, 50.0f)));
        REQUIRE(w.f.updateUntil([&] { return uploads > 0 || errors.count("HLOD proxy load failed") > 0; }));
        CHECK(uploads == (isDamaged ? 0 : 1));

        CHECK(dispatcher.execute(missing) == isDamaged);
        REQUIRE(w.f.updateUntil([&] { return !dispatcher.query(hlod::GetHLODBakeProgressQuery{}).running; }));
        world::HLODFileData bake;
        CHECK(world::HLODSerialization::load(file, bake));
    }

    TEST_CASE("VK-1955: a bake of a coarse tier goes stale without one of tier 0")
    {
        BakedWorld w("VertexForge_VK1955_CoarseOnly", {{1, 2, 20.0f, 1.0f}});
        CHECK(statusOf(kCells[1]).generated);
        w.f.moveTo(w.crate, {70.0f, 0.0f, 50.0f});
        REQUIRE(w.f.worldService.saveWorld());
        CHECK(staleCount() == 1);
        CHECK(statusOf(kCells[1]).stale);
    }

    TEST_CASE("VK-1955: a cell with nothing left to draw keeps no bake")
    {
        BakedWorld w("VertexForge_VK1955_LastMesh");
        std::vector<std::string> files;
        for (const auto& cell : kCells)
            files.push_back(statusOf(cell).hlodFilePath);
        REQUIRE(w.f.deleteEntity(w.crate));
        REQUIRE(w.f.worldService.saveWorld());
        REQUIRE(staleCount() == 3);

        SUBCASE("baked again") { CHECK(w.bake() == 0); }
        SUBCASE("by itself")
        {
            w.config.enabled = true;
            w.applyConfig();
            CHECK(w.f.updateUntil([] { return staleCount() == 0; }));
        }

        CHECK(staleCount() == 0);
        for (size_t i = 0; i < kCells.size(); ++i)
        {
            CAPTURE(i);
            CHECK_FALSE(statusOf(kCells[i]).generated);
            REQUIRE_FALSE(files[i].empty());
            CHECK_FALSE(std::filesystem::exists(files[i]));
        }
    }

    TEST_CASE("VK-1955: a bake that is not needed any more and cannot be deleted stays out of date")
    {
        BakedWorld w("VertexForge_VK1955_BakeInUse");
        const std::string file = statusOf(kCells[0]).hlodFilePath;
        REQUIRE(w.f.deleteEntity(w.crate));
        REQUIRE(w.f.worldService.saveWorld());

        {
            const world_test::LoggedErrors log;
            const std::ifstream reader(file, std::ios::binary); // Windows deletes no open file
            REQUIRE(reader.is_open());
            SUBCASE("baked by hand") { CHECK(w.bake() == 1); }
            SUBCASE("by itself")
            {
                w.config.enabled = true;
                w.applyConfig();
                CHECK(w.f.updateUntil([] { return staleCount() == 1; }));
                w.f.updateFrames(3);
                CHECK(log.count("HLOD re-bake failed for cell [0,0,T0]", util::LogLevel::Warning) == 1);
                CHECK(log.count("HLOD re-baked for cell [0,0,T0]", util::LogLevel::Info) == 0);
            }
            CHECK(log.count("could not be deleted", util::LogLevel::Warning) == 1);
            CHECK(staleCount() == 1);
            CHECK(statusOf(kCells[0]).stale);
        }

        CHECK(w.bake(true) == 0);
        CHECK(staleCount() == 0);
        CHECK_FALSE(std::filesystem::exists(file));
    }

    TEST_CASE("VK-1955: a bake that cannot be written keeps the old one")
    {
        BakedWorld w("VertexForge_VK1955_Blocked");
        w.f.moveTo(w.crate, {70.0f, 0.0f, 50.0f});
        REQUIRE(w.f.worldService.saveWorld());

        SUBCASE("the finished file cannot be moved into place")
        {
            auto& dispatcher = events::EventDispatcher::instance();
            const auto progress = [&] { return dispatcher.query(hlod::GetHLODBakeProgressQuery{}); };
            const std::string finished = statusOf(kCells[0]).hlodFilePath + ".tmp";

            // The bake starts at once, but nothing moves before the next update. While this reader has the file open,
            // Windows refuses to rename it. The old bake itself could be deleted, and was.
            REQUIRE(dispatcher.execute(hlod::GenerateAllHLODCommand{}));
            std::ifstream reader;
            for (int i = 0; i < 2000 && !reader.is_open(); ++i)
            {
                reader.open(finished, std::ios::binary);
                if (!reader.is_open())
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            REQUIRE(reader.is_open());
            REQUIRE(w.f.updateUntil([&] { return !progress().running; }));

            CHECK(progress().cellsFailed == 1);
            CHECK(staleCount() == 1);
            CHECK(statusOf(kCells[0]).stale);
            CHECK(statusOf(kCells[0]).bounds.max.x == doctest::Approx(51.0f));
            CHECK(statusOf(kCells[1]).bounds.max.x == doctest::Approx(71.0f));
        }
        SUBCASE("the mesh cannot be read")
        {
            std::filesystem::remove(w.meshPath);
            CHECK(w.bake() == 3);
            CHECK(staleCount() == 3);
            for (const auto& cell : kCells)
                CHECK(statusOf(cell).bounds.max.x == doctest::Approx(51.0f));
        }
    }

    TEST_CASE("VK-1845: a bake ends with its world")
    {
        WorldServiceFixture f("VertexForge_VK1845_BakeEnds");
        auto& dispatcher = events::EventDispatcher::instance();
        f.createWorld();
        for (int x = 0; x < 8; ++x) // more than run at once
            f.createEntity("Rock", glm::vec3(static_cast<float>(x) * 100.0f + 50.0f, 0.0f, 50.0f));
        f.updateFrames(1);
        hlod::SetHLODConfigCommand config;
        config.config = world::HLODConfig::defaultConfig();
        dispatcher.execute(config);
        REQUIRE(f.worldService.saveWorld());

        const auto progress = [&] { return dispatcher.query(hlod::GetHLODBakeProgressQuery{}); };
        const std::filesystem::path otherWorld = f.project / "other" / "Other.vfworld";
        std::filesystem::create_directories(otherWorld.parent_path());
        const auto createOther = [&]
        {
            return f.worldService.createWorld("Other", otherWorld.string(), world::SectorConfig{},
                                              world::SectorStreamingConfig{});
        };

        REQUIRE(dispatcher.execute(hlod::GenerateAllHLODCommand{}));
        REQUIRE(progress().running); // at least until the next update
        CHECK_FALSE(createOther());
        CHECK(f.worldService.isWorldMode()); // refused before the open world was replaced
        CHECK_FALSE(progress().cancelled);

        SUBCASE("closed") { f.worldService.clearWorld(); }
        SUBCASE("a new scene") { f.switchScene(); }
        SUBCASE("another world is opened") { REQUIRE(f.worldService.loadWorld(f.writeOtherWorld())); }
        CHECK(progress().cancelled);

        // Its last cells may still be running. The caller polls for the end, also without a world.
        REQUIRE(f.updateUntil([&] { return !progress().running; }));
        CHECK(progress().cancelled);
        CHECK(createOther());
    }
}
