#include <doctest.h>

#include <components/Components.hpp>
#include <controllers/offscreen/FramePreparationSystem.hpp>
#include <controllers/offscreen/UICommon.hpp>
#include <controllers/offscreen/UIInteractionSystem.hpp>
#include <data/EntityConversion.hpp>
#include <events/EventDispatcher.hpp>
#include <events/ui/UIEvents.hpp>
#include <impl/components/UIComponentService.hpp>
#include <scene/EntityRegistry.hpp>

#include <entt/entt.hpp>
#include <algorithm>
#include <format>
#include <functional>
#include <map>
#include <string>
#include <vector>

// A script may destroy its own entity, the parent of it or another widget in any UI callback, and Entity.destroy does it
// at once. So a UI pass or service function publishes only when it is done with its components. Each story below runs once
// as it is, then once for every event and every entity that can go in the callback of that event: the same events come in
// the same order, and the widget that takes the place of the destroyed one in the component pool keeps its values.

namespace
{
    using controllers::offscreen::FrameContext;
    using controllers::offscreen::UIInteractionSystem;
    namespace ui_events = events::ui;

    constexpr float kWidth = 1920.0f;
    constexpr float kHeight = 1080.0f;
    constexpr int kEnter = 257;
    constexpr int kEscape = 256;

    enum class Mouse { Up, Pressed, Down, Released };

    struct Frame
    {
        Mouse mouse = Mouse::Up;
        std::string typed;
        int key = 0;
    };

    std::string joined(const std::vector<std::string>& lines)
    {
        std::string text;
        for (const std::string& line : lines)
            text += text.empty() ? line : ", " + line;
        return text;
    }

    // A canvas with a panel ("Parent"). The widget under test and what belongs to it are in the panel. "Bystander" is a
    // widget of the same kind outside it and is made last, so it is what moves into the place of a destroyed one.
    struct UiScene
    {
        entt::registry& registry = scene::EntityRegistry::getRegistry();
        UIInteractionSystem ui;
        services::UIComponentService service{nullptr};
        std::map<std::string, entt::entity> entities;
        glm::vec2 pointer{-10.0f, -10.0f};

        bool recording = false;
        std::vector<std::string> log;
        std::string doomed;  // goes in the callback of event number `doomedAt`
        size_t doomedAt = 0;

        UiScene()
        {
            events::EventDispatcher::instance().clear();
            resetUiState();
            make("Canvas", "");
            registry.emplace<components::UICanvasComponent>(at("Canvas"));
            place("Canvas", 0.0f, 1.0f);
            make("Parent", "Canvas");
            listen();
        }

        ~UiScene()
        {
            events::EventDispatcher::instance().clear();
            destroy("Canvas");
            resetUiState();
        }

        UiScene(const UiScene&) = delete;
        UiScene& operator=(const UiScene&) = delete;

        entt::entity at(const std::string& name) const { return entities.at(name); }
        services::EntityHandle handle(const std::string& name) const { return services::internal::toHandle(at(name)); }

        entt::entity make(const std::string& name, const std::string& parent = "Parent")
        {
            const entt::entity entity = registry.create();
            auto& nameComponent = registry.emplace<components::NameComponent>(entity);
            nameComponent.name = name;
            nameComponent.isActive = true;
            entities[name] = entity;
            if (!parent.empty())
            {
                registry.emplace<components::ParentComponent>(entity).parent = at(parent);
                registry.get_or_emplace<components::ChildrenComponent>(at(parent)).children.push_back(entity);
            }
            return entity;
        }

        // A rect over the middle fifth of the height, between two fractions of the width.
        void place(const std::string& name, float left, float right)
        {
            auto& rect = registry.emplace<components::UIRectComponent>(at(name));
            rect.anchorMin = {left, 0.4f};
            rect.anchorMax = {right, 0.6f};
        }

        template <typename Component>
        Component& widget(const std::string& name, int column, const std::string& parent = "Parent")
        {
            make(name, parent);
            place(name, 0.1f * static_cast<float>(column), 0.1f * static_cast<float>(column + 1));
            return registry.emplace<Component>(at(name));
        }

        template <typename Component>
        Component& bystander()
        {
            return widget<Component>("Bystander", 9, "Canvas");
        }

        void pointAt(const std::string& name, float x = 0.5f, float y = 0.5f)
        {
            const auto rect = controllers::offscreen::ui_common::resolvePixelRect(
                registry.get<components::UIRectComponent>(at(name)), kWidth, kHeight, 1.0f);
            pointer = {rect.x + rect.w * x, rect.y + rect.h * y};
        }

        // One frame of the UI passes, in the order of UIFrameBuilder.
        void frame(const Frame& input = {})
        {
            FrameContext ctx;
            ctx.playModeActive = true;
            ctx.viewportWidth = static_cast<uint32_t>(kWidth);
            ctx.viewportHeight = static_cast<uint32_t>(kHeight);
            ctx.mousePosition = pointer;
            ctx.leftMousePressed = input.mouse == Mouse::Pressed;
            ctx.leftMouseDown = input.mouse == Mouse::Pressed || input.mouse == Mouse::Down;
            ctx.leftMouseReleased = input.mouse == Mouse::Released;
            ctx.charInput.assign(input.typed.begin(), input.typed.end());
            ctx.isKeyPressed = [&input](int key) { return key == input.key; };
            ctx.isKeyDown = [](int) { return false; };

            ui.processWindowInteraction(ctx);
            ui.processButtonInteraction(ctx);
            ui.processCheckboxInteraction(ctx);
            ui.processTextInputInteraction(ctx);
            ui.processDropdownInteraction(ctx);
            ui.processTabsInteraction(ctx);
            ui.processSliderInteraction(ctx);
            ui.processDragDropInteraction(ctx);
            ui.processListViewInteraction(ctx);
        }

        void destroy(const std::string& name) { destroySubtree(at(name)); }

    private:
        void destroySubtree(entt::entity entity)
        {
            if (!registry.valid(entity))
                return;
            if (const auto* children = registry.try_get<components::ChildrenComponent>(entity))
            {
                const auto copy = children->children;
                for (const entt::entity child : copy)
                    destroySubtree(child);
            }
            if (const auto* parent = registry.try_get<components::ParentComponent>(entity))
            {
                if (auto* siblings = registry.try_get<components::ChildrenComponent>(parent->parent))
                    std::erase(siblings->children, entity);
            }
            registry.destroy(entity);
        }

        void resetUiState()
        {
            registry.ctx().erase<components::UIModalState>();
            components::UIDropdownComponent::activeDropdownEntity = entt::null;
            components::UIDraggableComponent::activeDragEntity = entt::null;
        }

        void record(std::string line)
        {
            if (!recording)
                return;
            log.push_back(std::move(line));
            if (!doomed.empty() && log.size() == doomedAt + 1)
                destroy(doomed);
        }

        template <typename Notification, typename Describe>
        void on(Describe describe)
        {
            events::EventDispatcher::instance().subscribe<Notification>(
                [this, describe](const Notification& n) { record(describe(n)); });
        }

        template <typename Notification>
        void named(const std::string& what)
        {
            on<Notification>([what](const Notification& n) { return what + " " + n.entityName; });
        }

        void listen()
        {
            named<ui_events::UIButtonPressedNotification>("pressed");
            named<ui_events::UIButtonReleasedNotification>("released");
            named<ui_events::UIButtonClickedNotification>("clicked");
            named<ui_events::UIButtonHoverEnterNotification>("hover");
            named<ui_events::UIButtonHoverExitNotification>("unhover");
            on<ui_events::UICheckboxToggledNotification>(
                [](const auto& n)
                {
                    return std::format("toggled {} {}->{}", n.entityName, n.previousCheckedState, n.newCheckedState);
                });
            named<ui_events::UICheckboxHoverEnterNotification>("hover");
            named<ui_events::UICheckboxHoverExitNotification>("unhover");
            named<ui_events::UITextInputFocusedNotification>("focused");
            named<ui_events::UITextInputUnfocusedNotification>("unfocused");
            on<ui_events::UITextInputSubmitNotification>(
                [](const auto& n) { return "submit " + n.entityName + " '" + n.text + "'"; });
            on<ui_events::UITextInputChangedNotification>(
                [](const auto& n) { return "text " + n.entityName + " '" + n.text + "'"; });
            named<ui_events::UIDropdownOpenedNotification>("opened");
            named<ui_events::UIDropdownClosedNotification>("closed");
            on<ui_events::UIDropdownSelectionChangedNotification>(
                [](const auto& n)
                {
                    return std::format("selected {} {}->{} '{}'", n.entityName, n.previousIndex, n.newIndex,
                                       n.selectedValue);
                });
            on<ui_events::UITabSelectedNotification>(
                [](const auto& n) { return std::format("tab {} {}", n.entityName, n.tabIndex); });
            on<ui_events::UITabChangedNotification>(
                [](const auto& n)
                {
                    return std::format("tab changed {} {}->{}", n.entityName, n.previousTabIndex, n.newTabIndex);
                });
            on<ui_events::UISliderValueChangedNotification>(
                [](const auto& n)
                {
                    return std::format("value {} {:.2f}->{:.2f}", n.entityName, n.previousValue, n.newValue);
                });
            named<ui_events::UISliderDragStartNotification>("drag start");
            on<ui_events::UISliderDragEndNotification>(
                [](const auto& n) { return std::format("drag end {} {:.2f}", n.entityName, n.finalValue); });
            named<ui_events::UISliderHoverEnterNotification>("hover");
            named<ui_events::UISliderHoverExitNotification>("unhover");
            on<ui_events::UIProgressBarValueChangedNotification>(
                [](const auto& n)
                {
                    return std::format("progress {} {:.2f}->{:.2f}", n.entityName, n.previousValue, n.newValue);
                });
            named<ui_events::UIProgressBarCompletedNotification>("completed");
            named<ui_events::UIDragStartNotification>("drag start");
            on<ui_events::UIDropNotification>(
                [](const auto& n) { return "drop " + n.sourceEntityName + " on " + n.targetEntityName; });
            on<ui_events::UIDragEndNotification>(
                [](const auto& n) { return std::format("drag end {} {}", n.entityName, n.wasDropped); });
            named<ui_events::UIWindowOpenedNotification>("window opened");
            named<ui_events::UIWindowClosedNotification>("window closed");
        }
    };

    struct Story
    {
        std::function<void(UiScene&)> build;    // makes "Widget", perhaps "Other", and "Bystander" last
        std::function<void(UiScene&)> act;      // the frame or the call that is looked at
        std::string events;                     // what it publishes, in order
        std::function<std::string(UiScene&)> bystander; // the values of "Bystander" that must stay
        std::function<void(UiScene&)> before = {};      // what came before it
    };

    void tell(const Story& story)
    {
        size_t eventCount = 0;
        const auto play = [&](const std::string& doomed, size_t doomedAt)
        {
            INFO("destroyed: '", doomed, "' in the callback of event ", doomedAt);
            UiScene s;
            story.build(s);
            s.frame();
            if (story.before)
                story.before(s);
            const std::string bystander = story.bystander(s);

            s.doomed = doomed;
            s.doomedAt = doomedAt;
            s.recording = true;
            story.act(s);

            CHECK(joined(s.log) == story.events);
            CHECK(story.bystander(s) == bystander);
            if (doomed.empty())
            {
                eventCount = s.log.size();
                return;
            }

            CHECK_FALSE(s.registry.valid(s.at(doomed)));

            // The frames after it know nothing of what is gone.
            s.doomed.clear();
            s.log.clear();
            s.frame({.mouse = Mouse::Down});
            s.frame({.mouse = Mouse::Released});
            s.frame({.mouse = Mouse::Pressed});
            s.frame({.mouse = Mouse::Released});
            for (const auto& [name, entity] : s.entities)
            {
                if (!s.registry.valid(entity))
                    CHECK(joined(s.log).find(name) == std::string::npos);
            }
            CHECK(story.bystander(s) == bystander);
        };

        play("", 0);

        bool hasOther = false;
        {
            UiScene s;
            story.build(s);
            hasOther = s.entities.contains("Other");
        }
        for (size_t event = 0; event < eventCount; ++event)
        {
            play("Widget", event);
            play("Parent", event);
            if (hasOther)
                play("Other", event);
        }
    }

    // ---- The widgets ----

    void twoButtons(UiScene& s)
    {
        s.widget<components::UIButtonComponent>("Widget", 1);
        s.bystander<components::UIButtonComponent>().interactable = false;
    }

    std::string buttonState(UiScene& s)
    {
        const auto& button = s.registry.get<components::UIButtonComponent>(s.at("Bystander"));
        return std::format("{} {:.3f}", static_cast<int>(button.currentState), button.currentDisplayColor.r);
    }

    std::string checkboxState(UiScene& s)
    {
        const auto& box = s.registry.get<components::UICheckboxComponent>(s.at("Bystander"));
        return std::format("{} {} {:.3f}", box.isChecked, static_cast<int>(box.currentState), box.currentDisplayColor.r);
    }

    void checkboxBystander(UiScene& s)
    {
        auto& box = s.bystander<components::UICheckboxComponent>();
        box.groupName = "elsewhere";
        box.isChecked = true;
        box.interactable = false;
    }

    void giveOptions(components::UIDropdownComponent& dropdown)
    {
        dropdown.options = {{.text = "low"}, {.text = "high"}};
        dropdown.selectedIndex = 0;
    }

    void dropdowns(UiScene& s)
    {
        giveOptions(s.widget<components::UIDropdownComponent>("Other", 1));
        giveOptions(s.widget<components::UIDropdownComponent>("Widget", 2));
        auto& bystander = s.bystander<components::UIDropdownComponent>();
        giveOptions(bystander);
        bystander.interactable = false;
    }

    std::string dropdownState(UiScene& s)
    {
        const auto& dropdown = s.registry.get<components::UIDropdownComponent>(s.at("Bystander"));
        return std::format("{} {} {} {:.3f}", dropdown.isOpen, dropdown.selectedIndex,
                           static_cast<int>(dropdown.currentState), dropdown.currentDisplayColor.r);
    }

    void sliders(UiScene& s)
    {
        s.widget<components::UISliderComponent>("Widget", 1).stepSize = 0.25f;
        auto& bystander = s.bystander<components::UISliderComponent>();
        bystander.value = 0.125f;
        bystander.interactable = false;
    }

    std::string sliderState(UiScene& s)
    {
        const auto& slider = s.registry.get<components::UISliderComponent>(s.at("Bystander"));
        return std::format("{:.3f} {} {} {:.3f}", slider.value, slider.isDragging,
                           static_cast<int>(slider.currentState), slider.currentHandleDisplayColor.r);
    }

    void pressSlider(UiScene& s)
    {
        s.pointAt("Widget", 0.95f);
        s.frame({.mouse = Mouse::Pressed});
    }

    void progressBars(UiScene& s)
    {
        s.widget<components::UIProgressBarComponent>("Widget", 1);
        s.bystander<components::UIProgressBarComponent>().value = 0.125f;
    }

    std::string progressState(UiScene& s)
    {
        const auto& bar = s.registry.get<components::UIProgressBarComponent>(s.at("Bystander"));
        return std::format("{:.3f} {}", bar.value, bar.completedFired);
    }

    void makeTabs(UiScene& s, const std::string& name, int column, const std::string& parent)
    {
        s.widget<components::UITabsComponent>(name, column, parent);
        s.make(name + "Bar", name);
        s.registry.emplace<components::UILayoutGroupComponent>(s.at(name + "Bar"));
        for (int i = 0; i < 2; ++i)
        {
            const std::string button = name + "Button" + std::to_string(i);
            s.make(button, name + "Bar");
            s.place(button, 0.1f * static_cast<float>(column + i), 0.1f * static_cast<float>(column + i + 1));
            s.make(name + "Pane" + std::to_string(i), name);
        }
    }

    void tabs(UiScene& s)
    {
        makeTabs(s, "Widget", 1, "Parent");
        makeTabs(s, "Bystander", 7, "Canvas");
    }

    std::string tabsState(UiScene& s)
    {
        const auto& bystander = s.registry.get<components::UITabsComponent>(s.at("Bystander"));
        return std::format("{} {} {}", bystander.activeTabIndex, bystander.previousTabIndex,
                           s.registry.get<components::NameComponent>(s.at("BystanderPane0")).isActive);
    }

    void textInputs(UiScene& s)
    {
        s.widget<components::UITextInputComponent>("Other", 1);
        s.widget<components::UITextInputComponent>("Widget", 2);
        auto& bystander = s.bystander<components::UITextInputComponent>();
        bystander.text = "a longer text that stays";
        bystander.cursorPosition = 9;
        bystander.interactable = false;
    }

    std::string textInputState(UiScene& s)
    {
        const auto& input = s.registry.get<components::UITextInputComponent>(s.at("Bystander"));
        return std::format("'{}' {} {} {:.3f}", input.text, input.cursorPosition,
                           static_cast<int>(input.currentState), input.currentDisplayColor.r);
    }

    void click(UiScene& s, const std::string& name)
    {
        s.pointAt(name);
        s.frame({.mouse = Mouse::Pressed});
        s.frame({.mouse = Mouse::Released});
    }

    void dragAndDrop(UiScene& s)
    {
        s.widget<components::UIDraggableComponent>("Widget", 1);
        s.widget<components::UIDropTargetComponent>("Other", 2);
        s.bystander<components::UIDraggableComponent>().isDragging = true; // no pass looks at it
    }

    std::string draggableState(UiScene& s)
    {
        const auto& draggable = s.registry.get<components::UIDraggableComponent>(s.at("Bystander"));
        return std::format("{} {:.1f}", draggable.isDragging, draggable.currentGhostPos.x);
    }

    void windows(UiScene& s)
    {
        s.widget<components::UIWindowComponent>("Widget", 1);
        s.bystander<components::UIWindowComponent>();
    }

    std::string windowState(UiScene& s)
    {
        const auto& window = s.registry.get<components::UIWindowComponent>(s.at("Bystander"));
        return std::format("{} {} {}", window.closeHovered, window.isDraggingWindow,
                           s.registry.get<components::NameComponent>(s.at("Bystander")).isActive);
    }
}

TEST_SUITE("UICallbacksDestroy")
{
    TEST_CASE("a button")
    {
        SUBCASE("pressed")
        {
            tell({.build = twoButtons,
                  .act = [](UiScene& s) { s.pointAt("Widget"); s.frame({.mouse = Mouse::Pressed}); },
                  .events = "pressed Widget, hover Widget",
                  .bystander = buttonState});
        }
        SUBCASE("clicked")
        {
            tell({.build = twoButtons,
                  .act = [](UiScene& s) { s.frame({.mouse = Mouse::Released}); },
                  .events = "released Widget, clicked Widget, unhover Widget",
                  .bystander = buttonState,
                  .before = [](UiScene& s) { s.pointAt("Widget"); s.frame({.mouse = Mouse::Pressed}); }});
        }
    }

    TEST_CASE("a checkbox")
    {
        SUBCASE("on its own")
        {
            tell({.build = [](UiScene& s)
                  {
                      s.widget<components::UICheckboxComponent>("Widget", 1);
                      checkboxBystander(s);
                  },
                  .act = [](UiScene& s) { s.pointAt("Widget"); s.frame({.mouse = Mouse::Released}); },
                  .events = "toggled Widget false->true, hover Widget",
                  .bystander = checkboxState});
        }
        SUBCASE("in a radio group")
        {
            tell({.build = [](UiScene& s)
                  {
                      auto& other = s.widget<components::UICheckboxComponent>("Other", 1);
                      other.groupName = "quality";
                      other.isChecked = true;
                      s.widget<components::UICheckboxComponent>("Widget", 2).groupName = "quality";
                      checkboxBystander(s);
                  },
                  .act = [](UiScene& s) { s.pointAt("Widget"); s.frame({.mouse = Mouse::Released}); },
                  .events = "toggled Other true->false, toggled Widget false->true, hover Widget",
                  .bystander = checkboxState});
        }
    }

    TEST_CASE("a dropdown")
    {
        const auto openOther = [](UiScene& s) { REQUIRE(s.service.openUIDropdown(s.handle("Other"))); };
        const auto openWidget = [](UiScene& s) { REQUIRE(s.service.openUIDropdown(s.handle("Widget"))); };

        SUBCASE("opened by a click while another is open")
        {
            tell({.build = dropdowns,
                  .act = [](UiScene& s) { s.pointAt("Widget"); s.frame({.mouse = Mouse::Released}); },
                  .events = "closed Other, opened Widget",
                  .bystander = dropdownState,
                  .before = openOther});
        }
        SUBCASE("opened by a script while another is open")
        {
            tell({.build = dropdowns,
                  .act = openWidget,
                  .events = "closed Other, opened Widget",
                  .bystander = dropdownState,
                  .before = openOther});
        }
        SUBCASE("an option is chosen")
        {
            tell({.build = dropdowns,
                  .act = [](UiScene& s) { s.pointAt("Widget", 0.5f, 2.5f); s.frame({.mouse = Mouse::Released}); },
                  .events = "selected Widget 0->1 'high', closed Widget",
                  .bystander = dropdownState,
                  .before = openWidget});
        }
        SUBCASE("closed by a click beside it")
        {
            tell({.build = dropdowns,
                  .act = [](UiScene& s) { s.pointer = {5.0f, 5.0f}; s.frame({.mouse = Mouse::Released}); },
                  .events = "closed Widget",
                  .bystander = dropdownState,
                  .before = openWidget});
        }
        SUBCASE("switched off while it is open")
        {
            tell({.build = dropdowns,
                  .act = [](UiScene& s)
                  {
                      s.registry.get<components::UIDropdownComponent>(s.at("Widget")).interactable = false;
                      s.frame();
                  },
                  .events = "closed Widget",
                  .bystander = dropdownState,
                  .before = openWidget});
        }
    }

    TEST_CASE("a slider")
    {
        SUBCASE("pressed on its track")
        {
            tell({.build = sliders,
                  .act = pressSlider,
                  .events = "value Widget 0.50->1.00, drag start Widget, hover Widget",
                  .bystander = sliderState});
        }
        SUBCASE("dragged")
        {
            tell({.build = sliders,
                  .act = [](UiScene& s) { s.pointAt("Widget", 0.45f); s.frame({.mouse = Mouse::Down}); },
                  .events = "value Widget 1.00->0.50",
                  .bystander = sliderState,
                  .before = pressSlider});
        }
        SUBCASE("let go")
        {
            tell({.build = sliders,
                  .act = [](UiScene& s) { s.frame({.mouse = Mouse::Released}); },
                  .events = "drag end Widget 1.00, hover Widget",
                  .bystander = sliderState,
                  .before = pressSlider});
        }
        SUBCASE("set by a script")
        {
            tell({.build = sliders,
                  .act = [](UiScene& s) { REQUIRE(s.service.setUISliderValue(s.handle("Widget"), 0.75f)); },
                  .events = "value Widget 0.50->0.75",
                  .bystander = sliderState});
        }
    }

    TEST_CASE("a progress bar that fills up")
    {
        tell({.build = progressBars,
              .act = [](UiScene& s) { REQUIRE(s.service.setUIProgressBarValue(s.handle("Widget"), 1.0f)); },
              .events = "progress Widget 0.00->1.00, completed Widget",
              .bystander = progressState});
    }

    TEST_CASE("a progress bar completes once per fill")
    {
        UiScene s;
        progressBars(s);
        s.recording = true;
        for (const float value : {1.0f, 1.0f, 0.5f, 1.0f})
            REQUIRE(s.service.setUIProgressBarValue(s.handle("Widget"), value));
        CHECK(joined(s.log) == "progress Widget 0.00->1.00, completed Widget, progress Widget 1.00->0.50, "
                               "progress Widget 0.50->1.00, completed Widget");
    }

    TEST_CASE("tabs")
    {
        SUBCASE("clicked")
        {
            tell({.build = tabs,
                  .act = [](UiScene& s) { s.pointAt("WidgetButton1"); s.frame({.mouse = Mouse::Released}); },
                  .events = "tab Widget 1, tab changed Widget 0->1",
                  .bystander = tabsState});
        }
        SUBCASE("selected by a script")
        {
            tell({.build = tabs,
                  .act = [](UiScene& s) { REQUIRE(s.service.selectTab(s.handle("Widget"), 1)); },
                  .events = "tab Widget 1, tab changed Widget 0->1",
                  .bystander = tabsState});
        }
    }

    TEST_CASE("a text input")
    {
        SUBCASE("takes the focus from another")
        {
            tell({.build = textInputs,
                  .act = [](UiScene& s) { s.pointAt("Widget"); s.frame({.mouse = Mouse::Pressed}); },
                  .events = "unfocused Other, focused Widget",
                  .bystander = textInputState,
                  .before = [](UiScene& s) { click(s, "Other"); }});
        }
        SUBCASE("loses the focus")
        {
            tell({.build = textInputs,
                  .act = [](UiScene& s) { s.frame({.key = kEscape}); },
                  .events = "unfocused Widget",
                  .bystander = textInputState,
                  .before = [](UiScene& s) { click(s, "Widget"); }});
        }
        SUBCASE("is typed into")
        {
            tell({.build = textInputs,
                  .act = [](UiScene& s) { s.frame({.typed = "hi"}); },
                  .events = "text Widget 'hi'",
                  .bystander = textInputState,
                  .before = [](UiScene& s) { click(s, "Widget"); }});
        }
        SUBCASE("is sent")
        {
            tell({.build = textInputs,
                  .act = [](UiScene& s) { s.frame({.key = kEnter}); },
                  .events = "submit Widget 'hi'",
                  .bystander = textInputState,
                  .before = [](UiScene& s) { click(s, "Widget"); s.frame({.typed = "hi"}); }});
        }
    }

    TEST_CASE("a text input that is typed into and sent in one frame")
    {
        UiScene s;
        textInputs(s);
        click(s, "Widget");
        const std::string bystander = textInputState(s);
        s.recording = true;
        const Frame input{.typed = "hi", .key = kEnter};

        SUBCASE("says both")
        {
            s.frame(input);
            CHECK(joined(s.log) == "submit Widget 'hi', text Widget 'hi'");
        }
        SUBCASE("says no more about its text when the first callback destroys it")
        {
            s.doomed = "Widget";
            s.frame(input);
            CHECK(joined(s.log) == "submit Widget 'hi'");
        }
        CHECK(textInputState(s) == bystander);
    }

    TEST_CASE("drag and drop")
    {
        const auto grab = [](UiScene& s) { s.pointAt("Widget"); s.frame({.mouse = Mouse::Pressed}); };

        SUBCASE("starts")
        {
            tell({.build = dragAndDrop, .act = grab, .events = "drag start Widget", .bystander = draggableState});
        }
        SUBCASE("ends on a target")
        {
            tell({.build = dragAndDrop,
                  .act = [](UiScene& s) { s.pointAt("Other"); s.frame({.mouse = Mouse::Released}); },
                  .events = "drop Widget on Other, drag end Widget true",
                  .bystander = draggableState,
                  .before = grab});
        }
    }

    TEST_CASE("a window")
    {
        SUBCASE("closed by its button")
        {
            tell({.build = windows,
                  .act = [](UiScene& s) { s.pointAt("Widget", 0.95f, 0.05f); s.frame({.mouse = Mouse::Pressed}); },
                  .events = "window closed Widget",
                  .bystander = windowState});
        }
        SUBCASE("opened and closed by a script")
        {
            const auto setOpen = [](bool open)
            {
                return [open](UiScene& s)
                {
                    REQUIRE((open ? s.service.openUIWindow(s.handle("Widget"))
                                  : s.service.closeUIWindow(s.handle("Widget"))));
                };
            };
            tell({.build = windows, .act = setOpen(true), .events = "window opened Widget", .bystander = windowState});
            tell({.build = windows, .act = setOpen(false), .events = "window closed Widget", .bystander = windowState});
        }
    }
}
