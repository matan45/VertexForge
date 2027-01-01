#include "SceneSerialization.hpp"
#include "JsonConverters.hpp"
#include "../components/Components.hpp"
#include "../scene/EntityReference.hpp"
#include "../scene/EntityRegistry.hpp"

namespace {
    using json = nlohmann::json;

    void readVec4(const json& j, const std::string& key, glm::vec4& out) {
        if (j.contains(key) && j[key].is_array() && j[key].size() >= 4) {
            out = glm::vec4(j[key][0].get<float>(), j[key][1].get<float>(),
                           j[key][2].get<float>(), j[key][3].get<float>());
        }
    }

    json writeVec4(const glm::vec4& v) {
        return json::array({v.x, v.y, v.z, v.w});
    }
}

namespace serialization
{
    std::string SceneSerialization::updateModeToString(rendertexture::UpdateMode mode)
    {
        switch (mode)
        {
        case rendertexture::UpdateMode::EveryFrame: return "everyFrame";
        case rendertexture::UpdateMode::OnDemand: return "onDemand";
        case rendertexture::UpdateMode::FixedInterval: return "fixedInterval";
        default: return "everyFrame";
        }
    }

    rendertexture::UpdateMode SceneSerialization::stringToUpdateMode(const std::string& str)
    {
        if (str == "everyFrame") return rendertexture::UpdateMode::EveryFrame;
        if (str == "onDemand") return rendertexture::UpdateMode::OnDemand;
        if (str == "fixedInterval") return rendertexture::UpdateMode::FixedInterval;
        return rendertexture::UpdateMode::EveryFrame;
    }

    json SceneSerialization::serializeRenderTexture(const components::RenderTextureComponent& rtt)
    {
        json j;
        j["width"] = rtt.width;
        j["height"] = rtt.height;
        j["updateMode"] = updateModeToString(rtt.updateMode);
        j["fixedIntervalSeconds"] = rtt.fixedIntervalSeconds;
        j["clearColor"] = writeVec4(rtt.clearColor);
        j["priority"] = rtt.priority;
        j["enabled"] = rtt.enabled;
        j["renderShadows"] = rtt.renderShadows;
        j["tonemap"] = rtt.tonemap;
        // VK-1414: the runtime handle is resolved on load via resolveRenderTextureSourceNames.
        if (!rtt.sourceCameraName.empty())
            j["sourceCameraName"] = rtt.sourceCameraName;
        if (rtt.sourceCameraUUID != 0)
            j["sourceCameraUUID"] = rtt.sourceCameraUUID;
        return j;
    }

    void SceneSerialization::deserializeRenderTexture(const json& j, components::RenderTextureComponent& rtt)
    {
        rtt.width = j.value("width", 512u);
        rtt.height = j.value("height", 512u);
        rtt.updateMode = stringToUpdateMode(j.value("updateMode", "everyFrame"));
        rtt.fixedIntervalSeconds = j.value("fixedIntervalSeconds", 1.0f / 30.0f);
        readVec4(j, "clearColor", rtt.clearColor);
        rtt.priority = j.value("priority", 0u);
        rtt.enabled = j.value("enabled", true);
        rtt.renderShadows = j.value("renderShadows", false);
        // Default TRUE so legacy scenes (no key) tonemap and match the main viewport.
        rtt.tonemap = j.value("tonemap", true);
        // VK-1414: the handle is runtime-only and resolved later.
        rtt.sourceCameraName = j.value("sourceCameraName", std::string{});
        rtt.sourceCameraUUID = j.value("sourceCameraUUID", static_cast<uint64_t>(0));
        rtt.sourceCamera = entt::null;
        // textureId is runtime-only, not serialized
        rtt.textureId = rendertexture::INVALID_RENDER_TEXTURE_ID;
    }

    void SceneSerialization::resolveRenderTextureSourceNames()
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        const auto resolveIn = [&registry](const auto& referrers)
        {
            for (auto [entity, component] : referrers.each())
            {
                scene::forEachReference(component, [&registry, from = entity]<typename... Required>(
                    entt::type_list<Required...>, entt::entity& handle, uint64_t& uuid, std::string& name)
                {
                    scene::resolveReference<Required...>(registry, from, handle, uuid, name);
                });
            }
        };
        [&]<typename... Referrers>(entt::type_list<Referrers...>)
        {
            (resolveIn(registry.view<Referrers>()), ...);
        }(scene::RenderTextureReferrers{});
    }
}
