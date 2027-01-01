#include "SectorAssignment.hpp"
#include "../components/Components.hpp"
#include "../scene/EditorSandbox.hpp"
#include "../scene/Entity.hpp"
#include "../scene/EntityRegistry.hpp"
#include <algorithm>
#include <cmath>

namespace world
{
    namespace
    {
        // VK-1588: clamp before the int32 cast. Casting a NaN or an out-of-int32-range value is UB,
        // so a post-cast range check would be checking a value the compiler was free to invent.
        // This also absorbs a zero or negative sectorWorldSize, which makes the division inf/NaN -
        // those collapse to sector 0 rather than dividing into garbage.
        int32_t floorToSectorAxis(double value) noexcept
        {
            if (!std::isfinite(value))
                return 0;

            return static_cast<int32_t>(std::clamp(std::floor(value), static_cast<double>(kMinSectorCoord),
                                                   static_cast<double>(kMaxSectorCoord)));
        }

        // How many terrain tiles wide a sector is. A whole number when only the rounding of the two sizes separates it
        // from one: an aligned grid over tiles of 33.3 units would give the first tile of many sectors to the
        // neighbour otherwise.
        double tilesPerSectorEdge(float worldTileSize, const SectorConfig& config) noexcept
        {
            const double tiles = static_cast<double>(config.sectorWorldSize) / worldTileSize;
            const double whole = std::round(tiles);
            return std::abs(tiles - whole) < 1e-4 ? whole : tiles;
        }

        // The first tile, along one axis, whose origin lies in the sector or after it.
        int32_t firstTileFrom(int32_t sector, double tilesPerEdge) noexcept
        {
            constexpr double limit = 1 << 30;
            const auto tile = static_cast<int32_t>(std::clamp(std::ceil(sector * tilesPerEdge), -limit, limit));

            // The product and the division of tileOriginToSectorCoord can round to different sides of a border.
            if (floorToSectorAxis((tile - 1) / tilesPerEdge) >= sector)
                return tile - 1;
            return floorToSectorAxis(tile / tilesPerEdge) < sector ? tile + 1 : tile;
        }
    }

    SectorCoord worldPositionToSectorCoord(const glm::vec3& position, const SectorConfig& config) noexcept
    {
        return SectorCoord(
            floorToSectorAxis(position.x / config.sectorWorldSize),
            floorToSectorAxis(position.z / config.sectorWorldSize)
        );
    }

    SectorCoord tileOriginToSectorCoord(int32_t tileX, int32_t tileZ, float worldTileSize,
                                        const SectorConfig& config) noexcept
    {
        const double tiles = tilesPerSectorEdge(worldTileSize, config);
        return SectorCoord(floorToSectorAxis(tileX / tiles), floorToSectorAxis(tileZ / tiles));
    }

    SectorTileRange sectorTileRange(const SectorCoord& coord, float worldTileSize, const SectorConfig& config) noexcept
    {
        const double tiles = tilesPerSectorEdge(worldTileSize, config);
        if (!std::isfinite(tiles) || tiles <= 0.0)
            return {};

        return {firstTileFrom(coord.x, tiles), firstTileFrom(coord.z, tiles),
                firstTileFrom(coord.x + 1, tiles), firstTileFrom(coord.z + 1, tiles)};
    }

    namespace
    {
        // The three refusals, shared by both overloads. Returns true when a refusal was written.
        bool resolveRefusal(const EntityStreamingTraits& traits, SectorAssignment& out) noexcept
        {
            // Order matters for diagnostics only - the three refusals are mutually exclusive in
            // practice - but the type skip-list is checked first so it keeps reporting the reason
            // it reported before VK-1597 existed.
            if (traits.managedBySeparateSystem)
            {
                out.kind = SectorAssignmentKind::ManagedBySeparateSystem;
                return true;
            }

            if (!traits.spatiallyLoaded)
            {
                out.kind = SectorAssignmentKind::NotSpatiallyLoaded;
                return true;
            }

            if (!traits.hasTransform)
            {
                out.kind = SectorAssignmentKind::NoTransform;
                return true;
            }

            return false;
        }
    }

    SectorAssignment resolveSectorAssignment(const EntityStreamingTraits& traits,
                                             std::span<const SectorConfig> gridConfigs) noexcept
    {
        SectorAssignment result;
        if (resolveRefusal(traits, result))
            return result;

        // VK-1599: an out-of-range grid resolves on the primary grid rather than refusing. A
        // .vfscene can name a grid a later edit of the .vfworld removed, and dropping the entity
        // out of the sector system entirely would be data loss on the next Save World.
        const bool gridExists = traits.gridIndex < gridConfigs.size();
        result.gridIndex = gridExists ? traits.gridIndex : kPrimaryGridIndex;

        // An empty span means "no world open"; the struct default is the same 128-unit grid a new
        // world starts from, which is the only sensible answer and never reads out of bounds.
        const SectorConfig fallback;
        const SectorConfig& config = gridConfigs.empty() ? fallback : gridConfigs[result.gridIndex];

        result.kind = SectorAssignmentKind::Spatial;
        result.coord = worldPositionToSectorCoord(traits.position, config);
        return result;
    }

    SectorAssignment resolveSectorAssignment(const EntityStreamingTraits& traits,
                                             const SectorConfig& config) noexcept
    {
        SectorAssignment result;
        if (resolveRefusal(traits, result))
            return result;

        result.kind = SectorAssignmentKind::Spatial;
        result.gridIndex = kPrimaryGridIndex;
        result.coord = worldPositionToSectorCoord(traits.position, config);
        return result;
    }

    namespace
    {
        // VK-1950: streaming starts around the primary camera, so its sector cannot bring the camera along: the Runtime
        // would stream around the origin and never load it. By the flag alone, not by the active state, which changes in
        // Play: the JSON reader must give the same answer. There are few cameras, and a walk down from every entity would
        // cost far more than this climb.
        bool holdsPrimaryCamera(entt::entity entity)
        {
            const auto& registry = scene::EntityRegistry::getRegistry();
            for (const auto [camera, component] : registry.view<const components::CameraComponent>().each())
            {
                if (!component.isPrimary)
                    continue;
                for (entt::entity current = camera; registry.valid(current);)
                {
                    if (current == entity)
                        return true;
                    const auto* parent = registry.try_get<components::ParentComponent>(current);
                    current = parent ? parent->parent : entt::entity{entt::null};
                }
            }
            return false;
        }
    }

    EntityStreamingTraits readEntityStreamingTraits(const scene::Entity& entity)
    {
        EntityStreamingTraits traits;

        traits.managedBySeparateSystem =
               entity.hasComponent<components::TerrainComponent>()
            || entity.hasComponent<components::TerrainTileComponent>()
            || entity.hasComponent<components::OceanComponent>()
            || entity.hasComponent<components::IBLComponent>()
            || entity.hasComponent<components::CameraComponent>()
            // VK-1845: a canvas covers the screen, so its position says nothing about where it belongs. Its
            // widgets are its children and go with it.
            || entity.hasComponent<components::UICanvasComponent>()
            // VK-1950: the sun shines everywhere, so it belongs to no place.
            || entity.hasComponent<components::DirectionalLightComponent>()
            // Neither is ever saved, so the JSON reader need not know them.
            || entity.hasComponent<components::HLODProxyComponent>()
            || scene::isInEditorSandbox(scene::EntityRegistry::getRegistry(), entity.getHandle())
            || holdsPrimaryCamera(entity.getHandle());

        // Absent means spatially loaded on the primary grid - see StreamingPolicyComponent.
        if (entity.hasComponent<components::StreamingPolicyComponent>())
        {
            const auto& policy = entity.getComponent<components::StreamingPolicyComponent>();
            traits.spatiallyLoaded = policy.spatiallyLoaded;
            traits.gridIndex = policy.gridIndex;
        }

        if (entity.hasComponent<components::TransformComponent>())
        {
            traits.hasTransform = true;
            traits.position = entity.getComponent<components::TransformComponent>().position;
        }

        return traits;
    }

    SectorAssignment resolveEntitySectorAssignment(const scene::Entity& entity, const SectorConfig& config)
    {
        return resolveSectorAssignment(readEntityStreamingTraits(entity), config);
    }

} // namespace world
