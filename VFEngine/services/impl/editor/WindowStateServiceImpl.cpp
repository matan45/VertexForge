#include "WindowStateServiceImpl.hpp"
#include "../../Window/controllers/WindowStateController.hpp"
#include "../../Window/window/Window.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/project/ApplicationEvents.hpp"
#include "../../events/project/MainWindowEvents.hpp"
#include "../../events/input/InputEvents.hpp"
#include "../../events/render/RenderEvents.hpp"

namespace services {

    namespace {
        static_assert(minMainWindowWidth == window::placement::minContentWidth &&
                      minMainWindowHeight == window::placement::minContentHeight);

        MainWindowState mainWindowState(const window::Window& window) {
            const window::WindowState now = window.state();
            MainWindowState state;
            state.width = static_cast<uint32_t>(now.width);
            state.height = static_cast<uint32_t>(now.height);
            state.contentScale = now.contentScale;
            state.maximized = now.maximized;
            state.minimized = now.minimized;
            state.focused = now.focused;
            state.minWidth = static_cast<uint32_t>(now.limits.minWidth);
            state.minHeight = static_cast<uint32_t>(now.limits.minHeight);
            state.maxWidth = static_cast<uint32_t>(now.limits.maxWidth);
            state.maxHeight = static_cast<uint32_t>(now.limits.maxHeight);
            return state;
        }

        MainWindowChange changeMainWindow(window::Window& window, const events::application::SetMainWindowCommand& cmd) {
            using Status = MainWindowChange::Status;

            MainWindowChange change;
            change.before = mainWindowState(window);
            change.after = change.before;

            if (change.before.minimized) {
                change.status = Status::Minimized;
                return change;
            }

            if (cmd.size) {
                const auto [width, height] = *cmd.size;
                if (width < change.before.minWidth || width > change.before.maxWidth ||
                    height < change.before.minHeight || height > change.before.maxHeight) {
                    change.status = Status::OutOfRange;
                    return change;
                }
                if (!change.before.maximized && width == change.before.width && height == change.before.height) {
                    return change;
                }
                window.resizeContent(static_cast<int>(width), static_cast<int>(height));
            } else if (cmd.maximized && *cmd.maximized != change.before.maximized) {
                window.setMaximized(*cmd.maximized);
            } else {
                return change;
            }

            change.status = Status::Applied;
            change.after = mainWindowState(window);
            return change;
        }
    }

    WindowStateServiceImpl::WindowStateServiceImpl(window::Window* window)
        : window(window)
        , windowStateController(std::make_unique<window::WindowStateController>(window)) {}

    WindowStateServiceImpl::~WindowStateServiceImpl() = default;

    uint32_t WindowStateServiceImpl::getWidth() const {
        if (!windowStateController) return 0;
        return windowStateController->getWindowWidth();
    }

    uint32_t WindowStateServiceImpl::getHeight() const {
        if (!windowStateController) return 0;
        return windowStateController->getWindowHeight();
    }

    bool WindowStateServiceImpl::isMinimized() const {
        if (!windowStateController) return false;
        return windowStateController->isWindowMinimized();
    }

    bool WindowStateServiceImpl::isFocused() const {
        if (!windowStateController) return true;
        return windowStateController->isWindowFocused();
    }

    void WindowStateServiceImpl::update() {
        if (!windowStateController) return;

        auto& dispatcher = events::EventDispatcher::instance();

        // Check for window resize
        if (windowStateController->isWindowResized()) {
            events::application::WindowResizedNotification notification;
            notification.width = windowStateController->getWindowWidth();
            notification.height = windowStateController->getWindowHeight();
            dispatcher.publish(notification);
            windowStateController->resetResizeFlag();
        }

        // Check for minimize state changes
        if (windowStateController->hasMinimizeStateChanged()) {
            if (windowStateController->isWindowMinimized()) {
                events::application::WindowMinimizedNotification notification;
                dispatcher.publish(notification);
            } else {
                events::application::WindowRestoredNotification notification;
                dispatcher.publish(notification);
            }
            windowStateController->resetMinimizeStateChanged();
        }

        // Check for focus state changes
        if (windowStateController->hasFocusStateChanged()) {
            events::application::WindowFocusedNotification notification;
            notification.focused = windowStateController->isWindowFocused();
            dispatcher.publish(notification);
            windowStateController->resetFocusStateChanged();
        }
    }

    void WindowStateServiceImpl::requestClose() {
        if (window) {
            window->closeWindow();
        }

        // Publish notification
        events::application::CloseRequestedNotification notification;
        events::EventDispatcher::instance().publish(notification);
    }

    void WindowStateServiceImpl::registerEventHandlers() {
        auto& dispatcher = events::EventDispatcher::instance();

        // Command handlers
        dispatcher.registerCommandHandler<events::application::CloseCommand>(
            [this](const events::application::CloseCommand&) {
                requestClose();
            });

        // VK-1819: the editor's size and state for tools.
        dispatcher.registerQueryHandler<events::application::GetMainWindowStateQuery>(
            [this](const events::application::GetMainWindowStateQuery&) {
                return window ? mainWindowState(*window) : MainWindowState{};
            });
        dispatcher.registerCommandHandler<events::application::SetMainWindowCommand>(
            [this](const events::application::SetMainWindowCommand& cmd) {
                return window ? changeMainWindow(*window, cmd) : MainWindowChange{};
            });

        // Track the editor's play-viewport rect so scripts can query panel-relative coords.
        // Publisher: editor/windows/viewport/ViewPort.cpp. Runtime never publishes -> stays (0,0) -> fallback.
        playViewportSub = events::ScopedSubscription(
            dispatcher.subscribe<events::render::PlayViewportRectChangedNotification>(
                [this](const events::render::PlayViewportRectChangedNotification& n) {
                    playViewportOffset = n.offset;
                    playViewportSize = n.panelSize;
                }));

        dispatcher.registerQueryHandler<events::input::GetViewportMousePositionQuery>(
            [this](const events::input::GetViewportMousePositionQuery&) -> glm::vec2 {
                auto raw = events::EventDispatcher::instance().query(events::input::GetMousePositionQuery{});
                if (playViewportSize.x > 0.0f && playViewportSize.y > 0.0f) {
                    return raw - playViewportOffset;
                }
                return raw;
            });

        dispatcher.registerQueryHandler<events::application::GetViewportWidthQuery>(
            [this](const events::application::GetViewportWidthQuery&) -> uint32_t {
                if (playViewportSize.x > 0.0f) {
                    return static_cast<uint32_t>(playViewportSize.x);
                }
                return getWidth();
            });

        dispatcher.registerQueryHandler<events::application::GetViewportHeightQuery>(
            [this](const events::application::GetViewportHeightQuery&) -> uint32_t {
                if (playViewportSize.y > 0.0f) {
                    return static_cast<uint32_t>(playViewportSize.y);
                }
                return getHeight();
            });
    }

}
