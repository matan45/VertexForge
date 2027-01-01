#include "NavmeshAdapter.hpp"
#include "NavmeshSolids.hpp"

#include <Recast.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>

#include <cstring>
#include <cmath>
#include <glm/glm.hpp>

#include "print/Log.hpp"
namespace core
{
    static rcConfig createRecastConfig(const types::NavmeshBakeSettings& settings,
                                        const float* bmin, const float* bmax)
    {
        rcConfig cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.cs = settings.cellSize;
        cfg.ch = settings.cellHeight;
        cfg.walkableSlopeAngle = settings.agentMaxSlope;
        cfg.walkableHeight = static_cast<int>(ceilf(settings.agentHeight / cfg.ch));
        cfg.walkableClimb = static_cast<int>(floorf(settings.agentMaxClimb / cfg.ch));
        cfg.walkableRadius = static_cast<int>(ceilf(settings.agentRadius / cfg.cs));
        cfg.maxEdgeLen = static_cast<int>(settings.edgeMaxLen / cfg.cs);
        cfg.maxSimplificationError = settings.edgeMaxError;
        cfg.minRegionArea = settings.regionMinSize * settings.regionMinSize;
        cfg.mergeRegionArea = settings.regionMergeSize * settings.regionMergeSize;
        cfg.maxVertsPerPoly = settings.vertsPerPoly;
        cfg.detailSampleDist = settings.detailSampleDist < 0.9f ? 0 : cfg.cs * settings.detailSampleDist;
        cfg.detailSampleMaxError = cfg.ch * settings.detailSampleMaxError;
        rcVcopy(cfg.bmin, bmin);
        rcVcopy(cfg.bmax, bmax);
        rcCalcGridSize(cfg.bmin, cfg.bmax, cfg.cs, &cfg.width, &cfg.height);
        return cfg;
    }

    static rcHeightfield* rasterizeGeometry(rcContext& ctx, const rcConfig& cfg,
                                             const float* verts, int nVerts,
                                             const int* tris, int nTris)
    {
        rcHeightfield* solid = rcAllocHeightfield();
        if (!solid || !rcCreateHeightfield(&ctx, *solid, cfg.width, cfg.height,
                                            cfg.bmin, cfg.bmax, cfg.cs, cfg.ch))
        {
            vfLogError("NavmeshAdapter: Failed to create heightfield");
            rcFreeHeightField(solid);
            return nullptr;
        }

        std::vector<unsigned char> triAreas(nTris, 0);
        rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, verts, nVerts, tris, nTris, triAreas.data());
        if (!rcRasterizeTriangles(&ctx, verts, nVerts, tris, triAreas.data(), nTris, *solid, cfg.walkableClimb))
        {
            vfLogError("NavmeshAdapter: Failed to rasterize triangles");
            rcFreeHeightField(solid);
            return nullptr;
        }

        rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *solid);
        rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *solid);
        rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *solid);
        return solid;
    }

    static rcCompactHeightfield* buildCompactField(rcContext& ctx, const rcConfig& cfg,
                                                    rcHeightfield& solid,
                                                    const std::vector<navigation::NavmeshSolid>& solids,
                                                    const std::vector<navigation::NavmeshAreaModifier>& areaModifiers)
    {
        rcCompactHeightfield* chf = rcAllocCompactHeightfield();
        if (!chf || !rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, solid, *chf))
        {
            vfLogError("NavmeshAdapter: Failed to build compact heightfield");
            rcFreeCompactHeightfield(chf);
            return nullptr;
        }

        blockGroundInSolids(*chf, solids);
        if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *chf))
        {
            vfLogError("NavmeshAdapter: Failed to erode walkable area");
            rcFreeCompactHeightfield(chf);
            return nullptr;
        }

        // Apply area modifier volumes
        for (const auto& modifier : areaModifiers)
        {
            if (modifier.shape == 0) // Box
            {
                float bmin[3] = {
                    modifier.position.x - modifier.halfSize.x,
                    modifier.position.y - modifier.halfSize.y,
                    modifier.position.z - modifier.halfSize.z
                };
                float bmax[3] = {
                    modifier.position.x + modifier.halfSize.x,
                    modifier.position.y + modifier.halfSize.y,
                    modifier.position.z + modifier.halfSize.z
                };
                rcMarkBoxArea(&ctx, bmin, bmax, modifier.areaType, *chf);
            }
            else // Cylinder
            {
                float pos[3] = {modifier.position.x, modifier.position.y, modifier.position.z};
                rcMarkCylinderArea(&ctx, pos, modifier.halfSize.x, modifier.halfSize.y * 2.0f,
                                    modifier.areaType, *chf);
            }
        }

        if (!rcBuildDistanceField(&ctx, *chf))
        {
            vfLogError("NavmeshAdapter: Failed to build distance field");
            rcFreeCompactHeightfield(chf);
            return nullptr;
        }

        // borderSize MUST match the expanded rasterization border (cfg.borderSize):
        // rcBuildRegions stores it into chf.borderSize, which rcBuildContours uses to
        // crop the tile to its real bounds and mark the boundary/portal vertices.
        // Passing 0 here leaves tiles un-stitched, so crowd agents can never path
        // across a tile boundary (VK-1382).
        if (!rcBuildRegions(&ctx, *chf, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea))
        {
            vfLogError("NavmeshAdapter: Failed to build regions");
            rcFreeCompactHeightfield(chf);
            return nullptr;
        }

        return chf;
    }

    static bool buildPolyMeshes(rcContext& ctx, const rcConfig& cfg,
                                 rcCompactHeightfield& chf,
                                 rcPolyMesh*& outPmesh, rcPolyMeshDetail*& outDmesh)
    {
        rcContourSet* cset = rcAllocContourSet();
        if (!cset || !rcBuildContours(&ctx, chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *cset))
        {
            vfLogError("NavmeshAdapter: Failed to build contours");
            rcFreeContourSet(cset);
            return false;
        }

        outPmesh = rcAllocPolyMesh();
        if (!outPmesh || !rcBuildPolyMesh(&ctx, *cset, cfg.maxVertsPerPoly, *outPmesh))
        {
            vfLogError("NavmeshAdapter: Failed to build polygon mesh");
            rcFreeContourSet(cset);
            rcFreePolyMesh(outPmesh);
            outPmesh = nullptr;
            return false;
        }

        outDmesh = rcAllocPolyMeshDetail();
        if (!outDmesh || !rcBuildPolyMeshDetail(&ctx, *outPmesh, chf,
                                                  cfg.detailSampleDist, cfg.detailSampleMaxError, *outDmesh))
        {
            vfLogError("NavmeshAdapter: Failed to build detail mesh");
            rcFreeContourSet(cset);
            rcFreePolyMesh(outPmesh);
            rcFreePolyMeshDetail(outDmesh);
            outPmesh = nullptr;
            outDmesh = nullptr;
            return false;
        }

        rcFreeContourSet(cset);
        return true;
    }

    struct DetourBuildInput
    {
        const rcConfig* cfg;
        const types::NavmeshBakeSettings* settings;
        rcPolyMesh* pmesh;
        rcPolyMeshDetail* dmesh;
        int tileX = 0;
        int tileZ = 0;
        int tileLayer = 0;
        const navigation::NavmeshOffMeshConnections* offMeshLinks = nullptr;
    };

    struct DetourBuildResult
    {
        unsigned char* navData = nullptr;
        int navDataSize = 0;
        explicit operator bool() const { return navData != nullptr; }
    };

    static DetourBuildResult createDetourData(const DetourBuildInput& input)
    {
        auto& pmesh = *input.pmesh;
        auto& dmesh = *input.dmesh;

        for (int i = 0; i < pmesh.npolys; ++i)
        {
            // Remap RC_WALKABLE_AREA (63) to NAVMESH_AREA_GROUND (0)
            if (pmesh.areas[i] == RC_WALKABLE_AREA)
                pmesh.areas[i] = 0;
            pmesh.flags[i] = 1;
        }

        dtNavMeshCreateParams params;
        memset(&params, 0, sizeof(params));
        params.verts = pmesh.verts;
        params.vertCount = pmesh.nverts;
        params.polys = pmesh.polys;
        params.polyAreas = pmesh.areas;
        params.polyFlags = pmesh.flags;
        params.polyCount = pmesh.npolys;
        params.nvp = pmesh.nvp;
        params.detailMeshes = dmesh.meshes;
        params.detailVerts = dmesh.verts;
        params.detailVertsCount = dmesh.nverts;
        params.detailTris = dmesh.tris;
        params.detailTriCount = dmesh.ntris;
        params.walkableHeight = input.settings->agentHeight;
        params.walkableRadius = input.settings->agentRadius;
        params.walkableClimb = input.settings->agentMaxClimb;
        rcVcopy(params.bmin, pmesh.bmin);
        rcVcopy(params.bmax, pmesh.bmax);
        params.cs = input.cfg->cs;
        params.ch = input.cfg->ch;
        params.buildBvTree = true;
        params.tileX = input.tileX;
        params.tileY = input.tileZ;
        params.tileLayer = input.tileLayer;

        // Off-mesh connections
        std::vector<float> offMeshVerts;
        std::vector<float> offMeshRad;
        std::vector<unsigned char> offMeshDir;
        std::vector<unsigned char> offMeshAreas;
        std::vector<unsigned short> offMeshFlags;
        std::vector<unsigned int> offMeshIDs;

        if (input.offMeshLinks && !input.offMeshLinks->empty())
        {
            int count = static_cast<int>(input.offMeshLinks->connections.size());
            offMeshVerts.resize(count * 6);
            offMeshRad.resize(count);
            offMeshDir.resize(count);
            offMeshAreas.resize(count);
            offMeshFlags.resize(count);
            offMeshIDs.resize(count);

            for (int i = 0; i < count; ++i)
            {
                const auto& conn = input.offMeshLinks->connections[i];
                offMeshVerts[i * 6 + 0] = conn.start.x;
                offMeshVerts[i * 6 + 1] = conn.start.y;
                offMeshVerts[i * 6 + 2] = conn.start.z;
                offMeshVerts[i * 6 + 3] = conn.end.x;
                offMeshVerts[i * 6 + 4] = conn.end.y;
                offMeshVerts[i * 6 + 5] = conn.end.z;
                offMeshRad[i] = conn.radius;
                offMeshDir[i] = conn.direction;
                offMeshAreas[i] = conn.areaType;
                offMeshFlags[i] = conn.flags;
                offMeshIDs[i] = conn.userID;
            }

            params.offMeshConVerts = offMeshVerts.data();
            params.offMeshConRad = offMeshRad.data();
            params.offMeshConDir = offMeshDir.data();
            params.offMeshConAreas = offMeshAreas.data();
            params.offMeshConFlags = offMeshFlags.data();
            params.offMeshConUserID = offMeshIDs.data();
            params.offMeshConCount = count;
        }

        DetourBuildResult result;
        if (!dtCreateNavMeshData(&params, &result.navData, &result.navDataSize))
        {
            vfLogError("NavmeshAdapter: Failed to create Detour navmesh data");
        }
        return result;
    }

    static navigation::NavmeshTileData buildTileData(int tx, int tz,
                                                       const navigation::NavmeshInputGeometry& geometry,
                                                       const types::NavmeshBakeSettings& settings,
                                                       const navigation::NavmeshOffMeshConnections* offMeshLinks = nullptr,
                                                       const std::vector<navigation::NavmeshAreaModifier>* areaModifiers = nullptr)
    {
        navigation::NavmeshTileData result;
        result.x = tx;
        result.y = tz;

        if (geometry.isEmpty())
            return result;

        const float* verts = geometry.vertices.data();
        const int nVerts = geometry.getVertexCount();
        const int* tris = geometry.triangles.data();
        const int nTris = geometry.getTriangleCount();

        // Use grid-aligned tile bounds, NOT geometry bounds
        // This ensures adjacent tiles share the exact same edge coordinates
        const float tileWorldSize = settings.tileSize * settings.cellSize;
        float bmin[3] = {tx * tileWorldSize, geometry.boundsMin.y, tz * tileWorldSize};
        float bmax[3] = {(tx + 1) * tileWorldSize, geometry.boundsMax.y, (tz + 1) * tileWorldSize};

        rcConfig cfg = createRecastConfig(settings, bmin, bmax);
        cfg.borderSize = cfg.walkableRadius + 3;
        cfg.width = settings.tileSize + cfg.borderSize * 2;
        cfg.height = settings.tileSize + cfg.borderSize * 2;

        float borderExpand = cfg.borderSize * cfg.cs;
        cfg.bmin[0] -= borderExpand;
        cfg.bmin[2] -= borderExpand;
        cfg.bmax[0] += borderExpand;
        cfg.bmax[2] += borderExpand;

        rcContext ctx;

        result.buildFailed = true; // until the end of the build
        rcHeightfield* solid = rasterizeGeometry(ctx, cfg, verts, nVerts, tris, nTris);
        if (!solid)
            return result;

        static const std::vector<navigation::NavmeshAreaModifier> emptyModifiers;
        rcCompactHeightfield* chf = buildCompactField(ctx, cfg, *solid, geometry.solids,
            areaModifiers ? *areaModifiers : emptyModifiers);
        rcFreeHeightField(solid);
        if (!chf)
            return result;

        rcPolyMesh* pmesh = nullptr;
        rcPolyMeshDetail* dmesh = nullptr;
        if (!buildPolyMeshes(ctx, cfg, *chf, pmesh, dmesh))
        {
            rcFreeCompactHeightfield(chf);
            return result;
        }
        rcFreeCompactHeightfield(chf);

        if (pmesh->nverts == 0 || pmesh->npolys == 0)
        {
            rcFreePolyMesh(pmesh);
            rcFreePolyMeshDetail(dmesh);
            result.buildFailed = false;
            return result;
        }

        auto detourResult = createDetourData({&cfg, &settings, pmesh, dmesh, tx, tz, 0, offMeshLinks});
        rcFreePolyMesh(pmesh);
        rcFreePolyMeshDetail(dmesh);

        if (!detourResult)
            return result;

        result.buildFailed = false;
        result.dataSize = static_cast<uint32_t>(detourResult.navDataSize);
        result.data.resize(detourResult.navDataSize);
        memcpy(result.data.data(), detourResult.navData, detourResult.navDataSize);
        dtFree(detourResult.navData);

        return result;
    }

    static types::NavmeshBakeSettings makeLodSettings(const types::NavmeshBakeSettings& base, uint8_t lod)
    {
        if (lod == 0)
            return base;

        types::NavmeshBakeSettings scaled = base;
        float multiplier = base.lodConfig.cellSizeMultipliers[lod];
        scaled.cellSize = base.cellSize * multiplier;
        // Adjust tileSize inversely so world footprint remains the same
        scaled.tileSize = static_cast<int>(base.tileSize / multiplier);
        if (scaled.tileSize < 16)
            scaled.tileSize = 16;
        return scaled;
    }

    navigation::NavmeshTileData NavmeshAdapter::buildSingleTile(int tx, int tz,
                                                                  const navigation::NavmeshInputGeometry& geometry,
                                                                  const types::NavmeshBakeSettings& settings,
                                                                  const navigation::NavmeshOffMeshConnections& offMeshLinks,
                                                                  const std::vector<navigation::NavmeshAreaModifier>& areaModifiers,
                                                                  uint8_t lod)
    {
        const types::NavmeshBakeSettings effectiveSettings = (lod > 0) ? makeLodSettings(settings, lod) : settings;
        auto result = buildTileData(tx, tz, geometry, effectiveSettings,
            offMeshLinks.empty() ? nullptr : &offMeshLinks,
            areaModifiers.empty() ? nullptr : &areaModifiers);
        result.lod = lod;
        return result;
    }

    bool NavmeshAdapter::buildNavmesh(const navigation::NavmeshInputGeometry& geometry,
                                       const types::NavmeshBakeSettings& settings,
                                       const navigation::OffMeshConnectionsMap& tileOffMeshLinks,
                                       const navigation::AreaModifiersMap& tileAreaModifiers)
    {
        updateProgress(types::NavmeshBakeStatus::Collecting, 0.0f, "Preparing geometry");

        if (geometry.isEmpty())
        {
            updateProgress(types::NavmeshBakeStatus::Failed, 0.0f, "No geometry");
            return false;
        }

        const float tileWorldSize = settings.tileSize * settings.cellSize;
        const glm::vec3 bmin = geometry.boundsMin;
        const glm::vec3 bmax = geometry.boundsMax;

        const int tileMinX = static_cast<int>(floorf(bmin.x / tileWorldSize));
        const int tileMinZ = static_cast<int>(floorf(bmin.z / tileWorldSize));
        const int tileMaxX = static_cast<int>(floorf(bmax.x / tileWorldSize));
        const int tileMaxZ = static_cast<int>(floorf(bmax.z / tileWorldSize));
        const int totalTiles = (tileMaxX - tileMinX + 1) * (tileMaxZ - tileMinZ + 1);

        if (!initTiledNavmesh(settings, bmin, bmax))
        {
            updateProgress(types::NavmeshBakeStatus::Failed, 0.0f, "Failed to init tiled navmesh");
            return false;
        }

        updateProgress(types::NavmeshBakeStatus::Building, 0.1f, "Building tiles");

        int tilesBuilt = 0;
        for (int tz = tileMinZ; tz <= tileMaxZ; ++tz)
        {
            for (int tx = tileMinX; tx <= tileMaxX; ++tx)
            {
                // Compute tile AABB with border overlap for geometry clipping
                float tileBminX = tx * tileWorldSize;
                float tileBminZ = tz * tileWorldSize;
                float tileBmaxX = (tx + 1) * tileWorldSize;
                float tileBmaxZ = (tz + 1) * tileWorldSize;

                float borderExpand = settings.agentRadius + settings.cellSize * 3.0f;
                glm::vec3 clipMin(tileBminX - borderExpand, bmin.y, tileBminZ - borderExpand);
                glm::vec3 clipMax(tileBmaxX + borderExpand, bmax.y, tileBmaxZ + borderExpand);

                navigation::NavmeshInputGeometry tileGeometry;
                tileGeometry.solids = geometry.solids;
                const float* verts = geometry.vertices.data();
                const int* tris = geometry.triangles.data();
                const int nTris = geometry.getTriangleCount();

                for (int i = 0; i < nTris; ++i)
                {
                    int ia = tris[i * 3];
                    int ib = tris[i * 3 + 1];
                    int ic = tris[i * 3 + 2];

                    glm::vec3 va(verts[ia * 3], verts[ia * 3 + 1], verts[ia * 3 + 2]);
                    glm::vec3 vb(verts[ib * 3], verts[ib * 3 + 1], verts[ib * 3 + 2]);
                    glm::vec3 vc(verts[ic * 3], verts[ic * 3 + 1], verts[ic * 3 + 2]);

                    glm::vec3 triMin = glm::min(va, glm::min(vb, vc));
                    glm::vec3 triMax = glm::max(va, glm::max(vb, vc));

                    // XZ: the tile plus its border. Y: the geometry bounds, which a bounded bake narrows to a
                    // floor and a ceiling (VK-1660); an unbounded bake's bounds contain every triangle.
                    if (triMax.x < clipMin.x || triMin.x > clipMax.x ||
                        triMax.y < clipMin.y || triMin.y > clipMax.y ||
                        triMax.z < clipMin.z || triMin.z > clipMax.z)
                        continue;

                    int baseIdx = tileGeometry.getVertexCount();
                    tileGeometry.addVertex(va);
                    tileGeometry.addVertex(vb);
                    tileGeometry.addVertex(vc);
                    tileGeometry.addTriangle(baseIdx, baseIdx + 1, baseIdx + 2);
                }

                if (!tileGeometry.isEmpty())
                {
                    // Rasterize no lower or higher than the geometry bounds: a triangle crossing a bounded
                    // bake's floor or ceiling is clipped there. A no-op for an unbounded bake.
                    tileGeometry.boundsMin.y = glm::max(tileGeometry.boundsMin.y, bmin.y);
                    tileGeometry.boundsMax.y = glm::min(tileGeometry.boundsMax.y, bmax.y);

                    const navigation::NavmeshOffMeshConnections* tileLinks = nullptr;
                    navigation::NavmeshTileCoord tileCoord{tx, tz};
                    auto linkIt = tileOffMeshLinks.find(tileCoord);
                    if (linkIt != tileOffMeshLinks.end())
                        tileLinks = &linkIt->second;

                    const std::vector<navigation::NavmeshAreaModifier>* tileModifiers = nullptr;
                    auto modIt = tileAreaModifiers.find(tileCoord);
                    if (modIt != tileAreaModifiers.end())
                        tileModifiers = &modIt->second;

                    auto tileData = buildTileData(tx, tz, tileGeometry, settings, tileLinks, tileModifiers);
                    if (!tileData.data.empty())
                    {
                        addNavmeshTile(tileData);
                    }
                }

                tilesBuilt++;
                float progress = 0.1f + 0.85f * (static_cast<float>(tilesBuilt) / totalTiles);
                updateProgress(types::NavmeshBakeStatus::Building, progress, "Building tiles");
            }
        }

        updateProgress(types::NavmeshBakeStatus::Complete, 1.0f, "Complete");
        vfLogInfo("NavmeshAdapter: Tiled navmesh built ({} tiles)", tilesBuilt);
        return true;
    }
}
