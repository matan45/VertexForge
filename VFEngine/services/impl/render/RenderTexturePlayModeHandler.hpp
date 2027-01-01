#pragma once
#include "../../providers/render/IRenderTextureProvider.hpp"
#include "../../events/EventTypes.hpp"
#include <entt/entt.hpp>
#include <unordered_set>
#include <vector>

namespace services
{
    enum class EditorMode : uint8_t;

    // The id in a RenderTextureComponent is the only record of who owns a render texture, whoever made it.
    class RenderTexturePlayModeHandler
    {
    private:
        IRenderTextureProvider* provider = nullptr;
        std::vector<::events::SubscriptionToken> tokens;
        bool rttActive = false;
        // A scene, sector, prefab or copy came in during Play: its entities may know their camera by name only.
        bool arrived = false;
        // Their texture could not be made. Not tried again before the next arrival, or before the entity was off once.
        std::unordered_set<entt::entity> failed;

    public:
        explicit RenderTexturePlayModeHandler(IRenderTextureProvider* provider);
        ~RenderTexturePlayModeHandler();

        RenderTexturePlayModeHandler(const RenderTexturePlayModeHandler&) = delete;
        RenderTexturePlayModeHandler& operator=(const RenderTexturePlayModeHandler&) = delete;

        void subscribeToEvents();
        void unsubscribeFromEvents();
        void update(float deltaTime);
        // Every frame, after update() when that runs. A paused game keeps its screens this way (VK-1899).
        void showLatestImages();
        // Every frame, in every mode: destroys the textures that no component names, and in Play makes the missing ones.
        // So nobody has to say that an entity came in or was switched on. Exclusive stage: main thread, render thread idle.
        void syncWithComponents();

    private:
        void onEditorModeChanged(EditorMode previousMode, EditorMode currentMode);
        void enterPlayMode();
        void exitPlayMode();
        void createMissing();
        void releaseUnowned();
    };
}
