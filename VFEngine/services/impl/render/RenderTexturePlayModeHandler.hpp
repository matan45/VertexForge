#pragma once
#include "../../providers/render/IRenderTextureProvider.hpp"
#include "../../events/EventTypes.hpp"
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
        // A scene, sector, prefab or copy came in during Play: its entities may want a texture.
        bool createPending = false;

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
        // Every frame, in every mode: destroys the textures that no component names, and makes those of the entities
        // that came in during Play. Exclusive stage: main thread, render thread idle.
        void syncWithComponents();

    private:
        void onEditorModeChanged(EditorMode previousMode, EditorMode currentMode);
        void enterPlayMode();
        void exitPlayMode();
        void createMissing();
        void releaseUnowned();
    };
}
