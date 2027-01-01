#include "FogOfWar.hpp"
#include "RTSComponents.hpp"
#include "components/CoreComponents.hpp"
#include "scene/EditorSandbox.hpp"
#include <entt/entt.hpp>
#include <algorithm>
#include <cstring>

void FogOfWarSystem::initialize(plugin::PluginContext* context, std::shared_ptr<FogSettings> sharedSettings)
{
    ctx = context;
    settings = std::move(sharedSettings);

    loadSettings();

    if (!ctx->hasCapability(std::string(plugin::capability::graphics)))
        return;

    fogTexture = ctx->createTexture2D(FOG_GRID, FOG_GRID, plugin::TextureFormat::R8);
    if (fogTexture.isValid())
    {
        visibilityGrid.resize(FOG_GRID * FOG_GRID);
        exploredGrid.resize(FOG_GRID * FOG_GRID);
    }
    else
        ctx->logError("RTSGameplay: fog-of-war texture creation failed");

    // VK-1488: an RGBA8 sibling drives a smooth minimap fog overlay (rgb=0 + white UI tint
    // => black fog, alpha = darkness). Registered as a generic UI texture source so the
    // minimap script can bind overlayKey() to a fog-overlay UIImage. Zero-initialized, so
    // it reads fully transparent until vision data flows.
    fogOverlayTexture = ctx->createTexture2D(FOG_GRID, FOG_GRID, plugin::TextureFormat::RGBA8);
    if (fogOverlayTexture.isValid())
    {
        fogOverlayRGBA.resize(static_cast<size_t>(FOG_GRID) * FOG_GRID * 4);
        fogOverlayKey = ctx->registerUITexture(fogOverlayTexture);
    }
    else
        ctx->logError("RTSGameplay: fog overlay texture creation failed");
}

void FogOfWarSystem::update()
{
    if (!fogTexture.isValid()) return;

    // F10: dev toggle — flips the runtime enabled flag only (no pipeline recreate).
    if (ctx->hasCapability(std::string(plugin::capability::input)) && ctx->isKeyPressed(299))
    {
        settings->enabled = !settings->enabled;
        settings->paramsDirty = true;
        ctx->logInfo(std::string("RTSGameplay: fog of war ") + (settings->enabled ? "ON" : "OFF"));
    }

    if (settings->saveRequested)
    {
        settings->saveRequested = false;
        saveSettings();
    }

    updateVisibilityGrid();
}

void FogOfWarSystem::loadSettings()
{
    const nlohmann::json config = ctx->loadConfig();
    if (!config.contains("fog")) return;

    const auto& fog = config["fog"];
    settings->enabled = fog.value("enabled", settings->enabled);
    settings->terrainDimMin = fog.value("terrainDimMin", settings->terrainDimMin);
    settings->exploredBrightness = fog.value("exploredBrightness", settings->exploredBrightness);
    settings->entityDiscardBelow = fog.value("entityDiscardBelow", settings->entityDiscardBelow);
    settings->hideShadows = fog.value("hideShadows", settings->hideShadows);
    settings->paramsDirty = true;
    ctx->logInfo("RTSGameplay: fog settings loaded from config");
}

void FogOfWarSystem::saveSettings()
{
    // Preserve any other sections future systems may add to the shared config.
    nlohmann::json config = ctx->loadConfig();
    config["fog"] = {
        {"enabled", settings->enabled},
        {"terrainDimMin", settings->terrainDimMin},
        {"exploredBrightness", settings->exploredBrightness},
        {"entityDiscardBelow", settings->entityDiscardBelow},
        {"hideShadows", settings->hideShadows}
    };
    ctx->saveConfig(config);
}

void FogOfWarSystem::shutdown()
{
    saveSettings();

    if (fogBound)
    {
        ctx->unbindWorldMask();
        fogBound = false;
        settings->bound = false;
    }
    if (fogTexture.isValid())
    {
        ctx->destroyTexture2D(fogTexture);
        fogTexture = {};
    }
    if (fogOverlayTexture.isValid())
    {
        ctx->unregisterUITexture(fogOverlayTexture); // also auto-dropped by destroyTexture2D
        ctx->destroyTexture2D(fogOverlayTexture);
        fogOverlayTexture = {};
        fogOverlayKey.clear();
    }
}

plugin::WorldMaskParams FogOfWarSystem::makeFogParams(bool enabled) const
{
    plugin::WorldMaskParams params;
    params.enabled = enabled;
    params.affectsTerrain = true;
    params.terrainDimMin = settings->terrainDimMin;
    params.affectsEntities = true;
    params.entityDiscardBelow = settings->entityDiscardBelow;
    params.affectsShadows = settings->hideShadows;
    return params;
}

void FogOfWarSystem::updateVisibilityGrid()
{
    const auto start = std::chrono::steady_clock::now();

    auto& registry = ctx->getRegistry();

    // Player-team visibility only (single bound mask renders the local player's
    // view; per-team grids for AI queries are a later story).
    std::memset(visibilityGrid.data(), 0, visibilityGrid.size());

    constexpr float cellSize = (MAP_MAX - MAP_MIN) / static_cast<float>(FOG_GRID);
    constexpr float invCellSize = 1.0f / cellSize;

    int visionSources = 0;
    auto view = registry.view<VisionComponent, components::TransformComponent>();
    for (auto entity : view)
    {
        // Entities without a Team default to the player team (0).
        if (const auto* team = registry.try_get<TeamComponent>(entity); team && team->teamId != 0)
            continue;

        const auto& vision = view.get<VisionComponent>(entity);
        if (vision.sightRadius <= 0.0f || !scene::isActiveInScene(registry, entity)) continue;
        ++visionSources;

        const auto& transform = view.get<components::TransformComponent>(entity);
        stampVisionCircle(transform.position.x, transform.position.z,
                          vision.sightRadius, invCellSize);
    }
    settings->visionSources = visionSources;

    if (visionSources == 0)
    {
        // No vision sources (e.g. edit mode before authoring) — keep fog inert
        // instead of blacking out the whole map.
        if (fogBound && fogActive)
        {
            ctx->setWorldMaskParams(makeFogParams(false));
            fogActive = false;
        }
        hadVisionSources = false;
        updateFogOverlay(false); // VK-1488: no vision -> minimap overlay fully transparent
        settings->gridUpdateMs = elapsedMs(start);
        return;
    }

    // Sources reappearing after a sources-free stretch = a new match (play mode
    // restarted) — forget the previous game's explored areas.
    if (!hadVisionSources || settings->resetExploredRequested)
    {
        std::memset(exploredGrid.data(), 0, exploredGrid.size());
        settings->resetExploredRequested = false;
    }
    hadVisionSources = true;

    // Three-state compose (classic RTS fog): currently visible cells refresh the
    // persistent explored memory and upload as 255; cells seen before but not now
    // upload as the dimmer explored value; never-seen cells stay 0.
    const auto exploredValue = static_cast<std::byte>(
        std::clamp(settings->exploredBrightness, 0.0f, 1.0f) * 255.0f);
    for (size_t i = 0; i < visibilityGrid.size(); ++i)
    {
        if (visibilityGrid[i] != std::byte{0})
            exploredGrid[i] = std::byte{0xFF};
        else if (exploredGrid[i] != std::byte{0})
            visibilityGrid[i] = exploredValue;
    }

    ctx->updateTexture2D(fogTexture, visibilityGrid.data(), visibilityGrid.size());
    updateFogOverlay(settings->enabled); // VK-1488: refresh the minimap fog overlay (F10-aware)

    if (!fogBound)
    {
        ctx->bindWorldMask(fogTexture, glm::vec3(MAP_MIN, 0.0f, MAP_MIN),
                           glm::vec3(MAP_MAX, 0.0f, MAP_MAX), makeFogParams(settings->enabled));
        fogBound = true;
        settings->bound = true;
        fogActive = settings->enabled;
        settings->paramsDirty = false;
        ctx->logInfo("RTSGameplay: fog of war active (F10 / Plugins > Fog of War)");
    }
    else if (settings->paramsDirty || fogActive != settings->enabled)
    {
        ctx->setWorldMaskParams(makeFogParams(settings->enabled));
        fogActive = settings->enabled;
        settings->paramsDirty = false;
    }

    settings->gridUpdateMs = elapsedMs(start);
}

int FogOfWarSystem::queryFogState(float worldX, float worldZ) const
{
    // Inert fog never restricts gameplay — match what the player sees on screen
    // (the mask params are pushed disabled in these cases, so terrain is lit).
    if (!fogTexture.isValid() || !settings || !settings->enabled || settings->visionSources == 0)
        return 2;
    if (worldX < MAP_MIN || worldX > MAP_MAX || worldZ < MAP_MIN || worldZ > MAP_MAX)
        return 2;  // outside the mask bounds the shaders treat the mask as 1.0

    constexpr float cellSize = (MAP_MAX - MAP_MIN) / static_cast<float>(FOG_GRID);
    constexpr float invCellSize = 1.0f / cellSize;
    const int x = std::clamp(static_cast<int>((worldX - MAP_MIN) * invCellSize),
                             0, static_cast<int>(FOG_GRID) - 1);
    const int z = std::clamp(static_cast<int>((worldZ - MAP_MIN) * invCellSize),
                             0, static_cast<int>(FOG_GRID) - 1);

    // visibilityGrid holds the last composed three-state frame (0 / explored / 255).
    const std::byte cell = visibilityGrid[static_cast<size_t>(z) * FOG_GRID + x];
    if (cell == std::byte{0xFF}) return 2;
    if (cell != std::byte{0}) return 1;
    return 0;
}

void FogOfWarSystem::updateFogOverlay(bool active)
{
    if (!fogOverlayTexture.isValid() || fogOverlayRGBA.empty()) return;

    // rgb = 0 (a white UI tint renders it black); alpha = darkness derived from the composed
    // three-state grid: unexplored (0) -> opaque 255, explored (~102) -> ~153 (≈0.6),
    // currently-visible (255) -> 0 (clear). When inactive (F10 off / no vision) the whole
    // overlay is transparent so the minimap shows the raw terrain RTT.
    for (size_t i = 0; i < visibilityGrid.size(); ++i)
    {
        const size_t o = i * 4;
        fogOverlayRGBA[o + 0] = std::byte{0};
        fogOverlayRGBA[o + 1] = std::byte{0};
        fogOverlayRGBA[o + 2] = std::byte{0};
        fogOverlayRGBA[o + 3] = active
            ? static_cast<std::byte>(255 - static_cast<int>(visibilityGrid[i]))
            : std::byte{0};
    }

    ctx->updateTexture2D(fogOverlayTexture, fogOverlayRGBA.data(), fogOverlayRGBA.size());
}

void FogOfWarSystem::stampVisionCircle(float worldX, float worldZ, float radius, float invCellSize)
{
    const float gridX = (worldX - MAP_MIN) * invCellSize;
    const float gridZ = (worldZ - MAP_MIN) * invCellSize;
    const float gridRadius = radius * invCellSize;
    const float radiusSq = gridRadius * gridRadius;

    const int minX = std::max(0, static_cast<int>(gridX - gridRadius));
    const int maxX = std::min(static_cast<int>(FOG_GRID) - 1, static_cast<int>(gridX + gridRadius) + 1);
    const int minZ = std::max(0, static_cast<int>(gridZ - gridRadius));
    const int maxZ = std::min(static_cast<int>(FOG_GRID) - 1, static_cast<int>(gridZ + gridRadius) + 1);

    for (int z = minZ; z <= maxZ; ++z)
    {
        const float dz = static_cast<float>(z) + 0.5f - gridZ;
        std::byte* row = visibilityGrid.data() + static_cast<size_t>(z) * FOG_GRID;
        for (int x = minX; x <= maxX; ++x)
        {
            const float dx = static_cast<float>(x) + 0.5f - gridX;
            if (dx * dx + dz * dz <= radiusSq)
                row[x] = std::byte{0xFF};
        }
    }
}
