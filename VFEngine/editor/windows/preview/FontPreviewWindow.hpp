#pragma once
#include "imguiHandler/ImguiWindow.hpp"
#include "PreviewWindowChrome.hpp"
#include "resource/Types.hpp"
#include "data/DTOs.hpp"
#include "events/EventTypes.hpp"
#include <imgui.h>
#include <string>
#include <future>
#include <atomic>
#include <memory>

namespace windows
{
    struct FontLoadResult
    {
        bool success = false;
        std::string errorMessage;
        resource::FontData fontData;
        resource::TextureData atlasAsRGBA;
    };

    class FontPreviewWindow : public controllers::imguiHandler::ImguiWindow
    {
    private:
        std::string fontPath;
        std::string windowTitle;

        resource::FontData fontData;
        services::EditorTextureHandle atlasHandle;

        bool isOpen = true;
        bool needsInit = true;

        editor::preview::WindowMaximizer maximizer;
        ImVec2 initialSize{0.0f, 0.0f};
        bool sizeSaved = false;

        std::future<FontLoadResult> loadFuture;
        std::atomic<bool> loadingInProgress{false};
        std::atomic<bool> loadingCancelled{false};
        bool fontLoaded = false;
        bool loadFailed = false;
        std::string errorMessage;

        // VK-1629: a reimport rewrites this .vfFont in place. The notification only
        // raises this flag; draw() does the actual reload (releasing the atlas
        // descriptor and re-reading the file).
        events::SubscriptionToken importCompletedToken;
        // Shared with the import-notification handler. EventDispatcher::publish calls a
        // copy of the subscriber list, so the handler can still run after the destructor's
        // unsubscribe() - it must therefore never touch `this`. Owning the
        // flag through a shared_ptr the handler also holds keeps it alive for exactly
        // as long as either side needs it.
        std::shared_ptr<std::atomic<bool>> reloadRequested =
            std::make_shared<std::atomic<bool>>(false);

        // Preview settings
        char textInputBuffer[1024] = {};
        float previewFontSize = 32.0f;
        float atlasZoom = 1.0f;
        bool showCharacterGrid = false;
        bool showAtlasPreview = false;

    public:
        explicit FontPreviewWindow(const std::string& filePath);
        ~FontPreviewWindow() override;
        void draw() override;
        bool shouldClose() const override { return !isOpen; }

    private:
        void startAsyncLoad();
        void updateAsyncLoading();
        void reloadFromDisk();
        FontLoadResult loadFontBackground(const std::string& path);

        void drawInfoPanel();
        // VK-1636: which of the three styled sibling faces exist next to this font,
        // i.e. which of Bold / Italic / BoldItalic are real rather than synthesized.
        void drawStyleFamilyPanel();
        void drawPreviewPanel();
        void drawTextPreview();
        void drawCharacterGrid();
        void drawAtlasPreview();
        void drawLoadingIndicator();

        void renderTextWithGlyphs(const std::string& text, float fontSize, ImVec2 startPos);
    };
}
