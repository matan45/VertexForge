// mType headers must come first to avoid Windows macro conflicts
#include <services/ScriptInterpreter.hpp>
#include <environment/NativeContext.hpp>
#include <algorithm>
#include <limits>
#include <optional>
#include <span>

#include "RenderTextureAPI.hpp"
#include "NativeHelpers.hpp"
#include "events/EventDispatcher.hpp"
#include "events/render/RenderTextureEvents.hpp"
#include "scene/EntityReference.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/CoreComponents.hpp"
#include "data/EntityConversion.hpp"

namespace core::api
{
    namespace
    {
        constexpr int64_t MAX_TEXTURE_SIZE = 16384; // the usual limit of desktop GPUs

        std::optional<rendertexture::UpdateMode> toUpdateMode(int64_t mode)
        {
            if (mode < 0 || mode > static_cast<int64_t>(rendertexture::UpdateMode::FixedInterval))
            {
                vfLogWarning("[Script] RenderTexture: {} is not an update mode", mode);
                return std::nullopt;
            }
            return static_cast<rendertexture::UpdateMode>(mode);
        }

        uint32_t sizeOrDefault(int64_t size)
        {
            return size < 1 ? 512u : static_cast<uint32_t>(std::min(size, MAX_TEXTURE_SIZE));
        }

        // For an entity whose RenderTextureComponent has no texture. The rest of the settings are the component's.
        void createTexture(entt::registry& registry, entt::entity entity, uint32_t width, uint32_t height,
                           rendertexture::UpdateMode updateMode)
        {
            const auto& rttComp = registry.get<components::RenderTextureComponent>(entity);
            services::events::rendertexture::CreateRenderTextureCommand cmd;
            cmd.desc.width = width;
            cmd.desc.height = height;
            cmd.desc.updateMode = updateMode;
            cmd.desc.fixedIntervalSeconds = rttComp.fixedIntervalSeconds;
            cmd.desc.clearColor = rttComp.clearColor;
            cmd.desc.priority = rttComp.priority;
            cmd.desc.renderShadows = rttComp.renderShadows;
            cmd.desc.tonemap = rttComp.tonemap;

            const auto textureId = events::EventDispatcher::instance().execute(cmd);
            if (auto* created = registry.try_get<components::RenderTextureComponent>(entity))
            {
                created->textureId = textureId;
                created->width = width;
                created->height = height;
                created->updateMode = updateMode;
                created->enabled = true;
            }
        }
    }

    void RenderTextureAPI::registerAPI(services::ScriptInterpreter* interpreter)
    {
        auto& dispatcher = events::EventDispatcher::instance();

        interpreter->registerNativeFunction("_native_rtt_requestRender",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                auto& dispatcher = events::EventDispatcher::instance();
                if (args.empty())
                {
                    return value::Value(std::monostate{});
                }
                int64_t id = extractInt64(args[0]);
                if (id < 0)
                {
                    return value::Value(std::monostate{});
                }

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(id)
                });
                if (!registry.valid(entity) || !registry.all_of<
                    components::RenderTextureComponent>(entity))
                {
                    return value::Value(std::monostate{});
                }

                const auto& rttComp = registry.get<components::RenderTextureComponent>(entity);
                if (rttComp.textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                {
                    return value::Value(std::monostate{});
                }

                services::events::rendertexture::RequestRenderTextureRenderCommand cmd;
                cmd.textureId = rttComp.textureId;
                dispatcher.execute(cmd);

                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_setEnabled",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                auto& dispatcher = events::EventDispatcher::instance();
                if (args.size() < 2)
                {
                    return value::Value(std::monostate{});
                }
                int64_t id = extractInt64(args[0]);
                if (id < 0)
                {
                    return value::Value(std::monostate{});
                }

                bool enabled = false;
                if (value::isBool(args[1]))
                {
                    enabled = value::asBool(args[1]);
                }

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(id)
                });
                if (!registry.valid(entity) || !registry.all_of<
                    components::RenderTextureComponent>(entity))
                {
                    return value::Value(std::monostate{});
                }

                auto& rttComp = registry.get<components::RenderTextureComponent>(entity);
                rttComp.enabled = enabled; // also for a texture that the end of this frame makes
                if (rttComp.textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                {
                    // At once, not at the end of the frame: the script's next line may ask for a render.
                    if (enabled)
                        createTexture(registry, entity, rttComp.width, rttComp.height, rttComp.updateMode);
                    return value::Value(std::monostate{});
                }

                services::events::rendertexture::SetRenderTextureEnabledCommand cmd;
                cmd.textureId = rttComp.textureId;
                cmd.enabled = enabled;
                dispatcher.execute(cmd);

                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_isEnabled",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                if (args.empty())
                {
                    return value::Value(false);
                }
                int64_t id = extractInt64(args[0]);
                if (id < 0)
                {
                    return value::Value(false);
                }

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(id)
                });
                if (!registry.valid(entity) || !registry.all_of<
                    components::RenderTextureComponent>(entity))
                {
                    return value::Value(false);
                }

                const auto& rttComp = registry.get<components::RenderTextureComponent>(entity);
                return value::Value(rttComp.enabled);
            }});

        interpreter->registerNativeFunction("_native_rtt_create",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                if (args.size() < 4) return value::Value(std::monostate{});
                int64_t id = extractInt64(args[0]);
                if (id < 0) return value::Value(std::monostate{});

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(id)
                });
                if (!registry.valid(entity)) return value::Value(std::monostate{});
                if (!registry.all_of<components::RenderTextureComponent>(entity))
                    return value::Value(std::monostate{});

                const auto& rttComp = registry.get<components::RenderTextureComponent>(entity);
                if (rttComp.textureId != rendertexture::INVALID_RENDER_TEXTURE_ID)
                    return value::Value(std::monostate{}); // already created

                createTexture(registry, entity, sizeOrDefault(extractInt64(args[1])),
                              sizeOrDefault(extractInt64(args[2])),
                              toUpdateMode(extractInt64(args[3])).value_or(rttComp.updateMode));
                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_destroy",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                auto& dispatcher = events::EventDispatcher::instance();
                if (args.empty()) return value::Value(std::monostate{});
                int64_t id = extractInt64(args[0]);
                if (id < 0) return value::Value(std::monostate{});

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(id)
                });
                if (!registry.valid(entity) ||
                    !registry.all_of<components::RenderTextureComponent>(entity))
                    return value::Value(std::monostate{});

                auto& rttComp = registry.get<components::RenderTextureComponent>(entity);
                rttComp.enabled = false; // or the end of this frame would bring it back
                if (rttComp.textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                    return value::Value(std::monostate{});

                services::events::rendertexture::DestroyRenderTextureCommand cmd;
                cmd.textureId = rttComp.textureId;
                rttComp.textureId = rendertexture::INVALID_RENDER_TEXTURE_ID;
                dispatcher.execute(cmd);

                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_resize",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                auto& dispatcher = events::EventDispatcher::instance();
                if (args.size() < 3) return value::Value(std::monostate{});
                int64_t id = extractInt64(args[0]);
                if (id < 0) return value::Value(std::monostate{});

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(id)
                });
                if (!registry.valid(entity) ||
                    !registry.all_of<components::RenderTextureComponent>(entity))
                    return value::Value(std::monostate{});

                const int64_t w = extractInt64(args[1]);
                const int64_t h = extractInt64(args[2]);
                if (std::min(w, h) < 1 || std::max(w, h) > MAX_TEXTURE_SIZE)
                {
                    vfLogWarning("[Script] RenderTexture::resize: {}x{} is not a size of 1 to {}", w, h,
                                 MAX_TEXTURE_SIZE);
                    return value::Value(std::monostate{});
                }

                services::events::rendertexture::ResizeRenderTextureCommand cmd;
                cmd.textureId = registry.get<components::RenderTextureComponent>(entity).textureId;
                cmd.width = static_cast<uint32_t>(w);
                cmd.height = static_cast<uint32_t>(h);
                // The component follows a live texture only when that got its new size: a failure throws to the script,
                // and the texture stays as it was.
                if (cmd.textureId != rendertexture::INVALID_RENDER_TEXTURE_ID)
                    dispatcher.execute(cmd);

                auto& rttComp = registry.get<components::RenderTextureComponent>(entity);
                rttComp.width = cmd.width;
                rttComp.height = cmd.height;

                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_setCamera",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                auto& dispatcher = events::EventDispatcher::instance();
                if (args.size() < 2) return value::Value(std::monostate{});
                int64_t rttId = extractInt64(args[0]);
                int64_t camId = extractInt64(args[1]);
                if (rttId < 0 || camId < 0) return value::Value(std::monostate{});

                auto& registry = scene::EntityRegistry::getRegistry();

                auto rttEntity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(rttId)
                });
                if (!registry.valid(rttEntity) ||
                    !registry.all_of<components::RenderTextureComponent>(rttEntity))
                    return value::Value(std::monostate{});

                auto camEntity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(camId)
                });
                if (!registry.valid(camEntity) ||
                    !registry.all_of<components::CameraComponent, components::TransformComponent>(camEntity))
                    return value::Value(std::monostate{});

                const auto& rttComp = registry.get<components::RenderTextureComponent>(rttEntity);
                if (rttComp.textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                    return value::Value(std::monostate{});

                const auto& cam = registry.get<components::CameraComponent>(camEntity);
                const auto& transform = registry.get<components::TransformComponent>(camEntity);

                services::events::rendertexture::UpdateRenderTextureCameraCommand cmd;
                cmd.textureId = rttComp.textureId;
                cmd.view = cam.viewMatrix;
                cmd.projection = cam.projectionMatrix;
                cmd.cameraPos = transform.position;
                cmd.nearPlane = cam.nearPlane;
                cmd.farPlane = cam.farPlane;
                cmd.cullingMask = cam.cullingMask; // VK-1415: parity with the persistent sourceCamera path
                dispatcher.execute(cmd);

                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_setSourceCamera",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                if (args.size() < 2) return value::Value(std::monostate{});
                int64_t rttId = extractInt64(args[0]);
                int64_t camId = extractInt64(args[1]);
                if (rttId < 0) return value::Value(std::monostate{});

                auto& registry = scene::EntityRegistry::getRegistry();

                auto rttEntity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(rttId)
                });
                if (!registry.valid(rttEntity) ||
                    !registry.all_of<components::RenderTextureComponent>(rttEntity))
                    return value::Value(std::monostate{});

                auto& rttComp = registry.get<components::RenderTextureComponent>(rttEntity);

                // camId < 0 clears the reference (revert to legacy self-camera behavior).
                if (camId < 0)
                {
                    rttComp.sourceCamera = entt::null;
                    rttComp.sourceCameraName.clear();
                    rttComp.sourceCameraUUID = 0;
                    return value::Value(std::monostate{});
                }

                auto camEntity = services::internal::fromHandle(services::EntityHandle{
                    static_cast<uint64_t>(camId)
                });
                if (!registry.valid(camEntity) ||
                    !registry.all_of<components::CameraComponent, components::TransformComponent>(camEntity))
                    return value::Value(std::monostate{});

                // Persistent: set the component fields (re-read every frame by the play-mode handler),
                // not a one-shot view/proj push like _native_rtt_setCamera.
                rttComp.sourceCamera = camEntity;
                rttComp.sourceCameraUUID = scene::uuidOf(registry, camEntity);
                rttComp.sourceCameraName = registry.all_of<components::NameComponent>(camEntity)
                    ? registry.get<components::NameComponent>(camEntity).name
                    : std::string{};

                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_setPriority",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                if (args.size() < 2) return value::Value(std::monostate{});
                const auto entity = resolveEntity(args[0]);
                if (!entity) return value::Value(std::monostate{});
                auto* rttComp =
                    scene::EntityRegistry::getRegistry().try_get<components::RenderTextureComponent>(*entity);
                if (!rttComp) return value::Value(std::monostate{});

                rttComp->priority = static_cast<uint32_t>(
                    std::clamp<int64_t>(extractInt64(args[1]), 0, std::numeric_limits<uint32_t>::max()));
                if (rttComp->textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                    return value::Value(std::monostate{});

                services::events::rendertexture::SetRenderTexturePriorityCommand cmd;
                cmd.textureId = rttComp->textureId;
                cmd.priority = rttComp->priority;
                events::EventDispatcher::instance().execute(cmd);
                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_setUpdateMode",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                if (args.size() < 2) return value::Value(std::monostate{});
                const auto entity = resolveEntity(args[0]);
                const auto mode = toUpdateMode(extractInt64(args[1]));
                if (!entity || !mode) return value::Value(std::monostate{});
                auto* rttComp =
                    scene::EntityRegistry::getRegistry().try_get<components::RenderTextureComponent>(*entity);
                if (!rttComp) return value::Value(std::monostate{});

                rttComp->updateMode = *mode;
                if (rttComp->textureId == rendertexture::INVALID_RENDER_TEXTURE_ID)
                    return value::Value(std::monostate{});

                services::events::rendertexture::SetRenderTextureUpdateModeCommand cmd;
                cmd.textureId = rttComp->textureId;
                cmd.mode = *mode;
                events::EventDispatcher::instance().execute(cmd);
                return value::Value(std::monostate{});
            }});

        interpreter->registerNativeFunction("_native_rtt_getWidth",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                if (args.empty()) return value::Value(static_cast<int64_t>(0));
                auto entityOpt = resolveEntity(args[0]);
                if (!entityOpt) return value::Value(static_cast<int64_t>(0));
                auto& registry = scene::EntityRegistry::getRegistry();
                if (!registry.all_of<components::RenderTextureComponent>(*entityOpt))
                    return value::Value(static_cast<int64_t>(0));
                const auto& rttComp = registry.get<components::RenderTextureComponent>(*entityOpt);
                return value::Value(static_cast<int64_t>(rttComp.width));
            }});

        interpreter->registerNativeFunction("_native_rtt_getHeight",
            {nullptr, [](void*, environment::NativeContext&, std::span<const value::Value> args) -> value::Value{
                if (args.empty()) return value::Value(static_cast<int64_t>(0));
                auto entityOpt = resolveEntity(args[0]);
                if (!entityOpt) return value::Value(static_cast<int64_t>(0));
                auto& registry = scene::EntityRegistry::getRegistry();
                if (!registry.all_of<components::RenderTextureComponent>(*entityOpt))
                    return value::Value(static_cast<int64_t>(0));
                const auto& rttComp = registry.get<components::RenderTextureComponent>(*entityOpt);
                return value::Value(static_cast<int64_t>(rttComp.height));
            }});
    }
}
