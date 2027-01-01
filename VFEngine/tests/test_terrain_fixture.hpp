#pragma once

// A real TerrainService for tests: test_terrain_world_mode.cpp (VK-1845, where it comes from), test_terrain_unsaved.cpp
// (VK-1977) and test_terrain_play_restore.cpp (VK-1978). CPU-only. Include it last, because it pulls <windows.h>.

#include <doctest.h>

#include "data/TerrainSaveJob.hpp"
#include "events/EventDispatcher.hpp"
#include "events/foliage/FoliageEvents.hpp"
#include "events/terrain/TerrainAuthoringEvents.hpp"
#include "events/terrain/TerrainEvents.hpp"
#include "events/terrain/TerrainStrokeEvents.hpp"
#include "events/vegetation/GrassEvents.hpp"
#include "events/world/WorldInspectionEvents.hpp"
#include "events/world/WorldSectorEvents.hpp"
#include "impl/scene/TerrainService.hpp"
#include <asset/AssetDatabase.hpp>
#include <math/Frustum.hpp>
#include <scene/SceneGraphSystem.hpp>
#include <terrain/TerrainFileAccess.hpp>
#include <terrain/TerrainSerializer.hpp>
#include <terrain/TerrainTile.hpp>
#include <world/WorldTypes.hpp>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace terrain_test
{
    inline constexpr float kTileSize = 32.0f;

    using PlantPaths = std::array<std::filesystem::path, 2>; // vegetation, foliage
    using TileMesh = std::array<terrain::TileLODData, terrain::TERRAIN_LOD_COUNT>;

    // Vertices that a rebuild writes again. Nothing else in the terrain uses this field.
    inline void markMesh(TileMesh& mesh)
    {
        for (terrain::TileLODData& lod : mesh)
        {
            for (auto& vertex : lod.vertices)
                vertex.boneIndices.x = 777;
        }
    }

    inline bool isMarked(const TileMesh& mesh)
    {
        return std::ranges::all_of(mesh, [](const terrain::TileLODData& lod)
        {
            return !lod.vertices.empty() && std::ranges::all_of(lod.vertices, [](const auto& vertex)
            {
                return vertex.boneIndices.x == 777;
            });
        });
    }

    inline bool sameSurface(const TileMesh& a, const TileMesh& b)
    {
        return std::ranges::equal(a, b, [](const terrain::TileLODData& left, const terrain::TileLODData& right)
        {
            return std::ranges::equal(left.vertices, right.vertices, [](const auto& one, const auto& other)
            {
                return glm::distance(one.position, other.position) < 0.01f &&
                       glm::distance(one.normal, other.normal) < 0.01f;
            });
        });
    }

    // Another program that holds a file without sharing it, such as a virus scanner.
    class FileLock
    {
    public:
        explicit FileLock(const std::filesystem::path& path)
            : handle(CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr))
        {
            REQUIRE(handle != INVALID_HANDLE_VALUE);
        }
        ~FileLock() { CloseHandle(handle); }
        FileLock(const FileLock&) = delete;
        FileLock& operator=(const FileLock&) = delete;

    private:
        HANDLE handle;
    };

    // Another program that holds the file from the moment a save has put it in place. Writing it works, reading does not.
    class UnreadableTerrain
    {
    public:
        explicit UnreadableTerrain(const std::string& path)
        {
            terrain::TerrainFileAccess access;
            access.locate = [path](const std::string& file) -> std::optional<terrain::TerrainFileLocation>
            {
                std::error_code ec;
                const uint64_t size = std::filesystem::file_size(file, ec);
                if (ec || file == path)
                    return std::nullopt;
                return terrain::TerrainFileLocation{file, 0, size};
            };
            access.readBytes = [](const std::string&) { return std::vector<uint8_t>{}; };
            access.exists = [](const std::string& file) { return std::filesystem::exists(file); };
            access.isArchiveMode = [] { return false; };
            REQUIRE(terrain::setTerrainFileAccess(std::move(access)));
        }
        ~UnreadableTerrain() { terrain::resetTerrainFileAccess(); }
        UnreadableTerrain(const UnreadableTerrain&) = delete;
        UnreadableTerrain& operator=(const UnreadableTerrain&) = delete;
    };

    struct PlantLocks
    {
        explicit PlantLocks(const PlantPaths& files) : vegetation(files[0]), foliage(files[1]) {}
        FileLock vegetation;
        FileLock foliage;
    };

    inline std::optional<bool> waitFor(services::TerrainSaveJob& job)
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

    inline std::string bytesOf(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), {}};
    }

    // One tile per sector, so a sector and its tile have the same coordinates.
    inline world::SectorConfig oneTileSectors()
    {
        return world::alignSectorConfigToTerrain(kTileSize, 1);
    }

    // Edits, saves and reads the terrain of a real TerrainService, through its handlers where there is one.
    struct TerrainOps
    {
        TerrainOps(services::TerrainService& terrainService, std::filesystem::path terrainFolder)
            : service(terrainService), folder(std::move(terrainFolder))
        {
        }

        // Tiles (-1, -1) (0, -1) (-1, 0) (0, 0).
        services::EntityHandle createTerrain()
        {
            services::TerrainCreationData creation;
            creation.tilesX = 2;
            creation.tilesZ = 2;
            creation.resolution = 0;
            creation.worldTileSize = kTileSize;
            creation.maxHeight = 100.0f;
            creation.minHeight = -10.0f;
            return keep(service.createTerrain(creation));
        }

        services::EntityHandle loadTerrain(const std::string& name = "hills")
        {
            events::terrain::LoadTerrainCommand cmd;
            cmd.path = terrainPath(name);
            return keep(events::EventDispatcher::instance().execute(cmd));
        }

        void saveTerrain(services::EntityHandle terrain) { REQUIRE(trySaveTerrain(terrain)); }

        [[nodiscard]] bool trySaveTerrain(services::EntityHandle terrain, const std::string& name = "hills")
        {
            events::terrainAuthoring::SaveTerrainsCommand cmd;
            cmd.requests = {{terrain, terrainPath(name)}};
            const auto outcomes = events::EventDispatcher::instance().execute(cmd);
            REQUIRE(outcomes.size() == 1);
            wasIncremental = outcomes[0].incremental;
            return outcomes[0].success;
        }

        // A full save, whatever has changed: what Save As does, here into any file.
        [[nodiscard]] bool trySaveWhole(services::EntityHandle terrain, const std::string& name = "hills")
        {
            auto& dispatcher = events::EventDispatcher::instance();
            setSaveLock(true);
            events::terrain::PrepareTerrainSaveCommand prepare;
            prepare.terrainEntity = terrain;
            events::terrain::SaveTerrainCommand save;
            save.terrainEntity = terrain;
            save.path = terrainPath(name);
            const bool saved = dispatcher.execute(prepare) && dispatcher.execute(save);
            unlockAfterSave();
            return saved;
        }

        // The editor's save: these two steps, a frame or more while the lock is held, then unlockAfterSave().
        void saveUnderLock(services::EntityHandle terrain)
        {
            auto& dispatcher = events::EventDispatcher::instance();
            setSaveLock(true);
            events::terrain::PrepareTerrainSaveCommand prepare;
            prepare.terrainEntity = terrain;
            REQUIRE(dispatcher.execute(prepare));
            events::terrain::SaveTerrainCommand save;
            save.terrainEntity = terrain;
            save.path = terrainPath("hills");
            REQUIRE(dispatcher.execute(save));
        }

        static void unlockAfterSave()
        {
            events::EventDispatcher::instance().execute(events::terrain::FlushTerrainSaveResultsCommand{});
            setSaveLock(false);
        }

        static void setSaveLock(bool locked)
        {
            events::terrain::SetTerrainSaveLockCommand lock;
            lock.locked = locked;
            events::EventDispatcher::instance().execute(lock);
        }

        [[nodiscard]] bool isSaveDirty(services::EntityHandle terrain)
        {
            return service.getTerrainData(terrain)->saveDirty;
        }

        [[nodiscard]] terrain::TerrainTile& tileAt(int32_t x, int32_t z)
        {
            const auto tiles = service.getAllLoadedTiles();
            const auto it = std::ranges::find_if(tiles, [&](const terrain::TerrainTile* tile)
            {
                return tile->coord.x == x && tile->coord.z == z;
            });
            REQUIRE(it != tiles.end());
            return **it;
        }

        // What undo and redo of a sculpt stroke do: one slope over the whole tile.
        void sculpt(services::EntityHandle terrain, int32_t tileX, int32_t tileZ, float slope)
        {
            events::terrain::StrokeTileState state;
            state.tileX = tileX;
            state.tileZ = tileZ;
            state.kinds = events::terrain::strokeKindBit(events::terrain::StrokeDataKind::Heights);
            const std::size_t side = service.getAllLoadedTiles().at(0)->config.getVertexCount();
            state.heightData.resize(side * side);
            for (std::size_t i = 0; i < state.heightData.size(); ++i)
                state.heightData[i] = slope * static_cast<float>(i);

            events::terrain::RestoreStrokeStateCommand cmd;
            cmd.entityId = terrain.id;
            cmd.tiles.push_back(std::move(state));
            events::EventDispatcher::instance().execute(cmd);
        }

        [[nodiscard]] std::vector<terrain::TileIndexEntry> tilesInFile(const std::string& name = "hills") const
        {
            terrain::TerrainFileHeader header;
            std::vector<terrain::TileIndexEntry> index;
            uint64_t offset = 0;
            REQUIRE(terrain::TerrainSerializer::readHeader(terrainPath(name), header, index, &offset));
            return index;
        }

        // Each tile with a slope of its own, and one incremental save per tile, so that the tiles lie at other places than
        // in a file that is written whole.
        void sculptAndSaveAll(services::EntityHandle terrain)
        {
            saveTerrain(terrain);
            for (const terrain::TileCoord& coord : allCoords)
            {
                sculpt(terrain, coord.x, coord.z, slopeOf(coord));
                tick();
                saveTerrain(terrain);
                REQUIRE(wasIncremental);
            }
        }

        [[nodiscard]] static float slopeOf(const terrain::TileCoord& coord)
        {
            return 0.05f + 0.01f * static_cast<float>(coord.x) + 0.02f * static_cast<float>(coord.z);
        }

        void checkSlopesInFile(const std::string& name = "hills") const
        {
            const auto index = tilesInFile(name);
            CHECK(index.size() == allCoords.size());
            for (const terrain::TileIndexEntry& entry : index)
            {
                CAPTURE(entry.coordX);
                CAPTURE(entry.coordZ);
                std::vector<float> heights;
                REQUIRE(terrain::TerrainSerializer::readTileHeights(terrainPath(name), entry, heights));
                REQUIRE_FALSE(heights.empty());
                CHECK(heights.back() == doctest::Approx(slopeOf({entry.coordX, entry.coordZ}) *
                                                        static_cast<float>(heights.size() - 1)).epsilon(0.01));
            }
        }

        [[nodiscard]] terrain::TileIndexEntry entryInFile(int32_t x, int32_t z) const
        {
            const auto index = tilesInFile();
            const auto it = std::ranges::find_if(index, [&](const terrain::TileIndexEntry& entry)
            {
                return entry.coordX == x && entry.coordZ == z;
            });
            REQUIRE(it != index.end());
            return *it;
        }

        void writeTerrainFile(const std::string& bytes) const
        {
            std::ofstream(terrainPath(), std::ios::binary | std::ios::trunc) << bytes;
        }

        [[nodiscard]] TileMesh meshInFile(int32_t x, int32_t z, const std::string& name = "hills") const
        {
            for (const terrain::TileIndexEntry& entry : tilesInFile(name))
            {
                if (entry.coordX != x || entry.coordZ != z)
                    continue;
                TileMesh mesh;
                REQUIRE(terrain::TerrainSerializer::readTileLODData(terrainPath(name), entry, mesh));
                return mesh;
            }
            FAIL("the file does not hold the tile");
            return {};
        }

        // One billboard and one foliage mesh.
        static void plant(int32_t tileX, int32_t tileZ)
        {
            events::vegetation::AddBillboardInstancesToTileCommand billboard;
            billboard.tileX = tileX;
            billboard.tileZ = tileZ;
            billboard.instances.resize(1);
            events::EventDispatcher::instance().execute(billboard);

            events::foliage::AddFoliageInstancesToTileCommand foliage;
            foliage.tileX = tileX;
            foliage.tileZ = tileZ;
            foliage.instances.resize(1);
            events::EventDispatcher::instance().execute(foliage);
        }

        static void eraseAllPlants()
        {
            events::EventDispatcher::instance().execute(events::vegetation::ClearAllBillboardInstancesCommand{});
            events::EventDispatcher::instance().execute(events::foliage::ClearAllFoliageInstancesCommand{});
        }

        static void checkPlants(int32_t tileX, int32_t tileZ, std::size_t expected)
        {
            events::vegetation::GetTileBillboardInstancesQuery billboards;
            billboards.tileX = tileX;
            billboards.tileZ = tileZ;
            CHECK(events::EventDispatcher::instance().query(billboards).size() == expected);

            events::foliage::GetTileFoliageInstancesQuery foliage;
            foliage.tileX = tileX;
            foliage.tileZ = tileZ;
            CHECK(events::EventDispatcher::instance().query(foliage).size() == expected);
        }

        // What undo and redo of a stroke do.
        static void setVegetation(int32_t tileX, int32_t tileZ, std::size_t count)
        {
            events::vegetation::SetTileBillboardInstancesCommand cmd;
            cmd.tileX = tileX;
            cmd.tileZ = tileZ;
            cmd.instances.resize(count);
            events::EventDispatcher::instance().execute(cmd);
        }

        static void setFoliage(int32_t tileX, int32_t tileZ, std::size_t count)
        {
            events::foliage::SetTileFoliageInstancesCommand cmd;
            cmd.tileX = tileX;
            cmd.tileZ = tileZ;
            cmd.instances.resize(count);
            events::EventDispatcher::instance().execute(cmd);
        }

        static void checkCanEditPlants(int32_t tileX, int32_t tileZ, bool expected)
        {
            events::vegetation::CanEditTileBillboardInstancesQuery vegetation;
            vegetation.tileX = tileX;
            vegetation.tileZ = tileZ;
            CHECK(events::EventDispatcher::instance().query(vegetation) == expected);

            events::foliage::CanEditTileFoliageInstancesQuery foliage;
            foliage.tileX = tileX;
            foliage.tileZ = tileZ;
            CHECK(events::EventDispatcher::instance().query(foliage) == expected);
        }

        [[nodiscard]] std::filesystem::path fileBesideTerrain(const std::string& name) const { return folder / name; }

        [[nodiscard]] PlantPaths plantFiles(const std::string& terrainName = "hills",
                                            const std::string& tile = "tile_0_0") const
        {
            return {folder / (terrainName + "_vegetation") / (tile + ".vfVegInstances"),
                    folder / (terrainName + "_foliage") / (tile + ".vfFoliage")};
        }

        // The once-per-frame terrain tick.
        void tick(const glm::vec3& camera = glm::vec3{0.0f}) { service.getRawVisibleTiles(math::Frustum{}, camera); }

        [[nodiscard]] bool hasTile(int32_t x, int32_t z)
        {
            const auto tiles = service.getAllLoadedTiles();
            return std::ranges::any_of(tiles, [&](const terrain::TerrainTile* tile)
            {
                return tile->coord.x == x && tile->coord.z == z;
            });
        }

        [[nodiscard]] std::size_t tileCount() { return service.getAllLoadedTiles().size(); }

        [[nodiscard]] static uint32_t pendingActions()
        {
            return events::EventDispatcher::instance().query(
                events::terrain::GetPendingSectorTileActionCountQuery{});
        }

        [[nodiscard]] static bool isStreaming(services::EntityHandle terrain)
        {
            events::terrain::IsTerrainStreamingEnabledQuery query;
            query.terrainEntity = terrain;
            return events::EventDispatcher::instance().query(query);
        }

        static void setStreaming(services::EntityHandle terrain)
        {
            events::terrain::SetTerrainStreamingConfigCommand config;
            config.terrainEntity = terrain;
            config.loadRadius = 300.0f;
            config.unloadRadius = 400.0f;
            config.maxLoadsPerFrame = 2;
            config.maxUnloadsPerFrame = 3;
            events::EventDispatcher::instance().execute(config);

            events::terrain::SetTerrainStreamingEnabledCommand enable;
            enable.terrainEntity = terrain;
            enable.enabled = true;
            events::EventDispatcher::instance().execute(enable);
        }

        static void checkStreamingSettings(services::EntityHandle terrain)
        {
            CHECK(isStreaming(terrain));
            events::terrain::GetTerrainStreamingConfigQuery query;
            query.terrainEntity = terrain;
            const auto config = events::EventDispatcher::instance().query(query);
            CHECK(config.loadRadius == 300.0f);
            CHECK(config.unloadRadius == 400.0f);
            CHECK(config.maxLoadsPerFrame == 2);
            CHECK(config.maxUnloadsPerFrame == 3);
        }

        [[nodiscard]] std::string terrainPath(const std::string& name = "hills") const
        {
            return (folder / (name + ".vfTerrain")).generic_string();
        }

        static inline const std::array<terrain::TileCoord, 4> allCoords{{{-1, -1}, {0, -1}, {-1, 0}, {0, 0}}};

        services::EntityHandle keep(services::EntityHandle terrain)
        {
            REQUIRE(terrain.isValid());
            terrains.push_back(terrain);
            return terrain;
        }

        services::TerrainService& service;
        std::filesystem::path folder; // of the terrain files
        std::vector<services::EntityHandle> terrains;
        bool wasIncremental = false; // the last save
    };

    // A terrain and the notifications of a world, without the service of the world. A terrain is deleted before the service
    // that owns its grid.
    struct TerrainWorldFixture : TerrainOps
    {
        TerrainWorldFixture() : TerrainOps(ownService, makeFolder())
        {
            asset::AssetDatabase::instance().clear();

            auto& dispatcher = events::EventDispatcher::instance();
            dispatcher.clear();
            service.registerEventHandlers();
            dispatcher.registerQueryHandler<events::world::IsWorldModeQuery>(
                [this](const events::world::IsWorldModeQuery&) { return worldMode; });
            dispatcher.registerQueryHandler<events::world::GetSectorConfigQuery>(
                [](const events::world::GetSectorConfigQuery&) { return oneTileSectors(); });
            dispatcher.registerQueryHandler<events::world::GetWorldStreamingStatsQuery>(
                [](const events::world::GetWorldStreamingStatsQuery&) { return world::SectorStreamingConfig{}; });
            dispatcher.registerQueryHandler<events::world::GetLoadedSectorCoordsQuery>(
                [this](const events::world::GetLoadedSectorCoordsQuery&) { return loadedSectors; });
        }

        ~TerrainWorldFixture()
        {
            for (const services::EntityHandle terrain : terrains)
                service.deleteTerrain(terrain); // refuses one that is already gone
            events::EventDispatcher::instance().clear(); // the service leaves its subscriptions behind
            std::error_code ec;
            std::filesystem::remove_all(folder, ec);
        }

        TerrainWorldFixture(const TerrainWorldFixture&) = delete;
        TerrainWorldFixture& operator=(const TerrainWorldFixture&) = delete;

        void unloadTile(int32_t x, int32_t z)
        {
            deactivateSector({x, z});
            tick();
            REQUIRE_FALSE(hasTile(x, z));
        }

        void openWorld()
        {
            worldMode = true;
            events::EventDispatcher::instance().publish(events::world::WorldLoadedNotification{});
        }

        void closeWorld()
        {
            worldMode = false;
            events::EventDispatcher::instance().publish(events::world::WorldClosedNotification{});
        }

        void activateSector(const world::SectorCoord& coord)
        {
            events::world::SectorActivatedNotification notification;
            notification.coord = coord;
            notification.sectorConfig = oneTileSectors();
            events::EventDispatcher::instance().publish(notification);
        }

        void deactivateSector(const world::SectorCoord& coord)
        {
            events::world::SectorDeactivatedNotification notification;
            notification.coord = coord;
            notification.sectorConfig = oneTileSectors();
            events::EventDispatcher::instance().publish(notification);
        }

        std::shared_ptr<scene::SceneGraphSystem> sceneGraph = std::make_shared<scene::SceneGraphSystem>();
        services::TerrainService ownService{sceneGraph};
        bool worldMode = false;
        std::vector<world::SectorCoord> loadedSectors;

    private:
        static std::filesystem::path makeFolder()
        {
            static std::atomic<uint32_t> sequence{0};
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            const std::filesystem::path folder =
                std::filesystem::temp_directory_path() /
                ("vertexforge-terrain-" + std::to_string(stamp) + "-" + std::to_string(sequence.fetch_add(1)));
            std::filesystem::create_directories(folder);
            return folder;
        }
    };
}
