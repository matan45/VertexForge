#include "HLODStreamer.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace world
{
    namespace
    {
        // Which sources may pull VISIBLE proxy geometry.
        //
        // An HLOD proxy is rendered geometry, so only a source that actually wants entities counts.
        // SectorStreamer expresses the same rule as a CAP - it clamps each request down to the
        // source's targetState (`if (want > eval.targetState) want = eval.targetState`) - but a
        // proxy has nothing to clamp to: it is either drawn or it is not. So here it is a filter.
        //
        //   * Unloaded   - the source wants nothing. SectorStreamer::buildSourceEvals and
        //                  WorldSectorServiceImpl::poolPriorityAt both already skip these; this was
        //                  the one place that did not.
        //   * Prefetched - "bytes resident in memory, NO entities spawn", the documented contract
        //                  of registerWorldSourceEx targetState 1. Building a proxy ring around a
        //                  minimap hover pops terrain-scale geometry into view at a place the
        //                  player has never been - the exact opposite of what the caller asked for.
        [[nodiscard]] bool sourceWantsVisibleGeometry(const StreamingSource& source) noexcept
        {
            return source.targetState == SectorTargetState::Activated;
        }
    }

    void HLODStreamer::setConfig(const SectorStreamingConfig& streamCfg, const HLODConfig& hlodCfg)
    {
        streamConfig = streamCfg;
        hlodConfig = hlodCfg;
    }

    void HLODStreamer::clear()
    {
        loadedProxies.clear();
    }

    float HLODStreamer::cellDistanceSq(const HLODCellCoord& cell, uint8_t cellSize,
                                        const glm::vec3& pos, float sectorWorldSize) const
    {
        float cs = static_cast<float>(cellSize);
        float centerX = (static_cast<float>(cell.x) * cs + cs * 0.5f) * sectorWorldSize;
        float centerZ = (static_cast<float>(cell.z) * cs + cs * 0.5f) * sectorWorldSize;
        float dx = centerX - pos.x;
        float dz = centerZ - pos.z;
        return dx * dx + dz * dz;
    }

    bool HLODStreamer::anySectorLoaded(const HLODCellCoord& cell, const HLODTierConfig& tier,
                                        const WorldSectorManager& manager) const
    {
        int32_t cs = static_cast<int32_t>(tier.cellSize);
        int32_t baseX = cell.x * cs;
        int32_t baseZ = cell.z * cs;

        for (int32_t dx = 0; dx < cs; ++dx)
        {
            for (int32_t dz = 0; dz < cs; ++dz)
            {
                SectorCoord sc(baseX + dx, baseZ + dz);
                const auto* sector = manager.getSector(sc);
                // VK-1591: deliberately NOT extended to Prefetching/Prefetched. Those states hold
                // bytes and render nothing, so suppressing their HLOD proxy would punch a visible
                // hole in the prefetch ring.
                if (sector && (sector->state == SectorState::Loaded || sector->state == SectorState::Loading))
                {
                    return true;
                }
            }
        }
        return false;
    }

    void HLODStreamer::update(
        const std::vector<StreamingSource>& sources,
        const WorldSectorManager& manager,
        const SectorConfig& sectorConfig,
        std::vector<HLODStreamingAction>& outActions)
    {
        if (!hlodConfig.enabled || hlodConfig.tiers.empty() || sources.empty())
            return;

        const float sectorSize = sectorConfig.sectorWorldSize;

        // Finest first. By the cell size, not by the tier ids or the place in the table, which .vfworld stores as it was
        // written, and not by the radius, which the user can set larger for a finer tier than for a coarser one.
        std::vector<const HLODTierConfig*> ordered;
        ordered.reserve(hlodConfig.tiers.size());
        for (const auto& t : hlodConfig.tiers)
            ordered.push_back(&t);
        std::ranges::stable_sort(ordered, {}, [](const HLODTierConfig* t) { return effectiveCellSize(*t); });

        // Where each tier begins: behind every finer one.
        std::vector<float> innerRadii;
        float outerRadius = 0.0f;
        for (const HLODTierConfig* t : ordered)
        {
            innerRadii.push_back(std::max(streamConfig.unloadRadius, outerRadius));
            outerRadius = std::max(outerRadius, t->displayRadius);
        }

        const auto nearestDistanceSq = [&](const HLODCellCoord& cell, const HLODTierConfig& tier)
        {
            float nearest = std::numeric_limits<float>::infinity();
            for (const auto& source : sources)
            {
                if (sourceWantsVisibleGeometry(source))
                {
                    nearest = std::min(nearest, cellDistanceSq(cell, static_cast<uint8_t>(effectiveCellSize(tier)),
                                                               source.position, sectorSize));
                }
            }
            return nearest;
        };

        // VK-1955: one owner for the ground of a sector. A cell of the coarsest tier shows it when the cell is far enough
        // away and none of its sectors is loaded. Otherwise the cells of the next finer tier in it decide the same way,
        // and below unloadRadius nobody shows it. When every tier decided by its own ring, two of them showed the seam
        // between the rings, or none did.
        std::vector<std::pair<size_t, HLODCellCoord>> open; // index into `ordered`, cell

        const HLODTierConfig& coarsest = *ordered.back();
        const int32_t coarsestSize = effectiveCellSize(coarsest);
        for (const auto& source : sources)
        {
            if (!sourceWantsVisibleGeometry(source))
                continue;

            const float radius = outerRadius * source.radiusMultiplier;
            const int32_t scanRange = static_cast<int32_t>(std::ceil(radius / static_cast<float>(coarsestSize))) + 1;
            const float cellWorldSize = sectorSize * static_cast<float>(coarsestSize);
            const int32_t centerX = static_cast<int32_t>(std::floor(source.position.x / cellWorldSize));
            const int32_t centerZ = static_cast<int32_t>(std::floor(source.position.z / cellWorldSize));

            for (int32_t dx = -scanRange; dx <= scanRange; ++dx)
            {
                for (int32_t dz = -scanRange; dz <= scanRange; ++dz)
                    open.emplace_back(ordered.size() - 1, HLODCellCoord(centerX + dx, centerZ + dz, coarsest.tier));
            }
        }

        std::unordered_set<HLODCellCoord, HLODCellCoordHash> wanted;
        while (!open.empty())
        {
            const auto [tierIndex, cell] = open.back();
            open.pop_back();
            if (wanted.contains(cell)) // in reach of two sources
                continue;

            const HLODTierConfig& tier = *ordered[tierIndex];
            // A shown cell stays for one more sector at both ends, or a camera at the edge would load it over and over.
            const float margin = loadedProxies.contains(cell) ? 1.0f : 0.0f;
            const float inner = std::max(0.0f, innerRadii[tierIndex] - margin) * sectorSize;
            const float outer = (outerRadius + margin) * sectorSize;
            const float distSq = nearestDistanceSq(cell, tier);

            if (tierIndex + 1 == ordered.size() && distSq > outer * outer)
                continue;
            if (distSq >= inner * inner && !anySectorLoaded(cell, tier, manager))
            {
                wanted.insert(cell);
                continue;
            }
            if (tierIndex == 0)
                continue;

            const HLODTierConfig& finer = *ordered[tierIndex - 1];
            const int32_t lastSector = effectiveCellSize(tier) - 1;
            const SectorCoord origin = cellOriginSector(cell, tier);
            const HLODCellCoord first = sectorToCell(origin, finer);
            const HLODCellCoord last = sectorToCell(SectorCoord(origin.x + lastSector, origin.z + lastSector), finer);
            for (int32_t x = first.x; x <= last.x; ++x)
            {
                for (int32_t z = first.z; z <= last.z; ++z)
                    open.emplace_back(tierIndex - 1, HLODCellCoord(x, z, finer.tier));
            }
        }

        for (const auto& cell : wanted)
        {
            if (loadedProxies.insert(cell).second)
                outActions.push_back({cell, true});
        }
        std::erase_if(loadedProxies, [&](const HLODCellCoord& cell)
        {
            if (wanted.contains(cell))
                return false;
            outActions.push_back({cell, false});
            return true;
        });
    }

} // namespace world
