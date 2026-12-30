#include "RenderTexturePlayModeHandler.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/scene/SceneManagementEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "scene/EditorSandbox.hpp"
#include "scene/EntityRegistry.hpp"
#include <components/Components.hpp>
#include <rendertexture/RenderTextureOwnership.hpp>
#include <serialization/SceneSerialization.hpp>
#include "print/Log.hpp"
#include <exception>
#include <unordered_set>

namespace services
{
    RenderTexturePlayModeHandler::RenderTexturePlayModeHandler(IRenderTextureProvider* provider)
        : provider(provider)
    {
    }

    RenderTexturePlayModeHandler::~RenderTexturePlayModeHandler()
    {
        unsubscribeFromEvents();
    }

    void RenderTexturePlayModeHandler::subscribeToEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        tokens.push_back(dispatcher.subscribe<::events::editor::EditorModeChangedNotification>(
            [this](const ::events::editor::EditorModeChangedNotification& notification)
            {
                onEditorModeChanged(notification.previousMode, notification.currentMode);
            }));

        // Only noted here: the source cameras are resolved later, and a prefab may come from a script task.
        const auto requestTextures = [this](const auto&) { createPending = true; };
        tokens.push_back(dispatcher.subscribe<::events::scene::SceneLoadedNotification>(requestTextures));
        tokens.push_back(dispatcher.subscribe<::events::scene::AdditiveSceneLoadedNotification>(requestTextures));
        tokens.push_back(dispatcher.subscribe<::events::world::SectorLoadedNotification>(requestTextures));
        tokens.push_back(dispatcher.subscribe<::events::scene::PrefabInstantiatedNotification>(requestTextures));
        tokens.push_back(dispatcher.subscribe<::events::scene::EntityDuplicatedNotification>(requestTextures));
        // A paste, and the undo of a delete.
        tokens.push_back(dispatcher.subscribe<::events::scene::EntityCreatedNotification>(requestTextures));
    }

    void RenderTexturePlayModeHandler::unsubscribeFromEvents()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        for (const auto token : tokens)
        {
            dispatcher.unsubscribe(token);
        }
        tokens.clear();
    }

    void RenderTexturePlayModeHandler::onEditorModeChanged(EditorMode previousMode, EditorMode currentMode)
    {
        if (previousMode == EditorMode::Edit && currentMode == EditorMode::Play)
        {
            enterPlayMode();
        }
        else if (previousMode == EditorMode::Play && currentMode == EditorMode::Edit)
        {
            exitPlayMode();
        }
    }

    void RenderTexturePlayModeHandler::enterPlayMode()
    {
        if (!provider)
            return;

        createMissing();
        rttActive = true;
    }

    void RenderTexturePlayModeHandler::createMissing()
    {
        createPending = false;

        // Prefabs, copies and pastes come with the name of a source camera, and of the texture that an image shows.
        serialization::SceneSerialization::resolveRenderTextureSourceNames();

        auto& registry = scene::EntityRegistry::getRegistry();

        // Iterate every RTT entity (not just self-camera RTTs): an RTT may render from a SEPARATE
        // camera entity referenced via sourceCamera (VK-1414), so a view that requires a co-located
        // CameraComponent would silently skip those.
        auto view = registry.view<components::RenderTextureComponent>();

        for (auto entity : view)
        {
            auto& rtComp = view.get<components::RenderTextureComponent>(entity);

            if (!rtComp.enabled || rtComp.textureId != rendertexture::INVALID_RENDER_TEXTURE_ID)
                continue;

            if (registry.all_of<components::NameComponent>(entity))
            {
                const auto& nameComp = registry.get<components::NameComponent>(entity);
                if (!nameComp.isActive)
                    continue;
            }
            if (scene::isInEditorSandbox(registry, entity))
                continue;

            // Need either this entity's own camera+transform, or a valid source-camera entity.
            const bool hasOwnCamera =
                registry.all_of<components::CameraComponent, components::TransformComponent>(entity);
            const bool hasSourceCamera =
                rtComp.sourceCamera != entt::null && registry.valid(rtComp.sourceCamera) &&
                registry.all_of<components::CameraComponent, components::TransformComponent>(rtComp.sourceCamera);
            if (!hasOwnCamera && !hasSourceCamera)
                continue;

            rendertexture::RenderTextureDesc desc;
            desc.width = rtComp.width;
            desc.height = rtComp.height;
            desc.updateMode = rtComp.updateMode;
            desc.fixedIntervalSeconds = rtComp.fixedIntervalSeconds;
            desc.clearColor = rtComp.clearColor;
            desc.priority = rtComp.priority;
            desc.renderShadows = rtComp.renderShadows;
            desc.tonemap = rtComp.tonemap;

            // Not the end of the frame: the entity goes without its texture.
            try
            {
                rtComp.textureId = provider->createRenderTexture(desc);
            }
            catch (const std::exception& e)
            {
                vfLogError("A {}x{} render texture could not be created: {}", desc.width, desc.height, e.what());
            }
        }
    }

    void RenderTexturePlayModeHandler::exitPlayMode()
    {
        if (!provider)
            return;

        rttActive = false;

        auto view = scene::EntityRegistry::getRegistry().view<components::RenderTextureComponent>();
        for (auto entity : view)
        {
            auto& rtComp = view.get<components::RenderTextureComponent>(entity);
            if (rtComp.textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                continue;

            rtComp.textureId = rendertexture::INVALID_RENDER_TEXTURE_ID;
            rtComp.needsRender = true;
            rtComp.timeSinceLastRender = 0.0f;
        }

        releaseUnowned();
    }

    void RenderTexturePlayModeHandler::syncWithComponents()
    {
        if (!provider)
            return;

        // In Edit mode too: a script's onDestroy can make a texture after exitPlayMode ran.
        releaseUnowned();

        if (rttActive && createPending)
            createMissing();
    }

    void RenderTexturePlayModeHandler::releaseUnowned()
    {
        const auto textures = provider->getActiveRenderTextures();
        if (textures.empty())
            return;

        std::vector<rendertexture::RenderTextureId> alive;
        alive.reserve(textures.size());
        for (const auto& texture : textures)
            alive.push_back(texture.textureId);

        std::unordered_set<rendertexture::RenderTextureId> named;
        auto view = scene::EntityRegistry::getRegistry().view<components::RenderTextureComponent>();
        for (auto entity : view)
            named.insert(view.get<components::RenderTextureComponent>(entity).textureId);

        for (const auto id : rendertexture::unownedTextures(alive, named))
            provider->destroyRenderTexture(id);
    }

    void RenderTexturePlayModeHandler::update(float deltaTime)
    {
        if (!rttActive || !provider)
            return;

        auto& registry = scene::EntityRegistry::getRegistry();

        for (auto entity : registry.view<components::RenderTextureComponent>())
        {
            const auto& rtComp = registry.get<components::RenderTextureComponent>(entity);
            if (rtComp.textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                continue;

            // Render from the referenced source camera (VK-1414) when it is valid; otherwise fall
            // back silently to this RTT entity's own camera (legacy / stale-handle).
            entt::entity camEntity = entity;
            if (rtComp.sourceCamera != entt::null && registry.valid(rtComp.sourceCamera) &&
                registry.all_of<components::CameraComponent, components::TransformComponent>(rtComp.sourceCamera))
            {
                camEntity = rtComp.sourceCamera;
            }

            if (!registry.all_of<components::CameraComponent, components::TransformComponent>(camEntity))
                continue;

            // Operate on a VALUE COPY of the source camera so a shared camera (e.g. the player's)
            // is never mutated by the RTT's aspect-ratio / view recompute.
            auto camCopy = registry.get<components::CameraComponent>(camEntity);
            const auto& srcTransform = registry.get<components::TransformComponent>(camEntity);

            glm::vec3 worldPos;
            if (camCopy.viewMatrixOverride) {
                // VK-1416: the source camera's view/projection are script-owned — render exactly those.
                worldPos = glm::vec3(glm::inverse(camCopy.viewMatrix)[3]);
            } else {
                // Use the world-space eye position (to support child cameras that inherit parent movement)
                // with the camera's LOCAL Euler rotation. Decomposing/inverting the world matrix for the
                // rotation hits the extractEulerAngleXYZ yaw singularity and flips the view to the sky past
                // ±90° of yaw (VK-1350).
                if (registry.all_of<components::WorldTransformComponent>(camEntity)) {
                    const auto& worldTransform = registry.get<components::WorldTransformComponent>(camEntity);
                    camCopy.updateViewMatrixFromWorldEye(worldTransform.worldMatrix, srcTransform);
                    worldPos = glm::vec3(worldTransform.worldMatrix[3]);
                } else {
                    camCopy.updateViewMatrix(srcTransform.position, srcTransform.rotation);
                    worldPos = srcTransform.position;
                }

                camCopy.aspectRatio = static_cast<float>(rtComp.width) / static_cast<float>(rtComp.height);
                camCopy.updateProjectionMatrix();
            }

            provider->updateCamera(
                rtComp.textureId,
                camCopy.viewMatrix,
                camCopy.projectionMatrix,
                worldPos,
                camCopy.nearPlane,
                camCopy.farPlane,
                camCopy.cullingMask
            );
        }

        provider->renderAll(deltaTime);
    }

    void RenderTexturePlayModeHandler::showLatestImages()
    {
        if (provider)
            provider->showLatestImages();
    }
}
