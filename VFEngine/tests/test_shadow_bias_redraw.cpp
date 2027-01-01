#include <doctest.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "../graphics/render/shadow/ShadowTypes.hpp"
#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1965: the depth bias and the slope bias are part of the depth in the cached shadow pages. A light's own bias
// (ShadowOverrideComponent) reached the settings, but no page was drawn again, so the shadow stayed as it was until the light
// moved. LightShadowData is plain data; ShadowSystem needs a Vulkan device, so its call is pinned as source text.

namespace
{
    namespace fs = std::filesystem;
    using render::shadow::LightShadowData;
    using render::shadow::ShadowSettings;

    struct Override
    {
        float depthBias = -1.0f; // below 0: the global value counts
        float slopeBias = -1.0f;
        float normalBias = -1.0f;
    };

    LightShadowData lightWithPages()
    {
        LightShadowData light;
        light.views.resize(1);
        light.vsmPageDirty.assign(4, true);
        return light;
    }

    // One frame: registerLight stores the global settings, the override comes on top, then the compare, then the pages are
    // drawn. True when every page was drawn again, false when none was.
    bool redrawnInFrame(LightShadowData& light, const ShadowSettings& global, const std::optional<Override>& own)
    {
        light.settings = global;
        if (own)
        {
            if (own->depthBias >= 0.0f) light.settings.depthBias = own->depthBias;
            if (own->slopeBias >= 0.0f) light.settings.slopeBias = own->slopeBias;
            if (own->normalBias >= 0.0f) light.settings.normalBias = own->normalBias;
        }
        light.redrawWhenBiasChanged();

        const auto dirty = std::count(light.vsmPageDirty.begin(), light.vsmPageDirty.end(), true);
        REQUIRE((dirty == 0 || dirty == static_cast<std::ptrdiff_t>(light.vsmPageDirty.size())));
        light.vsmPageDirty.assign(light.vsmPageDirty.size(), false);
        return dirty != 0;
    }

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const std::string& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / "graphics" / "render" / "shadow" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }
}

TEST_SUITE("ShadowBiasRedraw")
{
    TEST_CASE("VK-1965: a changed bias of one light draws its pages again, once")
    {
        LightShadowData light = lightWithPages();
        const ShadowSettings global;
        Override own;
        CHECK(redrawnInFrame(light, global, own)); // new
        CHECK_FALSE(redrawnInFrame(light, global, own));

        own.slopeBias = global.slopeBias + 1.0f;
        CHECK(redrawnInFrame(light, global, own));
        // registerLight puts the global value back in every frame: that alone is no change.
        for (int frame = 0; frame < 3; ++frame)
            CHECK_FALSE(redrawnInFrame(light, global, own));

        own.depthBias = global.depthBias + 1.0f;
        CHECK(redrawnInFrame(light, global, own));
        CHECK_FALSE(redrawnInFrame(light, global, own));
    }

    TEST_CASE("VK-1965: adding and removing the override draws the pages again")
    {
        LightShadowData light = lightWithPages();
        const ShadowSettings global;
        Override own;
        own.depthBias = global.depthBias + 0.5f;

        CHECK(redrawnInFrame(light, global, std::nullopt));
        CHECK(redrawnInFrame(light, global, own));
        CHECK_FALSE(redrawnInFrame(light, global, own));
        CHECK(redrawnInFrame(light, global, std::nullopt));
        CHECK_FALSE(redrawnInFrame(light, global, std::nullopt));
    }

    TEST_CASE("VK-1965: a value that does not reach the depth draws nothing again")
    {
        LightShadowData light = lightWithPages();
        ShadowSettings global;
        Override own;
        own.slopeBias = global.slopeBias + 1.0f;
        CHECK(redrawnInFrame(light, global, own));

        own.normalBias = global.normalBias + 1.0f;
        CHECK_FALSE(redrawnInFrame(light, global, own));
        global.slopeBias += 2.0f; // hidden by the override
        CHECK_FALSE(redrawnInFrame(light, global, own));
        global.depthBias += 2.0f; // not hidden
        CHECK(redrawnInFrame(light, global, own));
    }

    TEST_CASE("VK-1965: the light is drawn whole, so its first frames are forced again")
    {
        LightShadowData light = lightWithPages();
        Override own;
        redrawnInFrame(light, {}, own);
        light.renderedFrameCount = 10;
        light.shadowCached = true;
        light.views[0].cached = true;

        redrawnInFrame(light, {}, own);
        CHECK(light.renderedFrameCount == 10);
        CHECK(light.shadowCached);

        own.slopeBias = 7.0f;
        redrawnInFrame(light, {}, own);
        CHECK(light.renderedFrameCount == 0);
        CHECK_FALSE(light.shadowCached);
        CHECK_FALSE(light.views[0].cached);
    }

    TEST_CASE("VK-1965: ShadowSystem compares after the overrides and before it lists the pages")
    {
        const std::string code = compactSource("ShadowSystemFrame.cpp");
        const auto after = [&code](const std::string& needle, std::size_t from)
        {
            CAPTURE(needle);
            const std::size_t at = code.find(needle, from);
            REQUIRE(at != std::string::npos);
            return at;
        };

        // The compare ends the lambda, outside of its if: a light whose override was removed must be compared too.
        const std::size_t classify = after("voidShadowSystem::classifyLightsForUpdate(", 0);
        const std::size_t lambda = after("autoapplyOverrides=[&](){if(registry.all_of<components::ShadowOverrideComponent>"
                                         "(entity)){", classify);
        const std::size_t compare = after("data.settings.normalBias=ovr.normalBias;}data.redrawWhenBiasChanged();};", lambda);
        const std::size_t directional = after("applyOverrides();directionalLights.push_back(", compare);
        const std::size_t local = after("applyOverrides();if(data.type==ShadowMapType::PointCube)", directional);

        const std::size_t begin = after("voidShadowSystem::beginFrame(", local);
        after("buildPageRenderList();", after("classifyLightsForUpdate(ptLights,spLights,dirLights);", begin));
    }
}
