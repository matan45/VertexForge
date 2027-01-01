#include <doctest.h>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <vector>

#include "../graphics/render/shadow/ListedPages.hpp"
#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1981: a shadow page lost its dirty flag when it was put on the render list, not when it was drawn. When the pass was
// then skipped (the last mesh was deleted), the page counted as cached and kept the old depth: the shadow of a mesh that is
// gone stayed. ListedPages is pure; the callers need a Vulkan device, so they are pinned as source text.

namespace
{
    namespace fs = std::filesystem;
    using render::shadow::ListedPages;

    // Stands in for LightShadowData.
    struct Light
    {
        std::vector<bool> vsmPageDirty;
    };
    using Lights = std::unordered_map<std::uint32_t, Light>;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const std::string& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / "graphics" / "render" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    std::size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        std::size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }

    // The text from `signature` to the next `next`; both must exist.
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const std::size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const std::size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }

    // Each needle appears in `body`, in the given order.
    void checkInOrder(const std::string& body, std::initializer_list<const char*> needles)
    {
        std::size_t from = 0;
        for (const char* needle : needles)
        {
            CAPTURE(needle);
            const std::size_t at = body.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + 1;
        }
    }
}

TEST_SUITE("ShadowListedPages")
{
    TEST_CASE("VK-1981: a listed page stays dirty until the pass was recorded")
    {
        Lights lights{{7u, Light{{true, true, true, true}}}};
        ListedPages listed;
        listed.add(7u, 0u);
        listed.add(7u, 2u);
        CHECK(lights.at(7u).vsmPageDirty == std::vector<bool>{true, true, true, true});

        // The pass was skipped, and the next frame builds its lists again.
        listed.clear();
        listed.markDrawn(lights);
        CHECK(lights.at(7u).vsmPageDirty == std::vector<bool>{true, true, true, true});

        listed.add(7u, 0u);
        listed.add(7u, 2u);
        listed.markDrawn(lights);
        CHECK(lights.at(7u).vsmPageDirty == std::vector<bool>{false, true, false, true});

        // Drawn once is drawn: a page that gets dirty afterwards keeps its flag.
        lights.at(7u).vsmPageDirty[0] = true;
        listed.markDrawn(lights);
        CHECK(lights.at(7u).vsmPageDirty == std::vector<bool>{true, true, false, true});
    }

    TEST_CASE("VK-1981: a light that is gone or has fewer pages by now is skipped")
    {
        Lights lights{{1u, Light{{true, true}}}, {2u, Light{{true}}}};
        ListedPages listed;
        listed.add(1u, 1u);
        listed.add(2u, 0u);
        listed.add(2u, 5u);
        listed.add(3u, 0u);
        lights.erase(1u);

        listed.markDrawn(lights);
        CHECK(lights.size() == 1);
        CHECK(lights.at(2u).vsmPageDirty == std::vector<bool>{false});
    }

    TEST_CASE("VK-1981: only the recorded pass takes the dirty flag from a page")
    {
        const std::string code = compactSource("shadow/ShadowSystemFeedback.cpp");
        CHECK(code.find("vsmPageDirty[pageIdx]=false") == std::string::npos);
        CHECK(countOccurrences(code, "listedPages.add(data.lightEntityId,pageIdx);") == 3);
        CHECK(countOccurrences(code, "listedPages.markDrawn(") == 1);
        checkInOrder(bodyOf(code, "voidShadowSystem::buildPageRenderList()", "voidShadowSystem::addStaticLightPage("),
                     {"listedPages.clear();", "for(auto&[entityId,data]:lightShadowData)"});
        checkInOrder(code, {"voidShadowSystem::recordShadowPass(", "if(!recorded)return;",
                            "listedPages.markDrawn(lightShadowData);", "poolFirstUse=false;"});

        // Clearing the whole pool instead would drop the depth of the cached pages, which are not drawn again.
        const std::string settings =
            bodyOf(code, "voidShadowSystem::applyRenderSettings(", "voidShadowSystem::notifySceneChanged()");
        CHECK(settings.find("notifySceneChanged();") != std::string::npos);
        CHECK(settings.find("poolFirstUse") == std::string::npos);
    }

    TEST_CASE("VK-1981: the pass is recorded also when nothing casts a shadow any more")
    {
        const std::string can = bodyOf(compactSource("shadow/ShadowPassRecorder.cpp"),
                                       "boolShadowPassRecorder::canRecord(constShadowPassContext&ctx){",
                                       "voidShadowPassRecorder::");
        CHECK(can.find("return!ctx.pageRenderList.empty()||!ctx.staticPageRenderList.empty()||"
                       "!ctx.dynamicPageRenderList.empty();") != std::string::npos);
        CHECK(can.find("ctx.params") == std::string::npos); // neither the mesh batches
        CHECK(can.find("terrain") == std::string::npos);    // nor the terrain decide
    }

    TEST_CASE("VK-1981: no worker writes into memory that another one writes, so no recorded pages get lost")
    {
        // The flags of a std::vector<bool> share a word: two workers that finish together lose one of them.
        for (const char* file : {"shadow/ShadowPassRecorder.hpp", "shadow/ShadowPassRecorderParallel.cpp"})
        {
            CAPTURE(file);
            CHECK(compactSource(file).find("vector<bool>") == std::string::npos);
        }
        checkInOrder(compactSource("shadow/ShadowPassRecorderParallel.cpp"),
                     {"secondaryBuffers[c]=secondary;", "secondaryBuffers(threadCount,nullptr);",
                      "if(secondaryBuffers[t])validSecondaries.push_back(secondaryBuffers[t]);"});
    }

    TEST_CASE("VK-1981: the shadow map belongs to the main view, and bins are drawn only when they were filled")
    {
        const std::string code = compactSource("gpudriven/GPUDrivenRendererCompute.cpp");
        const std::string record = bodyOf(code, "voidGPUDrivenRenderer::recordShadowPasses(",
                                          "voidGPUDrivenRenderer::updateLightCullingState(");
        checkInOrder(record, {"{if(GPUDrivenRenderer::isThreadLocalRTTContext())return;",
                              "if(hasMeshObjects&&", "if(shadowBinCullReady()){shadowParams.shadowCullEnabled=true;",
                              "shadowSystem->recordShadowPass("});
        CHECK(record.find("isShadowBinActive") == std::string::npos);

        // The render textures come first in the frame and would take a light's movement.
        const std::string lights = bodyOf(code, "voidGPUDrivenRenderer::updateLightCullingState(",
                                          "voidGPUDrivenRenderer::gatherDynamicShadowCasterBounds(");
        checkInOrder(lights, {"if(!GPUDrivenRenderer::isThreadLocalRTTContext()&&shadowSystem&&",
                              "shadowSystem->beginFrame(", "if(lightBufferManager)"});

        CHECK(bodyOf(code, "boolGPUDrivenRenderer::shadowBinCullReady()", "voidGPUDrivenRenderer::")
                  .find("if(shadowSystem->getActiveShadowViewCount()==0)returnfalse;") != std::string::npos);
    }
}
