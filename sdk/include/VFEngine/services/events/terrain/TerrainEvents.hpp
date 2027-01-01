#pragma once
#include "../EventTypes.hpp"
#include "../../data/EntityHandle.hpp"
#include "../../data/TerrainAuthoringData.hpp"
#include "../../data/TerrainData.hpp"
#include "terrain/TerrainHeightAtResult.hpp"
#include "terrain/TerrainLayerWeightResult.hpp"
#include "asset/AssetRef.hpp"
#include <glm/glm.hpp>
#include <optional>
#include <vector>

namespace events::terrain
{
    struct CreateTerrainCommand : ICommand<services::EntityHandle>
    {
        services::TerrainCreationData config;

        std::string_view getName() const override { return "CreateTerrain"; }
    };

    struct DeleteTerrainCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;

        std::string_view getName() const override { return "DeleteTerrain"; }
    };

    struct GetTerrainDataQuery : IQuery<std::optional<services::TerrainData>>
    {
        services::EntityHandle entity;

        std::string_view getName() const override { return "GetTerrainData"; }
    };

    struct GetActiveTerrainTileSizeQuery : IQuery<float>
    {
        std::string_view getName() const override { return "GetActiveTerrainTileSize"; }
    };

    // Number of sector-driven terrain tile load/unload actions still queued
    // (world mode); 0 means terrain has caught up with sector streaming
    struct GetPendingSectorTileActionCountQuery : IQuery<uint32_t>
    {
        std::string_view getName() const override { return "GetPendingSectorTileActionCount"; }
    };

    struct HasTerrainComponentQuery : IQuery<bool>
    {
        services::EntityHandle entity;

        std::string_view getName() const override { return "HasTerrainComponent"; }
    };

    // VK-1978. Play starts: a terrain with unsaved work outlives the scene from now on.
    struct KeepUnsavedTerrainCommand : ICommand<>
    {
        std::string_view getName() const override { return "KeepUnsavedTerrain"; }
    };

    // The scene from before Play is back. Gives such a terrain to its entity again, without what the game did to it, and
    // returns these entities: their files must not be loaded over them. Empty in Play and when nothing was kept.
    struct TakeBackUnsavedTerrainCommand : ICommand<std::vector<services::EntityHandle>>
    {
        std::string_view getName() const override { return "TakeBackUnsavedTerrain"; }
    };

    struct HasTerrainTileComponentQuery : IQuery<bool>
    {
        services::EntityHandle entity;

        std::string_view getName() const override { return "HasTerrainTileComponent"; }
    };

    struct GetTerrainTileDataQuery : IQuery<std::optional<services::TerrainTileData>>
    {
        services::EntityHandle entity;

        std::string_view getName() const override { return "GetTerrainTileData"; }
    };


    struct TerrainCreatedNotification : INotification
    {
        services::EntityHandle terrainEntity;
        services::TerrainCreationData config;

        std::string_view getName() const override { return "TerrainCreated"; }
    };

    struct TerrainDeletedNotification : INotification
    {
        services::EntityHandle terrainEntity;

        std::string_view getName() const override { return "TerrainDeleted"; }
    };

    struct SetTerrainMaterialPathCommand : ICommand<>
    {
        services::EntityHandle terrainEntity;
        std::string materialPath;

        std::string_view getName() const override { return "SetTerrainMaterialPath"; }
    };

    struct SaveWeightMapsCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        std::string path;

        std::string_view getName() const override { return "SaveWeightMaps"; }
    };

    struct LoadWeightMapsCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        std::string path;

        std::string_view getName() const override { return "LoadWeightMaps"; }
    };

    // VK-1614 world-anchored wetness/snow mask (R = wetness, G = snow), stored as a `.vfImage`.
    // Create snapshots the terrain's current world bounds into the mask's AUTHORED rect, once.
    struct CreateSurfaceMaskCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        uint32_t resolution = 1024;

        std::string_view getName() const override { return "CreateSurfaceMask"; }
    };

    struct LoadSurfaceMaskCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        std::string path;

        std::string_view getName() const override { return "LoadSurfaceMask"; }
    };

    struct SaveSurfaceMaskCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        std::string path;

        std::string_view getName() const override { return "SaveSurfaceMask"; }
    };

    // VK-1648. Every surface-mask event carries its terrain, because the service holds ONE mask
    // and remembers which terrain owns it (TerrainService::surfaceMaskOwner). Without the entity
    // the panel drawn for terrain B reports and clears terrain A's mask — including blanking A's
    // TerrainComponent.surfaceMaskPath, which loses the artist's painted puddles on the next scene
    // save. Handlers no-op when the entity is not the current owner.
    struct ClearSurfaceMaskCommand : ICommand<>
    {
        services::EntityHandle terrainEntity;

        std::string_view getName() const override { return "ClearSurfaceMask"; }
    };

    // Has a mask been created/loaded this session FOR THIS TERRAIN? Drives the editor's
    // paint-target availability.
    struct HasSurfaceMaskQuery : IQuery<bool>
    {
        services::EntityHandle terrainEntity;

        std::string_view getName() const override { return "HasSurfaceMask"; }
    };

    // Writes what PrepareTerrainSaveCommand has collected, on any thread. False also when the terrain is written but one of
    // its vegetation or foliage files is not. It then stays marked as unsaved.
    struct SaveTerrainCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        std::string path;

        std::string_view getName() const override { return "SaveTerrain"; }
    };

    struct LoadTerrainCommand : ICommand<services::EntityHandle>
    {
        std::string path;
        asset::AssetRef terrainRef;

        std::string_view getName() const override { return "LoadTerrain"; }
    };

    struct SetTerrainSaveLockCommand : ICommand<>
    {
        bool locked = false;

        std::string_view getName() const override { return "SetTerrainSaveLock"; }
    };

    // VK-1648. Applies whatever a finished save worker parked for the main thread — the component's
    // savePath/terrainRef/bounds, and the TerrainSavedNotification. SaveTerrainCommand is dispatched
    // on a JobSystem worker (TerrainSaveJob), and TerrainComponent is main-thread state:
    // terrainRef owns a std::string that ScenePersistenceService and SceneSerializeLights resolve
    // while a save is in flight. Dispatch this from the main thread once the save future is ready.
    struct FlushTerrainSaveResultsCommand : ICommand<>
    {
        std::string_view getName() const override { return "FlushTerrainSaveResults"; }
    };

    // VK-1646. True when this terrain claimed a `.vfterrainlayers` sidecar that could not be
    // loaded — missing, corrupt, or written for a different generation of the terrain file. The
    // terrain still renders from its flattened heights; only layer authoring is refused.
    //
    // A query rather than a TerrainComponent field on purpose: TerrainComponent is consumed across
    // Graphics, Serialization and World, and this concerns the editor alone.
    struct IsHeightLayerEditingLockedQuery : IQuery<bool>
    {
        std::string_view getName() const override { return "IsHeightLayerEditingLocked"; }
    };

    // VK-1647. What a wide layer invalidation still owes. Polled per frame rather than pushed,
    // matching GetBakeProgressQuery and the volumetric bake: the work is drained by the terrain
    // tick, so there is no natural moment to publish from and a poll cannot fall behind.
    //
    // Hiding, showing, reordering or deleting a layer over a large map invalidates its whole
    // affected set; the recompose itself is synchronous, but the geometry those tiles need is
    // rebuilt eight per frame, so a 1,000-tile stack takes seconds of wall clock to settle.
    struct GetHeightLayerRecomposeProgressQuery : IQuery<services::HeightLayerRecomposeProgress>
    {
        std::string_view getName() const override { return "GetHeightLayerRecomposeProgress"; }
    };

    // After a change of something that every terrain saves and no terrain owns, such as the billboard palette.
    struct MarkTerrainsUnsavedCommand : ICommand<>
    {
        std::string_view getName() const override { return "MarkTerrainsUnsaved"; }
    };

    struct PrepareTerrainSaveCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        bool incremental = false; // only into the terrain's own file

        std::string_view getName() const override { return "PrepareTerrainSave"; }
    };

    struct TerrainSavedNotification : INotification
    {
        services::EntityHandle terrainEntity;
        std::string path;

        std::string_view getName() const override { return "TerrainSaved"; }
    };

    struct SetTerrainColliderPropertiesCommand : ICommand<>
    {
        services::EntityHandle entity;
        uint8_t collisionLayer = 0;
        float friction = 0.5f;
        float restitution = 0.0f;

        std::string_view getName() const override { return "SetTerrainColliderProperties"; }
    };

    struct BeginCreateTerrainCommand : ICommand<bool>
    {
        services::TerrainCreationData config;

        std::string_view getName() const override { return "BeginCreateTerrain"; }
    };

    struct PollCreateTerrainCommand : ICommand<services::TerrainCreationPollResult>
    {
        std::string_view getName() const override { return "PollCreateTerrain"; }
    };

    struct TerrainCreationProgressNotification : INotification
    {
        float progress = 0.0f;
        std::string stage;

        std::string_view getName() const override { return "TerrainCreationProgress"; }
    };

    // Replaces the open terrains. A refused load leaves them as they are.
    struct BeginTerrainLoadCommand : ICommand<services::TerrainLoadOutcome>
    {
        std::string path;

        std::string_view getName() const override { return "BeginTerrainLoad"; }
    };

    struct TerrainLoadStartedNotification : INotification
    {
        std::string path;

        std::string_view getName() const override { return "TerrainLoadStarted"; }
    };

    struct TerrainLoadedNotification : INotification
    {
        services::EntityHandle terrainEntity;
        std::string path;

        std::string_view getName() const override { return "TerrainLoaded"; }
    };

    struct TerrainHeightfieldResult
    {
        float worldOriginX = 0.0f;
        float worldOriginZ = 0.0f;
        float tileWorldSize = 32.0f;
        float vertexSpacing = 1.0f;
        int32_t gridCountX = 0;
        int32_t gridCountZ = 0;
        uint32_t verticesPerTile = 33;
        std::vector<float> heights; // packed tile-by-tile, row-major (Z outer, X inner)
        // VK-1605: one flag per grid cell (gridCountZ * gridCountX, same indexing as `heights`),
        // non-zero where a tile with real height data exists. Tiles that are absent or not yet
        // streamed are zero-filled in `heights` and would otherwise be indistinguishable from a
        // genuine sea-level beach — which kills the shoreline waves over a hole in the grid.
        std::vector<uint8_t> tileValid;
        bool valid = false;
    };

    struct GetTerrainHeightfieldQuery : IQuery<TerrainHeightfieldResult>
    {
        std::string_view getName() const override { return "GetTerrainHeightfield"; }
    };

    struct GetTerrainHeightAtQuery : IQuery<::terrain::TerrainHeightAtResult>
    {
        float worldX = 0.0f;
        float worldZ = 0.0f;
        std::string_view getName() const override { return "GetTerrainHeightAt"; }
    };

    struct GetTerrainLayerWeightsAtQuery : IQuery<::terrain::TerrainLayerWeightsAtResult>
    {
        float worldX = 0.0f;
        float worldZ = 0.0f;
        std::string_view getName() const override { return "GetTerrainLayerWeightsAt"; }
    };

    struct GetTerrainLayerWeightsBatchQuery
        : IQuery<std::vector<::terrain::TerrainLayerWeightsAtResult>>
    {
        // World-space XZ positions. Results preserve this vector's size and order.
        std::vector<glm::vec2> positions;
        std::string_view getName() const override { return "GetTerrainLayerWeightsBatch"; }
    };

    struct TerrainTileGeometryInfo
    {
        int32_t coordX = 0;
        int32_t coordZ = 0;
        glm::vec3 worldOrigin{0.0f};
        float tileSize = 32.0f;
        int firstVertexIndex = 0; // Vertex index (not float index)
        int vertexCount = 0;
        int firstTriangleIndex = 0; // Triangle index (not int index)
        int triangleCount = 0;
    };

    struct TerrainBakeGeometryResult
    {
        std::vector<float> vertices; // Flat: x,y,z,x,y,z,...
        std::vector<int> triangles; // Index triplets
        std::vector<TerrainTileGeometryInfo> tileInfos;
        std::vector<TerrainTileGeometryInfo> unreadableTiles; // no geometry: their ground is not known
    };

    struct GetTerrainBakeGeometryQuery : IQuery<TerrainBakeGeometryResult>
    {
        std::string_view getName() const override { return "GetTerrainBakeGeometry"; }
    };

    struct TerrainMaterialCompiledNotification : INotification
    {
        std::string_view getName() const override { return "TerrainMaterialCompiled"; }
    };

    struct AddTerrainTileCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        int32_t tileX = 0;
        int32_t tileZ = 0;

        std::string_view getName() const override { return "AddTerrainTile"; }
    };

    struct RemoveTerrainTileCommand : ICommand<bool>
    {
        services::EntityHandle terrainEntity;
        int32_t tileX = 0;
        int32_t tileZ = 0;

        std::string_view getName() const override { return "RemoveTerrainTile"; }
    };

    struct TerrainTileAddedNotification : INotification
    {
        services::EntityHandle terrainEntity;
        int32_t tileX = 0;
        int32_t tileZ = 0;
        bool isStreamed = false; // true when added by streaming, false when user-initiated

        std::string_view getName() const override { return "TerrainTileAdded"; }
    };

    struct TerrainTileRemovedNotification : INotification
    {
        services::EntityHandle terrainEntity;
        int32_t tileX = 0;
        int32_t tileZ = 0;
        bool isStreamed = false; // true when removed by streaming, false when user-initiated

        std::string_view getName() const override { return "TerrainTileRemoved"; }
    };

    struct SetTerrainStreamingEnabledCommand : ICommand<>
    {
        services::EntityHandle terrainEntity;
        bool enabled = false;

        std::string_view getName() const override { return "SetTerrainStreamingEnabled"; }
    };

    struct StreamingConfigData
    {
        float loadRadius = 512.0f;
        float unloadRadius = 640.0f;
        int maxLoadsPerFrame = 4;
        int maxUnloadsPerFrame = 4;
    };

    struct SetTerrainStreamingConfigCommand : ICommand<>
    {
        services::EntityHandle terrainEntity;
        float loadRadius = 512.0f;
        float unloadRadius = 640.0f;
        int maxLoadsPerFrame = 4;
        int maxUnloadsPerFrame = 4;

        std::string_view getName() const override { return "SetTerrainStreamingConfig"; }
    };

    struct GetTerrainStreamingConfigQuery : IQuery<StreamingConfigData>
    {
        services::EntityHandle terrainEntity;

        std::string_view getName() const override { return "GetTerrainStreamingConfig"; }
    };

    struct IsTerrainStreamingEnabledQuery : IQuery<bool>
    {
        services::EntityHandle terrainEntity;

        std::string_view getName() const override { return "IsTerrainStreamingEnabled"; }
    };

    struct LoadAllTilesCommand : ICommand<>
    {
        services::EntityHandle terrainEntity;

        std::string_view getName() const override { return "LoadAllTiles"; }
    };

}
