// TerrainSaveJob, the terrain save of the Details panel and the creation window. The commands are fakes on the real
// dispatcher; test_terrain_world_mode.cpp has a case with the real TerrainService.

#include <doctest.h>

#include "data/TerrainData.hpp"
#include "data/TerrainSaveJob.hpp"
#include "events/EventDispatcher.hpp"
#include "events/terrain/TerrainAuthoringEvents.hpp"
#include "events/terrain/TerrainEvents.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

namespace
{
    // What TerrainService does with the commands, as far as the job can see it.
    struct FakeTerrainService
    {
        FakeTerrainService()
        {
            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.clear();
            dispatcher.registerQueryHandler<events::terrainAuthoring::IsTerrainSaveLockedQuery>(
                [this](const events::terrainAuthoring::IsTerrainSaveLockedQuery&) { return locked; });
            dispatcher.registerCommandHandler<events::terrain::SetTerrainSaveLockCommand>(
                [this](const events::terrain::SetTerrainSaveLockCommand& cmd) { locked = cmd.locked; });
            dispatcher.registerQueryHandler<events::terrain::GetTerrainDataQuery>(
                [this](const events::terrain::GetTerrainDataQuery&) -> std::optional<services::TerrainData>
                {
                    services::TerrainData data;
                    data.savePath = ownFile;
                    return data;
                });
            dispatcher.registerCommandHandler<events::terrain::PrepareTerrainSaveCommand>(
                [this](const events::terrain::PrepareTerrainSaveCommand& cmd)
                {
                    CHECK(locked);
                    preparedIncremental = cmd.incremental;
                    return prepare();
                });
            dispatcher.registerCommandHandler<events::terrain::SaveTerrainCommand>(
                [this](const events::terrain::SaveTerrainCommand& cmd)
                {
                    ++saves; // on a worker
                    savedIncremental = cmd.incremental;
                    return save();
                });
            dispatcher.registerCommandHandler<events::terrain::FlushTerrainSaveResultsCommand>(
                [this](const events::terrain::FlushTerrainSaveResultsCommand&)
                {
                    CHECK(locked); // nobody may change the terrain before its result is applied
                    ++flushes;
                    flush();
                });
        }

        ~FakeTerrainService() { events::EventDispatcher::instance().clear(); }
        FakeTerrainService(const FakeTerrainService&) = delete;
        FakeTerrainService& operator=(const FakeTerrainService&) = delete;

        std::function<bool()> prepare = [] { return true; };
        std::function<bool()> save = [] { return true; };
        std::function<void()> flush = [] {};
        std::string ownFile;
        bool locked = false;
        bool preparedIncremental = false;
        std::atomic<bool> savedIncremental{false};
        std::atomic<int> saves{0};
        int flushes = 0;
    };

    std::optional<bool> waitFor(services::TerrainSaveJob& job)
    {
        const auto end = std::chrono::steady_clock::now() + std::chrono::minutes(1);
        std::optional<bool> saved = job.poll();
        while (!saved && std::chrono::steady_clock::now() < end)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            saved = job.poll();
        }
        return saved;
    }

    constexpr services::EntityHandle kTerrain{7};
}

TEST_SUITE("TerrainSaveJob")
{
    TEST_CASE("terrain_save_job: the terrain is locked until the poll that finds the end")
    {
        FakeTerrainService service;
        services::TerrainSaveJob job;
        CHECK_FALSE(job.poll().has_value());

        bool expected = true;
        SUBCASE("saved") {}
        SUBCASE("not saved")
        {
            expected = false;
            service.save = [] { return false; };
        }
        REQUIRE(job.start(kTerrain, "hills.vfTerrain"));
        CHECK(job.isRunning());
        CHECK(service.locked);
        CHECK(service.flushes == 0);

        CHECK(waitFor(job) == expected);
        CHECK_FALSE(job.isRunning());
        CHECK_FALSE(service.locked);
        CHECK(service.saves == 1);
        CHECK(service.flushes == 1);
        CHECK_FALSE(job.poll().has_value()); // only once
        CHECK(service.flushes == 1);
    }

    TEST_CASE("terrain_save_job: a failed preparation writes nothing and unlocks")
    {
        FakeTerrainService service;
        SUBCASE("refused") { service.prepare = [] { return false; }; }
        SUBCASE("an error") { service.prepare = []() -> bool { throw std::runtime_error("no memory"); }; }
        SUBCASE("something else thrown") { service.prepare = []() -> bool { throw 1; }; }

        services::TerrainSaveJob job;
        CHECK_FALSE(job.start(kTerrain, "hills.vfTerrain"));
        CHECK_FALSE(job.isRunning());
        CHECK_FALSE(job.poll().has_value());
        CHECK(service.saves == 0);
        CHECK_FALSE(service.locked);

        service.prepare = [] { return true; };
        REQUIRE(job.start(kTerrain, "hills.vfTerrain"));
        CHECK(waitFor(job) == true);
    }

    TEST_CASE("terrain_save_job: an error in the save or in its result unlocks the terrain too")
    {
        FakeTerrainService service;
        bool expected = false;
        SUBCASE("in the save") { service.save = []() -> bool { throw std::runtime_error("disk full"); }; }
        SUBCASE("something else thrown") { service.save = []() -> bool { throw 1; }; }
        SUBCASE("in the result")
        {
            expected = true; // the file is written
            service.flush = [] { throw std::runtime_error("no component"); };
        }
        SUBCASE("something else thrown in the result")
        {
            expected = true;
            service.flush = [] { throw 1; };
        }
        services::TerrainSaveJob job;
        REQUIRE(job.start(kTerrain, "hills.vfTerrain"));
        CHECK(waitFor(job) == expected);
        CHECK(service.flushes == 1);
        CHECK_FALSE(service.locked);
        CHECK_FALSE(job.isRunning());
    }

    TEST_CASE("terrain_save_job: only one save at a time, and the refused one leaves the lock alone")
    {
        FakeTerrainService service;
        services::TerrainSaveJob job;
        SUBCASE("another save or load holds the lock")
        {
            service.locked = true;
            CHECK_FALSE(job.start(kTerrain, "hills.vfTerrain"));
            CHECK(service.saves == 0);
            CHECK(service.flushes == 0);
        }
        SUBCASE("its own save is running")
        {
            REQUIRE(job.start(kTerrain, "hills.vfTerrain"));
            CHECK_FALSE(job.start(kTerrain, "copy.vfTerrain"));
            CHECK(job.isRunning());
            CHECK(service.locked);
            CHECK(waitFor(job) == true);
            CHECK(service.saves == 1);
            CHECK(service.flushes == 1);
            return;
        }
        CHECK(service.locked);
    }

    TEST_CASE("terrain_save_job: only the terrain's own file is saved incrementally")
    {
        const std::filesystem::path folder = std::filesystem::temp_directory_path() /
            ("vertexforge-save-job-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(folder);
        const std::string own = (folder / "hills.vfTerrain").generic_string();
        const std::string other = (folder / "copy.vfTerrain").generic_string();
        for (const std::string& path : {own, other})
            std::ofstream(path) << "terrain";

        FakeTerrainService service;
        std::string target = own;
        bool incremental = false;
        SUBCASE("its own file")
        {
            service.ownFile = own;
            incremental = true;
        }
        SUBCASE("its own file, written another way")
        {
            service.ownFile = own;
            target = (folder / "." / "hills.vfTerrain").string();
            incremental = true;
        }
        SUBCASE("another terrain's file")
        {
            service.ownFile = own;
            target = other;
        }
        SUBCASE("a terrain without a file") {}

        services::TerrainSaveJob job;
        REQUIRE(job.start(kTerrain, target));
        CHECK(waitFor(job) == true);
        CHECK(service.preparedIncremental == incremental);
        CHECK(service.savedIncremental == incremental);
        std::error_code ec;
        std::filesystem::remove_all(folder, ec);
    }
}
