// CPU-only coverage for VK-1418: per-entity binding of the albedo material texture
// slot to a live Render Texture.
//
// Mirrors the BillboardComponent renderTextureSource re-resolve pattern (scene/EntityReference.hpp):
//   - The source's name and uuid are serialized; the entity handle is runtime-only.
//   - On scene load, deserializeMaterial clears the handle and stores the two;
//     resolveRenderTextureSourceNames re-binds the handle from them.
//   - The MaterialComponentService get/set DTO conversion round-trips the binding
//     and resolves the source entity from its name on set.
//   - The renderer reads the binding through boundAlbedoRenderTexture (VK-1899: until then only the object streaming
//     that never ran read it, so a bound screen was never drawn).
//   - Every frame shows the latest image of each render texture, and no bindless slot is repointed (VK-1899).
//
// All CPU-only: no Vulkan device, no GLFW window. Tests link ECSRegistry so the
// EntityRegistry singleton resolves to one instance across the process.

#include <doctest.h>

#include <components/Components.hpp>
#include <serialization/SceneSerialization.hpp>
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <scene/SceneGraphSystem.hpp>

#include <impl/components/MaterialComponentService.hpp>
#include <impl/render/RenderTexturePlayModeHandler.hpp>
#include <events/EventDispatcher.hpp>
#include <events/editor/EditorModeEvents.hpp>
#include <data/EntityConversion.hpp>
#include <render/gpudriven/scene/RenderTextureSlots.hpp>
#include <render/mesh/RenderTextureMaterialBinding.hpp>
#include <rendertexture/RenderTextureTypes.hpp>

#include <nlohmann/json.hpp>
#include <cctype>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

namespace
{
    scene::Entity makeEntity()
    {
        return scene::Entity(scene::EntityRegistry::getRegistry().create());
    }

    services::EntityHandle handleOf(const scene::Entity& e)
    {
        return services::internal::toHandle(e.getHandle());
    }

    vk::ImageView imageView(std::uintptr_t handle)
    {
        return vk::ImageView(reinterpret_cast<VkImageView>(handle));
    }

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

    bool contains(const std::string& code, const char* needle)
    {
        return code.find(needle) != std::string::npos;
    }

    // Hands out indices as BindlessTextureManager does: a known key keeps its index, the last freed index goes first.
    struct FakeBindlessTable
    {
        std::unordered_map<std::string, uint32_t> indices;
        std::vector<uint32_t> freeIndices;
        std::vector<uint32_t> hidden; // pointed at the default texture
        uint32_t next = 11;
        uint32_t end = 1000;
        int asked = 0;

        uint32_t add(const std::string& key)
        {
            ++asked;
            if (const auto known = indices.find(key); known != indices.end()) return known->second;
            uint32_t index = render::gpudriven::INVALID_TEXTURE_INDEX;
            if (!freeIndices.empty())
            {
                index = freeIndices.back();
                freeIndices.pop_back();
            }
            else if (next < end) index = next++;
            else return index;
            indices[key] = index;
            return index;
        }

        void show(render::gpudriven::RenderTextureSlots& slots, rendertexture::RenderTextureId id, vk::ImageView view)
        {
            slots.show(id, view, [this](const std::string& key) { return add(key); });
        }

        void release(render::gpudriven::RenderTextureSlots& slots, rendertexture::RenderTextureId id)
        {
            slots.release(id, [this](uint32_t index) { hidden.push_back(index); });
        }

        void updateScene(render::gpudriven::RenderTextureSlots& slots)
        {
            slots.onSceneUpdate([this](const std::string& key)
            {
                REQUIRE(indices.contains(key));
                freeIndices.push_back(indices[key]);
                indices.erase(key);
            });
        }
    };

    class FakeRenderTextureProvider : public services::IRenderTextureProvider
    {
    public:
        std::vector<rendertexture::RenderTextureId> live;
        std::vector<rendertexture::RenderTextureId> destroyed;
        rendertexture::RenderTextureId nextId = 1;

        rendertexture::RenderTextureId createRenderTexture(const rendertexture::RenderTextureDesc&) override
        {
            return live.emplace_back(nextId++);
        }
        void destroyRenderTexture(rendertexture::RenderTextureId id) override
        {
            std::erase(live, id);
            destroyed.push_back(id);
        }
        void updateCamera(rendertexture::RenderTextureId, const glm::mat4&, const glm::mat4&, const glm::vec3&, float,
                          float, uint32_t) override {}
        void renderAll(float) override {}
        void showLatestImages() override {}
        void* getTextureHandle(rendertexture::RenderTextureId) const override { return nullptr; }
        uint32_t getWidth(rendertexture::RenderTextureId) const override { return 0; }
        uint32_t getHeight(rendertexture::RenderTextureId) const override { return 0; }
        bool isValid(rendertexture::RenderTextureId) const override { return true; }
        void resize(rendertexture::RenderTextureId, uint32_t, uint32_t) override {}
        void setEnabled(rendertexture::RenderTextureId, bool) override {}
        void setActive(rendertexture::RenderTextureId, bool) override {}
        void setUpdateMode(rendertexture::RenderTextureId, rendertexture::UpdateMode) override {}
        void requestRender(rendertexture::RenderTextureId) override {}
        std::vector<services::RenderTextureDebugInfo> getActiveRenderTextures() const override
        {
            std::vector<services::RenderTextureDebugInfo> result;
            for (const auto id : live) result.emplace_back().textureId = id;
            return result;
        }
        void setPriority(rendertexture::RenderTextureId, uint32_t) override {}
    };
}

TEST_SUITE("MaterialRttSlotBinding")
{
    TEST_CASE("serialize/deserialize round-trips slot bindings by name and uuid, resetting the handle")
    {
        components::MaterialComponent mat;
        // A stray runtime handle must NOT be serialized.
        mat.renderTextureSlotBindings["albedo"] = {"MonitorFeed", static_cast<entt::entity>(123), 77};

        nlohmann::json j = serialization::SceneSerialization::serializeMaterial(mat);

        REQUIRE(j.contains("renderTextureSlotBindings"));
        CHECK(j["renderTextureSlotBindings"]["albedo"].get<std::string>() == "MonitorFeed");

        components::MaterialComponent loaded;
        serialization::SceneSerialization::deserializeMaterial(j, loaded);

        REQUIRE(loaded.renderTextureSlotBindings.count("albedo") == 1);
        CHECK(loaded.renderTextureSlotBindings["albedo"].sourceName == "MonitorFeed");
        // The handle is runtime-only — it must come back as null, resolved later by name.
        // Extra parens force eager bool eval, avoiding the doctest/EnTT operator== ambiguity.
        CHECK((loaded.renderTextureSlotBindings["albedo"].source == entt::null));
        CHECK(loaded.renderTextureSlotBindings["albedo"].sourceUUID == 77);

        // A prefab, or a file from before VK-1963.
        j.erase("renderTextureSlotSourceIds");
        serialization::SceneSerialization::deserializeMaterial(j, loaded);
        CHECK(loaded.renderTextureSlotBindings["albedo"].sourceName == "MonitorFeed");
        CHECK(loaded.renderTextureSlotBindings["albedo"].sourceUUID == 0);
    }

    TEST_CASE("empty-name bindings are not serialized")
    {
        components::MaterialComponent mat;
        mat.renderTextureSlotBindings["albedo"] = {"", entt::null};

        nlohmann::json j = serialization::SceneSerialization::serializeMaterial(mat);
        CHECK_FALSE(j.contains("renderTextureSlotBindings"));
    }

    TEST_CASE("resolveRenderTextureSourceNames binds the slot source from its name")
    {
        // RTT-bearing, named source entity.
        scene::Entity rttEntity = makeEntity();
        rttEntity.addComponent<components::RenderTextureComponent>();
        rttEntity.addComponent<components::NameComponent>().name = "SecurityCam";

        // Consumer entity with a material slot bound to that name, handle unresolved.
        scene::Entity meshEntity = makeEntity();
        auto& mat = meshEntity.addComponent<components::MaterialComponent>();
        mat.renderTextureSlotBindings["albedo"] = {"SecurityCam", entt::null};

        serialization::SceneSerialization::resolveRenderTextureSourceNames();

        const auto& after = meshEntity.getComponent<components::MaterialComponent>();
        CHECK(after.renderTextureSlotBindings.at("albedo").source == rttEntity.getHandle());
    }

    TEST_CASE("MaterialComponentService get/set round-trips and resolves the binding by name")
    {
        scene::Entity rttEntity = makeEntity();
        rttEntity.addComponent<components::RenderTextureComponent>();
        rttEntity.addComponent<components::NameComponent>().name = "Feed01";

        scene::Entity meshEntity = makeEntity();
        meshEntity.addComponent<components::MaterialComponent>();

        services::MaterialComponentService service(std::make_shared<scene::SceneGraphSystem>());

        // Editor commits a binding through the DTO (name carries the identity).
        services::MaterialData data;
        services::RenderTextureSlotBindingData binding;
        binding.sourceName = "Feed01";
        binding.source = services::EntityHandle::invalid(); // editor may not know the handle
        data.renderTextureSlotBindings["albedo"] = binding;

        REQUIRE(service.setMaterialData(handleOf(meshEntity), data));

        // The component must have resolved the source entity from the name.
        const auto& comp = meshEntity.getComponent<components::MaterialComponent>();
        REQUIRE(comp.renderTextureSlotBindings.count("albedo") == 1);
        CHECK(comp.renderTextureSlotBindings.at("albedo").sourceName == "Feed01");
        CHECK(comp.renderTextureSlotBindings.at("albedo").source == rttEntity.getHandle());

        // get surfaces the binding back out with the resolved handle.
        auto out = service.getMaterialData(handleOf(meshEntity));
        REQUIRE(out.has_value());
        REQUIRE(out->renderTextureSlotBindings.count("albedo") == 1);
        CHECK(out->renderTextureSlotBindings.at("albedo").sourceName == "Feed01");
        CHECK(out->renderTextureSlotBindings.at("albedo").source.isValid());
    }

    TEST_CASE("setMaterialData drops bindings with empty source names")
    {
        scene::Entity meshEntity = makeEntity();
        meshEntity.addComponent<components::MaterialComponent>();

        services::MaterialComponentService service(std::make_shared<scene::SceneGraphSystem>());

        services::MaterialData data;
        services::RenderTextureSlotBindingData binding; // empty sourceName
        data.renderTextureSlotBindings["albedo"] = binding;

        REQUIRE(service.setMaterialData(handleOf(meshEntity), data));

        const auto& comp = meshEntity.getComponent<components::MaterialComponent>();
        CHECK(comp.renderTextureSlotBindings.empty());
    }

    TEST_CASE("the albedo binding gives the render texture its source shows")
    {
        using render::mesh::boundAlbedoRenderTexture;
        constexpr auto none = rendertexture::INVALID_RENDER_TEXTURE_ID;

        entt::registry registry;
        const entt::entity source = registry.create();
        components::MaterialComponent material;
        CHECK(boundAlbedoRenderTexture(registry, material) == none); // no binding

        material.renderTextureSlotBindings["albedo"] = {"Feed", entt::null};
        CHECK(boundAlbedoRenderTexture(registry, material) == none); // name not resolved yet

        material.renderTextureSlotBindings["albedo"].source = source;
        CHECK(boundAlbedoRenderTexture(registry, material) == none); // the source has no render texture

        registry.emplace<components::RenderTextureComponent>(source);
        CHECK(boundAlbedoRenderTexture(registry, material) == none); // it has no id outside Play

        registry.get<components::RenderTextureComponent>(source).textureId = 7;
        CHECK(boundAlbedoRenderTexture(registry, material) == 7u);

        components::MaterialComponent emission;
        emission.renderTextureSlotBindings["emission"] = {"Feed", source};
        CHECK(boundAlbedoRenderTexture(registry, emission) == none); // only the albedo slot can hold one

        registry.destroy(source);
        CHECK(boundAlbedoRenderTexture(registry, material) == none);
    }

    TEST_CASE("a render texture has one bindless slot per image, and a slot never changes its image")
    {
        using render::gpudriven::INVALID_TEXTURE_INDEX;

        FakeBindlessTable table;
        render::gpudriven::RenderTextureSlots slots;
        CHECK(slots.find(7) == INVALID_TEXTURE_INDEX); // the material keeps its own texture

        table.show(slots, 7, imageView(1));
        CHECK(slots.find(7) == 11u);
        table.show(slots, 7, imageView(2));
        CHECK(slots.find(7) == 12u);

        // Paused, disabled or between two renders: the frame shows the same image again, whatever image it presents.
        for (int frame = 0; frame < 4; ++frame)
        {
            table.show(slots, 7, imageView(2));
            table.updateScene(slots);
            CHECK(slots.find(7) == 12u);
        }

        // Back to an image a pass in flight may still sample: its own slot, which nothing rewrote.
        table.show(slots, 7, imageView(1));
        CHECK(slots.find(7) == 11u);
        table.show(slots, 8, imageView(3));
        CHECK(slots.find(8) == 13u);
        CHECK(table.asked == 3);
        CHECK(table.hidden.empty());
    }

    TEST_CASE("a released slot shows the default texture at once, and its index is free some frames later")
    {
        using render::gpudriven::INVALID_TEXTURE_INDEX;

        FakeBindlessTable table;
        render::gpudriven::RenderTextureSlots slots;
        table.show(slots, 7, imageView(1));
        table.show(slots, 7, imageView(2));
        table.show(slots, 8, imageView(3));

        // A script resizes the texture. The next pre-pass still draws the old object list, which names 11 or 12.
        table.release(slots, 7);
        CHECK(table.hidden == std::vector<uint32_t>{11, 12});
        CHECK(slots.find(7) == INVALID_TEXTURE_INDEX);
        CHECK(slots.find(8) == 13u);
        table.release(slots, 7); // nothing left to release
        CHECK(table.hidden.size() == 2);

        // The new image has another slot, under another key: the table would hand out the old slot for the old key.
        table.show(slots, 7, imageView(4));
        CHECK(slots.find(7) == 14u);

        // That pre-pass has ended once MAX_FRAMES_IN_FLIGHT later frames waited for its frame.
        for (uint32_t frame = 0; frame < core::MAX_FRAMES_IN_FLIGHT; ++frame)
        {
            table.updateScene(slots);
            CHECK(table.freeIndices.empty());
        }
        table.updateScene(slots);
        CHECK(table.freeIndices == std::vector<uint32_t>{11, 12});
        table.updateScene(slots);
        CHECK(table.freeIndices.size() == 2); // each one once
        CHECK(slots.find(7) == 14u);

        // The bindless table goes, and its slots with it.
        table.release(slots, 8);
        slots.clear();
        for (int frame = 0; frame < 5; ++frame) table.updateScene(slots);
        CHECK(table.freeIndices.size() == 2);
    }

    TEST_CASE("with a full bindless table a texture keeps the last image that has a slot")
    {
        using render::gpudriven::INVALID_TEXTURE_INDEX;

        FakeBindlessTable table;
        table.end = 12; // room for one
        render::gpudriven::RenderTextureSlots slots;
        for (int frame = 0; frame < 3; ++frame)
        {
            table.show(slots, 7, imageView(1));
            CHECK(slots.find(7) == 11u);
            table.show(slots, 7, imageView(2));
            CHECK(slots.find(7) == 11u); // not the material's own texture every other frame
        }
        CHECK(table.asked == 2); // once per image: the table logs an error each time

        table.show(slots, 8, imageView(3));
        CHECK(slots.find(8) == INVALID_TEXTURE_INDEX);
        table.release(slots, 8);
        table.release(slots, 7);
        CHECK(table.hidden == std::vector<uint32_t>{11});
    }

    TEST_CASE("Stop destroys the render textures scripts made, too")
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        registry.clear<components::RenderTextureComponent>(); // of other tests
        auto camera = makeEntity();
        camera.addComponent<components::TransformComponent>();
        camera.addComponent<components::CameraComponent>();
        camera.addComponent<components::RenderTextureComponent>();
        auto scripted = makeEntity(); // no camera: only a script makes its texture
        scripted.addComponent<components::RenderTextureComponent>();
        auto unused = makeEntity();
        unused.addComponent<components::RenderTextureComponent>();

        FakeRenderTextureProvider provider;
        services::RenderTexturePlayModeHandler handler(&provider);
        handler.subscribeToEvents();
        const auto changeMode = [](services::EditorMode from, services::EditorMode to)
        {
            events::editor::EditorModeChangedNotification notification;
            notification.previousMode = from;
            notification.currentMode = to;
            events::EventDispatcher::instance().publish(notification);
        };
        const auto textureOf = [&registry](const scene::Entity& entity) -> rendertexture::RenderTextureId&
        {
            return registry.get<components::RenderTextureComponent>(entity.getHandle()).textureId;
        };

        changeMode(services::EditorMode::Edit, services::EditorMode::Play);
        CHECK(textureOf(camera) == 1u);
        CHECK(textureOf(scripted) == rendertexture::INVALID_RENDER_TEXTURE_ID);
        textureOf(scripted) = provider.createRenderTexture({}); // what _native_rtt_create does

        changeMode(services::EditorMode::Play, services::EditorMode::Edit);
        CHECK(provider.destroyed == std::vector<rendertexture::RenderTextureId>{1, 2}); // each one once
        for (const scene::Entity& entity : {camera, scripted, unused})
        {
            CHECK(textureOf(entity) == rendertexture::INVALID_RENDER_TEXTURE_ID);
            registry.destroy(entity.getHandle());
        }
    }

    TEST_CASE("every frame shows the latest image of each render texture, in a paused game too")
    {
        // Outside the check for a running game: update() renders, showLatestImages() must follow it in every frame.
        const std::string editor = compactSource("editor/handlers/EditorHandler.cpp");
        CHECK(contains(editor, "renderViewportDeferred([this](){if(!renderTexturePlayModeHandler)return;"
                               "if(editorModeService&&editorModeService->isPlayMode()&&!editorModeService->isPaused()){"
                               "floatdt=static_cast<float>(engineTime::Timer::getDeltaTime());"
                               "renderTexturePlayModeHandler->update(dt);}"
                               "renderTexturePlayModeHandler->showLatestImages();});"));
        const std::string runtime = compactSource("runtime/handlers/RuntimeHandler.cpp");
        CHECK(contains(runtime, "renderTexturePlayModeHandler->update(dt);"
                                "renderTexturePlayModeHandler->showLatestImages();"));

        const std::string adapter = compactSource("core/adapters/render/RenderTextureAdapter.cpp");
        const std::string render = bodyOf(adapter, "voidRenderTextureAdapter::renderAll(",
                                          "voidRenderTextureAdapter::showLatestImages(");
        CHECK_FALSE(contains(render, "registerExternalTexture("));
        const std::string show = bodyOf(adapter, "voidRenderTextureAdapter::showLatestImages(",
                                        "RenderTextureAdapter::getTextureHandle(");
        // A disabled texture keeps its last image. An enabled one shows its clear colour in the UI before its first
        // render, and a mesh its material's own texture.
        CHECK(contains(show, "if(!ctrl||(!ctrl->isEnabled()&&!ctrl->hasRendered()))continue;"));
        CHECK(contains(show, "registerExternalTexture(ctrl->getTextureKey(),imageIndex,view,sampler);"
                             "if(gpu&&ctrl->hasRendered()){gpu->showRenderTexture(id,view,sampler);}"));

        // The handle is ImGui's: null in the Runtime.
        const std::string controller = compactSource("graphics/controllers/RenderTextureController.cpp");
        CHECK(contains(controller, "rendered=rendered||viewport->didSubmitLastRender();"));
        const size_t resize = controller.find("voidRenderTextureController::resize(");
        REQUIRE(resize != std::string::npos);
        CHECK(controller.find("rendered=false;", resize) != std::string::npos); // the new images are empty
    }

    TEST_CASE("the renderer reads the slot of the latest image")
    {
        const std::string scene = compactSource("graphics/render/gpudriven/GPUDrivenRendererScene.cpp");
        CHECK(contains(scene, "returnrenderTextureSlots.find(id);"));
        const std::string show = bodyOf(scene, "voidGPUDrivenRenderer::showRenderTexture(",
                                        "voidGPUDrivenRenderer::releaseRenderTexture(");
        CHECK(contains(show, "bindlessTextures->registerTexture(key,view,sampler);"));
        CHECK_FALSE(contains(show, "updateTexture(")); // a submitted pre-pass may still read the slot

        const std::string release = bodyOf(scene, "voidGPUDrivenRenderer::releaseRenderTexture(",
                                           "voidGPUDrivenRenderer::beginRTTContext(");
        CHECK(contains(release, "bindlessTextures->updateTexture(slot,bindlessTextures->getDefaultImageView(),"));
        CHECK_FALSE(contains(release, "unregisterTexture(")); // the next pre-pass may name the slot
        // Before anything in the update asks the table for a slot.
        const std::string update = bodyOf(scene, "voidGPUDrivenRenderer::updateScene(", "registerSceneMaterialTextures(");
        CHECK(contains(update, "renderTextureSlots.onSceneUpdate([this](conststd::string&key)"
                               "{bindlessTextures->unregisterTexture(key);});"));
    }

    TEST_CASE("a bound screen draws its feed, and does not merge with a plain copy of the mesh")
    {
        const std::string prepare = compactSource("graphics/controllers/offscreen/FramePreparationSystem.cpp");
        CHECK(prepare.find("rd.albedoRenderTexture=render::mesh::boundAlbedoRenderTexture(registry,materialComp);") !=
              std::string::npos);
        CHECK(prepare.find("albedoRenderTexture==o.albedoRenderTexture") != std::string::npos);
        CHECK(prepare.find("std::hash<uint32_t>{}(k.albedoRenderTexture)") != std::string::npos);

        // After the material's own textures, which would overwrite it.
        const std::string buffer = compactSource("graphics/render/gpudriven/scene/MergedMeshBufferScene.cpp");
        const size_t own = buffer.find("resolveTextureIndices(obj,materialPath,resolvers.textureResolver);");
        const size_t feed = buffer.find("obj.textureIndices0.x=feedIndex;");
        REQUIRE(own != std::string::npos);
        REQUIRE(feed != std::string::npos);
        CHECK(own < feed);
    }
}
