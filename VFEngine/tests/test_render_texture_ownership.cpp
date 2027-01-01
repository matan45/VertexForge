#include <doctest.h>

#include <impl/scene/ScenePersistenceService.hpp> // first: RenderTextureEvents.hpp has a services::events, which hides ::events

#include <components/ComponentClone.hpp>
#include <components/Components.hpp>
#include <data/EditorMode.hpp>
#include <data/EntityConversion.hpp>
#include <events/EventDispatcher.hpp>
#include <events/editor/EditorModeEvents.hpp>
#include <events/render/RenderTextureEvents.hpp>
#include <events/scene/EntityTransformEvents.hpp>
#include <events/scene/SceneManagementEvents.hpp>
#include <events/scene/ScenePersistenceEvents.hpp>
#include <events/world/WorldSectorEvents.hpp>
#include <impl/render/RenderTexturePlayModeHandler.hpp>
#include <impl/render/RenderTextureServiceImpl.hpp>
#include <rendertexture/RenderTextureImages.hpp>
#include <rendertexture/RenderTextureOwnership.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1924: a render texture whose entity went away stayed alive and was drawn for the rest of the session, a texture could
// be drawn into the image that the same pass sampled, and it froze while the swapchain had more images than at its
// creation. Now the id in the component is the only record of ownership, and a texture has images of its own.

namespace
{
    using components::RenderTextureComponent;
    using rendertexture::INVALID_RENDER_TEXTURE_ID;
    using rendertexture::RenderTextureId;
    using services::EditorMode;

    // Keeps the live textures as RenderTextureAdapter does; an unknown id does nothing.
    class LiveTextures : public services::IRenderTextureProvider
    {
    public:
        std::map<RenderTextureId, rendertexture::RenderTextureDesc> live;
        std::vector<RenderTextureId> destroyed;
        std::map<RenderTextureId, glm::vec3> cameras; // the position of the last updateCamera
        std::map<RenderTextureId, uint32_t> priorities;
        std::map<RenderTextureId, bool> active;
        RenderTextureId nextId = 1;
        bool fails = false;
        int creations = 0; // the failed ones too

        RenderTextureId createRenderTexture(const rendertexture::RenderTextureDesc& desc) override
        {
            ++creations;
            if (fails) throw std::runtime_error("out of memory");
            live[nextId] = desc;
            return nextId++;
        }
        void destroyRenderTexture(RenderTextureId id) override
        {
            if (live.erase(id) > 0) destroyed.push_back(id);
        }
        void updateCamera(RenderTextureId id, const glm::mat4&, const glm::mat4&, const glm::vec3& position, float, float,
                          uint32_t) override
        {
            cameras[id] = position;
        }
        void renderAll(float) override {}
        void showLatestImages() override {}
        void* getTextureHandle(RenderTextureId) const override { return nullptr; }
        uint32_t getWidth(RenderTextureId) const override { return 0; }
        uint32_t getHeight(RenderTextureId) const override { return 0; }
        bool isValid(RenderTextureId id) const override { return live.contains(id); }
        void resize(RenderTextureId id, uint32_t width, uint32_t height) override
        {
            if (fails) throw std::runtime_error("out of memory");
            live.at(id).width = width;
            live.at(id).height = height;
        }
        void setEnabled(RenderTextureId, bool) override {}
        void setActive(RenderTextureId id, bool isActive) override { active[id] = isActive; }
        void setUpdateMode(RenderTextureId id, rendertexture::UpdateMode mode) override { live.at(id).updateMode = mode; }
        void requestRender(RenderTextureId) override {}
        std::vector<services::RenderTextureDebugInfo> getActiveRenderTextures() const override
        {
            std::vector<services::RenderTextureDebugInfo> result;
            for (const auto& [id, desc] : live) result.emplace_back().textureId = id;
            return result;
        }
        void setPriority(RenderTextureId id, uint32_t priority) override { live.at(id).priority = priority; }
    };

    void changeMode(EditorMode from, EditorMode to)
    {
        events::editor::EditorModeChangedNotification notification;
        notification.previousMode = from;
        notification.currentMode = to;
        events::EventDispatcher::instance().publish(notification);
    }

    // The handler on the engine's registry, with the entities of the test only.
    struct Game
    {
        entt::registry& registry = scene::EntityRegistry::getRegistry();
        LiveTextures textures;
        services::RenderTexturePlayModeHandler handler{&textures};
        std::vector<entt::entity> entities;

        Game()
        {
            registry.clear<RenderTextureComponent>(); // of other tests
            handler.subscribeToEvents();
        }
        ~Game()
        {
            for (const auto entity : entities)
                if (registry.valid(entity)) registry.destroy(entity);
        }

        entt::entity add(const glm::vec3& cameraPosition)
        {
            const auto entity = entities.emplace_back(registry.create());
            registry.emplace<components::TransformComponent>(entity).position = cameraPosition;
            registry.emplace<components::CameraComponent>(entity);
            return entity;
        }
        entt::entity addScreen(const glm::vec3& cameraPosition = {})
        {
            const auto entity = add(cameraPosition);
            registry.emplace<RenderTextureComponent>(entity);
            return entity;
        }
        entt::entity addWithoutCamera()
        {
            const auto entity = entities.emplace_back(registry.create());
            registry.emplace<RenderTextureComponent>(entity);
            return entity;
        }

        RenderTextureComponent& component(entt::entity entity) { return registry.get<RenderTextureComponent>(entity); }
        RenderTextureId textureOf(entt::entity entity) { return component(entity).textureId; }
        void play() { changeMode(EditorMode::Edit, EditorMode::Play); }
        void stop() { changeMode(EditorMode::Play, EditorMode::Edit); }
    };

    // An engine source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const auto path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // The text from `signature` to the next `next`; both must exist.
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }

    scene::Entity childNamed(const scene::Entity& parent, const std::string& name)
    {
        for (const auto& child : parent.getChildren())
        {
            if (child.getName() == name) return child;
        }
        FAIL("no child named ", name);
        return {};
    }

    // Kiosk -> KioskGate (camera), KioskScreen (texture, seen from KioskGate), KioskHud (image of KioskScreen). Both
    // references are names only, as in a file.
    scene::Entity buildKiosk(scene::SceneGraphSystem& graph)
    {
        scene::Entity kiosk("Kiosk");
        graph.addChild(graph.GetRoot(), kiosk);

        scene::Entity gate("KioskGate");
        gate.addComponent<components::CameraComponent>();
        graph.addChild(kiosk, gate);

        scene::Entity screen("KioskScreen");
        auto& texture = screen.addComponent<RenderTextureComponent>();
        texture.textureId = 77; // of the running game: in no file
        texture.width = 320;
        texture.height = 200;
        texture.updateMode = rendertexture::UpdateMode::FixedInterval;
        texture.fixedIntervalSeconds = 0.25f;
        texture.clearColor = glm::vec4(0.25f, 0.5f, 0.75f, 0.5f);
        texture.priority = 3;
        texture.renderShadows = true;
        texture.tonemap = false;
        texture.sourceCameraName = "KioskGate";
        graph.addChild(kiosk, screen);

        scene::Entity hud("KioskHud");
        hud.addComponent<components::UIImageComponent>().renderTextureSourceName = "KioskScreen";
        graph.addChild(kiosk, hud);
        return kiosk;
    }

    // The arrived kiosk has a live texture with its settings, seen from its own camera, and its image shows it.
    void checkKiosk(const scene::Entity& kiosk, LiveTextures& textures)
    {
        const scene::Entity screen = childNamed(kiosk, "KioskScreen");
        REQUIRE(screen.hasComponent<RenderTextureComponent>());
        const auto& texture = screen.getComponent<RenderTextureComponent>();
        CHECK(texture.sourceCameraName == "KioskGate");
        CHECK(texture.sourceCamera == childNamed(kiosk, "KioskGate").getHandle());
        CHECK(childNamed(kiosk, "KioskHud").getComponent<components::UIImageComponent>().renderTextureSource ==
              screen.getHandle());

        REQUIRE(textures.live.size() == 1);
        REQUIRE(textures.live.contains(texture.textureId));
        const auto& desc = textures.live.at(texture.textureId);
        CHECK(desc.width == 320u);
        CHECK(desc.height == 200u);
        CHECK(desc.updateMode == rendertexture::UpdateMode::FixedInterval);
        CHECK(desc.fixedIntervalSeconds == 0.25f);
        CHECK(desc.clearColor == glm::vec4(0.25f, 0.5f, 0.75f, 0.5f));
        CHECK(desc.priority == 3u);
        CHECK(desc.renderShadows);
        CHECK_FALSE(desc.tonemap);
    }

    size_t occurrences(const std::string& code, const std::string& needle)
    {
        size_t count = 0;
        for (size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + needle.size())) ++count;
        return count;
    }
}

TEST_SUITE("RenderTextureOwnership")
{
    TEST_CASE("a texture that no component names is unowned")
    {
        using rendertexture::unownedTextures;
        using Ids = std::vector<RenderTextureId>;
        CHECK(unownedTextures({}, {1, 2}).empty());
        CHECK(unownedTextures({1, 2}, {1, 2}).empty());
        CHECK(unownedTextures({5, 1, 3}, {1}) == Ids{5, 3}); // in the order given
        CHECK(unownedTextures({4}, {}) == Ids{4});
        CHECK(unownedTextures({4}, {INVALID_RENDER_TEXTURE_ID, 9}) == Ids{4}); // 9 is not alive: nothing to do
    }

    TEST_CASE("the next image is never the shown one, and every image gets its turn")
    {
        for (const uint32_t count : {2u, 3u})
        {
            CAPTURE(count);
            std::set<uint32_t> used;
            uint32_t shown = 0;
            for (uint32_t render = 0; render < count; ++render)
            {
                const uint32_t next = rendertexture::nextImage(shown, count);
                CHECK(next != shown);
                CHECK(next < count);
                used.insert(next);
                shown = next;
            }
            CHECK(used.size() == count);
        }
    }

    TEST_CASE("a texture goes when its entity, its component or its id goes, once, and the others stay")
    {
        Game game;
        const auto kept = game.addScreen();
        const auto deleted = game.addScreen();
        const auto removed = game.addScreen();
        const auto replaced = game.addScreen();
        const auto scripted = game.addWithoutCamera();
        game.play();
        REQUIRE(game.textures.live.size() == 4);
        game.component(scripted).textureId = game.textures.createRenderTexture({}); // what _native_rtt_create does

        const std::set<RenderTextureId> gone{game.textureOf(deleted), game.textureOf(removed), game.textureOf(replaced),
                                             game.textureOf(scripted)};
        REQUIRE(gone.size() == 4);
        const auto keptTexture = game.textureOf(kept);
        game.handler.syncWithComponents();
        CHECK(game.textures.destroyed.empty());

        game.registry.destroy(deleted);
        game.registry.destroy(scripted);
        game.registry.remove<RenderTextureComponent>(removed);
        game.registry.emplace_or_replace<RenderTextureComponent>(replaced);
        game.handler.syncWithComponents();
        game.handler.syncWithComponents();
        CHECK(game.textures.destroyed.size() == 4);
        CHECK(std::set<RenderTextureId>(game.textures.destroyed.begin(), game.textures.destroyed.end()) == gone);
        CHECK(game.textures.live.contains(keptTexture));
        CHECK(game.textureOf(kept) == keptTexture);
        // The replaced component has a camera and no texture: it gets a new one.
        CHECK(game.textures.live.size() == 2);
        CHECK(game.textures.live.contains(game.textureOf(replaced)));
    }

    TEST_CASE("a texture made after Play ended goes too")
    {
        Game game;
        const auto screen = game.addScreen();
        game.play();
        game.stop();
        CHECK(game.textures.live.empty());
        CHECK(game.textureOf(screen) == INVALID_RENDER_TEXTURE_ID);

        // A script's onDestroy makes one; then the restored scene replaces the entity.
        game.component(screen).textureId = game.textures.createRenderTexture({});
        game.registry.destroy(screen);
        game.handler.syncWithComponents();
        CHECK(game.textures.live.empty());
        CHECK(game.textures.destroyed.size() == 2);
    }

    TEST_CASE("a texture that a script made follows its entity's camera, or its source camera")
    {
        Game game;
        const auto own = game.addScreen({1.0f, 2.0f, 3.0f});
        game.component(own).enabled = false; // Play makes none
        const auto source = game.add({4.0f, 5.0f, 6.0f});
        const auto fed = game.addWithoutCamera();
        const auto idle = game.addWithoutCamera(); // no texture: nothing to update
        game.play();
        REQUIRE(game.textures.live.empty());

        game.component(own).textureId = game.textures.createRenderTexture({});
        game.component(fed).textureId = game.textures.createRenderTexture({});
        game.component(fed).sourceCamera = source;
        game.component(idle).sourceCamera = source;
        game.handler.update(0.0f);

        CHECK(game.textures.cameras.size() == 2);
        CHECK(game.textures.cameras[game.textureOf(own)] == glm::vec3(1.0f, 2.0f, 3.0f));
        CHECK(game.textures.cameras[game.textureOf(fed)] == glm::vec3(4.0f, 5.0f, 6.0f));
    }

    TEST_CASE("the entities that come in during Play get their textures in the same frame")
    {
        auto& dispatcher = events::EventDispatcher::instance();
        Game game;
        game.play();

        // The exported game plays before its first scene is there, so each of these must do.
        const std::pair<const char*, void (*)()> arrivals[] = {
            {"scene", [] { events::EventDispatcher::instance().publish(events::scene::SceneLoadedNotification{}); }},
            {"additive scene",
             [] { events::EventDispatcher::instance().publish(events::scene::AdditiveSceneLoadedNotification{}); }},
            {"sector", [] { events::EventDispatcher::instance().publish(events::world::SectorLoadedNotification{}); }},
            {"prefab", [] { events::EventDispatcher::instance().publish(events::scene::PrefabInstantiatedNotification{}); }},
            {"copy", [] { events::EventDispatcher::instance().publish(events::scene::EntityDuplicatedNotification{}); }},
            {"paste", [] { events::EventDispatcher::instance().publish(events::scene::EntityCreatedNotification{}); }},
        };
        size_t expected = 0;
        for (const auto& [name, publish] : arrivals)
        {
            CAPTURE(name);
            const auto screen = game.addScreen();
            publish();
            CHECK(game.textureOf(screen) == INVALID_RENDER_TEXTURE_ID); // not in the notification
            game.handler.syncWithComponents();
            CHECK(game.textureOf(screen) != INVALID_RENDER_TEXTURE_ID);
            CHECK(game.textures.live.size() == ++expected); // the ones before keep theirs
        }
        CHECK(game.textures.destroyed.empty());

        // One that the game destroyed on purpose stays away (_native_rtt_destroy clears both).
        const auto closed = game.addScreen();
        game.component(closed).enabled = false;
        dispatcher.publish(events::world::SectorLoadedNotification{});
        game.handler.syncWithComponents();
        CHECK(game.textureOf(closed) == INVALID_RENDER_TEXTURE_ID);
    }

    TEST_CASE("VK-1964: an entity that is switched on during Play gets its texture, also below a parent")
    {
        Game game;
        const auto panel = game.entities.emplace_back(game.registry.create());
        game.registry.emplace<components::NameComponent>(panel).isActive = false;
        const auto inPanel = game.addScreen();
        game.registry.emplace<components::ParentComponent>(inPanel).parent = panel;
        const auto off = game.addScreen();
        game.registry.emplace<components::NameComponent>(off).isActive = false;
        const auto disabled = game.addScreen();
        game.component(disabled).enabled = false;
        game.play();
        game.handler.syncWithComponents();
        CHECK(game.textures.live.empty());

        // Nobody publishes any of these.
        game.registry.get<components::NameComponent>(panel).isActive = true;
        game.handler.syncWithComponents();
        CHECK(game.textures.live.size() == 1);
        const auto texture = game.textureOf(inPanel);
        CHECK(texture != INVALID_RENDER_TEXTURE_ID);

        game.registry.get<components::NameComponent>(off).isActive = true;
        game.component(disabled).enabled = true; // in the inspector
        const auto added = game.addScreen();
        game.handler.syncWithComponents();
        CHECK(game.textureOf(off) != INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textureOf(disabled) != INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textureOf(added) != INVALID_RENDER_TEXTURE_ID);

        // Switched off and on again it keeps the one it has.
        game.registry.get<components::NameComponent>(panel).isActive = false;
        game.handler.syncWithComponents();
        game.registry.get<components::NameComponent>(panel).isActive = true;
        game.handler.syncWithComponents();
        CHECK(game.textureOf(inPanel) == texture);
        CHECK(game.textures.creations == 4);
        CHECK(game.textures.destroyed.empty());
    }

    TEST_CASE("VK-1964: a texture that cannot be made is not tried every frame")
    {
        Game game;
        const auto screen = game.addScreen();
        game.registry.emplace<components::NameComponent>(screen);
        game.textures.fails = true;
        game.play();
        for (int frame = 0; frame < 3; ++frame) game.handler.syncWithComponents();
        CHECK(game.textures.creations == 1);

        // Another one is not held up by it.
        game.textures.fails = false;
        const auto other = game.addScreen();
        game.handler.syncWithComponents();
        CHECK(game.textureOf(other) != INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textureOf(screen) == INVALID_RENDER_TEXTURE_ID);

        // Off once: whoever switches it on wants it to be tried again.
        game.registry.get<components::NameComponent>(screen).isActive = false;
        game.handler.syncWithComponents();
        game.registry.get<components::NameComponent>(screen).isActive = true;
        game.handler.syncWithComponents();
        CHECK(game.textureOf(screen) != INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textures.creations == 3);
    }

    TEST_CASE("an entity that knows only the name of its source camera gets its texture")
    {
        Game game;
        const auto camera = game.add({7.0f, 8.0f, 9.0f});
        game.registry.emplace<components::NameComponent>(camera).name = "OwnershipGate";
        const auto placed = game.addWithoutCamera(); // in Edit mode
        game.component(placed).sourceCameraName = "OwnershipGate";
        const auto lost = game.addWithoutCamera();
        game.component(lost).sourceCameraName = "OwnershipNoSuchCamera";
        game.play();
        CHECK(game.component(placed).sourceCamera == camera);
        CHECK(game.textureOf(placed) != INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textureOf(lost) == INVALID_RENDER_TEXTURE_ID);

        const auto arrived = game.addWithoutCamera();
        game.component(arrived).sourceCameraName = "OwnershipGate";
        events::EventDispatcher::instance().publish(events::scene::PrefabInstantiatedNotification{});
        game.handler.syncWithComponents();
        REQUIRE(game.textureOf(arrived) != INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textures.live.size() == 2);

        game.handler.update(0.0f);
        CHECK(game.textures.cameras[game.textureOf(arrived)] == glm::vec3(7.0f, 8.0f, 9.0f));
    }

    TEST_CASE("a prefab that is open in an editor window gets no texture")
    {
        Game game;
        const auto prefabRoot = game.entities.emplace_back(game.registry.create());
        game.registry.emplace<components::PreviewSandboxTagComponent>(prefabRoot);
        const auto layerRoot = game.entities.emplace_back(game.registry.create());
        game.registry.emplace<components::UIPreviewTagComponent>(layerRoot);
        const auto sceneRoot = game.entities.emplace_back(game.registry.create());

        const auto addUnder = [&game](entt::entity parent)
        {
            const auto screen = game.addScreen();
            game.registry.emplace<components::ParentComponent>(screen).parent = parent;
            return screen;
        };
        const auto inPrefab = addUnder(prefabRoot);
        const auto deeper = addUnder(inPrefab);
        const auto inLayer = addUnder(layerRoot);
        const auto inScene = addUnder(sceneRoot);
        game.play();
        CHECK(game.textureOf(inPrefab) == INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textureOf(deeper) == INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textureOf(inLayer) == INVALID_RENDER_TEXTURE_ID);
        CHECK(game.textureOf(inScene) != INVALID_RENDER_TEXTURE_ID);
    }

    TEST_CASE("a prefab brings its render texture into Play")
    {
        const auto file = std::filesystem::temp_directory_path() / "vf_render_texture_ownership.vfPrefab";
        auto graph = std::make_shared<scene::SceneGraphSystem>();
        services::ScenePersistenceService persistence(graph, nullptr);
        const scene::Entity kiosk = buildKiosk(*graph);
        REQUIRE(persistence.savePrefab(services::internal::toHandle(kiosk.getHandle()), file.string()));
        graph->clearScene();

        Game game;
        game.play();
        const auto placed = persistence.loadPrefab(file.string(), std::nullopt);
        REQUIRE(placed.has_value());
        game.handler.syncWithComponents();
        checkKiosk(scene::Entity(services::internal::fromHandle(*placed)), game.textures);

        graph->clearScene();
        std::error_code ec;
        std::filesystem::remove(file, ec);
    }

    TEST_CASE("a paste, and the undo of a delete, bring their render texture into Play")
    {
        auto graph = std::make_shared<scene::SceneGraphSystem>();
        services::ScenePersistenceService persistence(graph, nullptr);
        scene::Entity kiosk = buildKiosk(*graph);
        const std::string copy = persistence.copyEntityToJson(services::internal::toHandle(kiosk.getHandle()));
        graph->removeEntity(kiosk);

        Game game;
        game.play();
        const auto pasted = persistence.instantiateEntityFromJson(copy, std::nullopt);
        REQUIRE(pasted.has_value());
        game.handler.syncWithComponents();
        checkKiosk(scene::Entity(services::internal::fromHandle(*pasted)), game.textures);
        graph->clearScene();
    }

    TEST_CASE("a scene that loads in Edit mode gets no textures")
    {
        Game game;
        const auto screen = game.addScreen();
        events::EventDispatcher::instance().publish(events::scene::SceneLoadedNotification{});
        game.handler.syncWithComponents();
        CHECK(game.textureOf(screen) == INVALID_RENDER_TEXTURE_ID);

        game.play();
        game.stop();
        events::EventDispatcher::instance().publish(events::scene::SceneLoadedNotification{}); // Stop restores the scene
        game.handler.syncWithComponents();
        CHECK(game.textures.live.empty());
    }

    TEST_CASE("a texture that cannot be made does not end the frame, and spawns do not try it again")
    {
        Game game;
        const auto screen = game.addScreen();
        game.textures.fails = true;
        CHECK_NOTHROW(game.play());
        CHECK(game.textures.creations == 1);

        // Every spawned entity is an arrival, and each try waits for memory and writes a log line.
        for (int spawn = 0; spawn < 3; ++spawn)
        {
            events::EventDispatcher::instance().publish(events::scene::EntityCreatedNotification{});
            CHECK_NOTHROW(game.handler.syncWithComponents());
        }
        CHECK(game.textures.creations == 1);

        game.textures.fails = false;
        game.stop();
        game.play();
        CHECK(game.textureOf(screen) != INVALID_RENDER_TEXTURE_ID);
    }

    TEST_CASE("VK-1964: the texture of an entity that is switched off is not drawn")
    {
        Game game;
        const auto panel = game.entities.emplace_back(game.registry.create());
        game.registry.emplace<components::NameComponent>(panel);
        const auto monitor = game.addScreen();
        game.registry.emplace<components::ParentComponent>(monitor).parent = panel;
        const auto other = game.addScreen();
        game.play();
        game.handler.update(0.0f);
        const auto texture = game.textureOf(monitor);
        CHECK(game.textures.active[texture]);
        CHECK(game.textures.active[game.textureOf(other)]);

        game.registry.get<components::NameComponent>(panel).isActive = false;
        game.textures.cameras.clear();
        game.handler.syncWithComponents();
        game.handler.update(0.0f);
        CHECK_FALSE(game.textures.active[texture]);
        CHECK(game.textures.active[game.textureOf(other)]);
        CHECK_FALSE(game.textures.cameras.contains(texture));
        CHECK(game.textureOf(monitor) == texture); // with its last picture

        game.registry.get<components::NameComponent>(panel).isActive = true;
        game.handler.update(0.0f);
        CHECK(game.textures.active[texture]);
        CHECK(game.textures.cameras.contains(texture));
    }

    TEST_CASE("a copy of an entity keeps its render texture settings, not the texture")
    {
        scene::Entity source("Screen");
        scene::Entity copy("Screen (Copy)");
        auto& component = source.addComponent<RenderTextureComponent>();
        component.textureId = 7;
        component.width = 320;
        component.priority = 3;
        component.sourceCameraName = "Gate";
        source.addComponent<components::ShadowOverrideComponent>().depthBias = 0.25f;

        components::cloneOptionalComponents(source, copy);

        REQUIRE(copy.hasComponent<RenderTextureComponent>());
        const auto& cloned = copy.getComponent<RenderTextureComponent>();
        CHECK(cloned.textureId == INVALID_RENDER_TEXTURE_ID);
        CHECK(cloned.width == 320u);
        CHECK(cloned.priority == 3u);
        CHECK(cloned.sourceCameraName == "Gate");
        REQUIRE(copy.hasComponent<components::ShadowOverrideComponent>());
        CHECK(copy.getComponent<components::ShadowOverrideComponent>().depthBias == 0.25f);

        scene::EntityRegistry::getRegistry().destroy(source.getHandle());
        scene::EntityRegistry::getRegistry().destroy(copy.getHandle());
    }

    TEST_CASE("a script changes the update mode and the priority of a live texture")
    {
        namespace rtt = services::events::rendertexture;
        auto& dispatcher = events::EventDispatcher::instance();
        LiveTextures textures;
        services::RenderTextureServiceImpl service(&textures);
        service.registerEventHandlers();

        rtt::CreateRenderTextureCommand create;
        const auto id = dispatcher.execute(create);
        rtt::SetRenderTextureUpdateModeCommand mode;
        mode.textureId = id;
        mode.mode = rendertexture::UpdateMode::OnDemand;
        dispatcher.execute(mode);
        rtt::SetRenderTexturePriorityCommand priority;
        priority.textureId = id;
        priority.priority = 9;
        dispatcher.execute(priority);
        CHECK(textures.live.at(id).updateMode == rendertexture::UpdateMode::OnDemand);
        CHECK(textures.live.at(id).priority == 9u);

        // VK-1964: a resize without room reaches the script, which leaves the component's size alone then.
        rtt::ResizeRenderTextureCommand resize;
        resize.textureId = id;
        resize.width = 1024;
        resize.height = 256;
        dispatcher.execute(resize);
        CHECK(textures.live.at(id).width == 1024u);
        resize.width = 16384;
        textures.fails = true;
        CHECK_THROWS_AS(dispatcher.execute(resize), std::runtime_error);
        CHECK(textures.live.at(id).width == 1024u);

        dispatcher.unregisterCommandHandler<rtt::CreateRenderTextureCommand>();
        dispatcher.unregisterCommandHandler<rtt::DestroyRenderTextureCommand>();
        dispatcher.unregisterCommandHandler<rtt::UpdateRenderTextureCameraCommand>();
        dispatcher.unregisterCommandHandler<rtt::ResizeRenderTextureCommand>();
        dispatcher.unregisterCommandHandler<rtt::SetRenderTextureEnabledCommand>();
        dispatcher.unregisterCommandHandler<rtt::SetRenderTextureUpdateModeCommand>();
        dispatcher.unregisterCommandHandler<rtt::SetRenderTexturePriorityCommand>();
        dispatcher.unregisterCommandHandler<rtt::RequestRenderTextureRenderCommand>();
        dispatcher.unregisterCommandHandler<rtt::RenderAllTexturesCommand>();
        dispatcher.unregisterQueryHandler<rtt::GetRenderTextureHandleQuery>();
        dispatcher.unregisterQueryHandler<rtt::IsRenderTextureValidQuery>();
        dispatcher.unregisterQueryHandler<rtt::GetActiveRenderTexturesQuery>();
    }

    TEST_CASE("the script natives keep the component and the live texture in step")
    {
        const std::string api = compactSource("core/adapters/api/RenderTextureAPI.cpp");
        const auto native = [&api](const std::string& name, const std::string& next)
        {
            return bodyOf(api, "\"_native_rtt_" + name + "\"", "\"_native_rtt_" + next + "\"");
        };
        CHECK(occurrences(native("setEnabled", "isEnabled"), "rttComp.enabled=enabled;") == 1);
        CHECK(occurrences(native("create", "destroy"), "createTexture(registry,entity,") == 1);
        CHECK(occurrences(bodyOf(api, "voidcreateTexture(", "voidRenderTextureAPI::registerAPI("),
                          "created->enabled=true;") == 1);
        // At once, so that the script can ask for a render in its next line.
        CHECK(occurrences(native("setEnabled", "isEnabled"),
                          "if(enabled)createTexture(registry,entity,rttComp.width,rttComp.height,rttComp.updateMode);") == 1);
        CHECK(occurrences(native("destroy", "resize"), "rttComp.enabled=false;") == 1);
        CHECK(occurrences(native("setPriority", "setUpdateMode"), "SetRenderTexturePriorityCommandcmd;") == 1);
        CHECK(occurrences(native("setUpdateMode", "getWidth"), "SetRenderTextureUpdateModeCommandcmd;") == 1);

        // A script's number is checked before it is narrowed: -1 would ask for a 4294967295 pixel wide image.
        const std::string resize = native("resize", "setCamera");
        const size_t check = resize.find("if(std::min(w,h)<1||std::max(w,h)>MAX_TEXTURE_SIZE)");
        const size_t narrow = resize.find("static_cast<uint32_t>(w)");
        REQUIRE(check != std::string::npos);
        REQUIRE(narrow != std::string::npos);
        CHECK(check < narrow);

        // VK-1964: a live texture first. When it cannot change, the component keeps the size that the images have.
        const size_t change = resize.find("if(cmd.textureId!=rendertexture::INVALID_RENDER_TEXTURE_ID)dispatcher.execute(cmd);");
        const size_t write = resize.find("rttComp.width=cmd.width;rttComp.height=cmd.height;");
        REQUIRE(change != std::string::npos);
        REQUIRE(write != std::string::npos);
        CHECK(change < write);
        CHECK(occurrences(resize, "auto&rttComp=registry.get<components::RenderTextureComponent>(entity);") == 1);
        CHECK(resize.find("auto&rttComp=") > change); // no reference is kept across the command

        // Written also while the entity waits for its texture: the RenderTextures stage makes it from the component.
        const std::string noTexture = "if(rttComp.textureId==rendertexture::INVALID_RENDER_TEXTURE_ID)";
        const std::pair<std::string, const char*> writes[] = {
            {native("setEnabled", "isEnabled"), "rttComp.enabled=enabled;"},
            {native("destroy", "resize"), "rttComp.enabled=false;"},
        };
        for (const auto& [body, write] : writes)
        {
            CAPTURE(write);
            REQUIRE(occurrences(body, noTexture) == 1);
            REQUIRE(occurrences(body, write) == 1);
            CHECK(body.find(write) < body.find(noTexture));
        }
    }

    TEST_CASE("a render texture that could not be made leaves nothing behind")
    {
        const std::string viewport = compactSource("graphics/render/RenderTextureViewPort.cpp");
        const std::string cleanUp = bodyOf(viewport, "voidRenderTextureViewPort::cleanUp(", "vk::ImageView");
        CHECK(cleanUp.find("return;") == std::string::npos);
        CHECK(occurrences(cleanUp, "if(initialized)device.getLogicalDevice().waitIdle();") == 1);
        // A second call finds none.
        CHECK(occurrences(cleanUp, "destroySampler(sampler);sampler=nullptr;") == 1);

        // In its list first, then made: a throw between the two would lose it.
        const std::string create = bodyOf(viewport, "voidRenderTextureViewPort::createOffscreenResources(",
                                          "voidRenderTextureViewPort::cleanupOffscreenResources(");
        CHECK(occurrences(create, "createImage(") == 3);
        CHECK(occurrences(create, "&depth=depthImages.emplace_back();core::ImageUtilities::createImage(") == 1);
        CHECK(occurrences(create, "&color=offscreenResources.colorImages.emplace_back();core::ImageUtilities::createImage(") ==
              1);
        CHECK(occurrences(create, "&scratch=tonemapScratchImages.emplace_back();core::ImageUtilities::createImage(") == 1);
    }

    TEST_CASE("a render texture draws into its own images; only the renderer's own data follows the swapchain")
    {
        const std::string viewport = compactSource("graphics/render/RenderTextureViewPort.cpp");
        CHECK(viewport.find("getImageCount()") == std::string::npos);
        CHECK(occurrences(viewport, "getImageIndex()") == 1);

        const std::string render = bodyOf(viewport, "RenderTextureViewPort::render(", "voidRenderTextureViewPort::cleanUp(");
        const char* const steps[] = {
            "constuint32_timageIndex=rendertexture::nextImage(lastRenderedImageIndex,IMAGE_COUNT);",
            "waitForFences(1,&inFlightFences[imageIndex],",
            "gpuRenderer->dispatchCompute(commandBuffer,core::RenderManager::getImageIndex());",
            // A throw before this leaves the fence signalled and the shown image shown.
            "resetFences(1,&inFlightFences[imageIndex]);",
            "device.submitGraphics(submitInfo,inFlightFences[imageIndex]);",
            "lastRenderedImageIndex=imageIndex;",
        };
        size_t from = 0;
        for (const char* step : steps)
        {
            CAPTURE(step);
            CHECK(occurrences(render, step) == 1);
            const size_t at = render.find(step, from);
            REQUIRE(at != std::string::npos);
            from = at;
        }

        const std::string header = compactSource("graphics/render/RenderTextureViewPort.hpp");
        CHECK(header.find("IMAGE_COUNT=core::MAX_FRAMES_IN_FLIGHT;static_assert(IMAGE_COUNT>=2);") != std::string::npos);
        CHECK(viewport.find("std::make_unique<core::CommandPool>(device,swapChain,IMAGE_COUNT)") != std::string::npos);
    }
}
