#include <doctest.h>

#include <render/ui/UIInstanceResolve.hpp>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1895: the UI draw list is prepared on the main thread, before RenderManager acquires the frame's swapchain image,
// but it looked the render-texture and plugin-texture slots up with the index of the PREVIOUS frame's image. The UI
// showed the previous frame's texture, and dropped an element whose old slot was still empty. The prepared list now
// keeps the texture's key, and the slot is resolved after the acquire. The resolve step is tested directly; the
// Vulkan call sites need a device, so their order is pinned as source text.

namespace
{
    namespace fs = std::filesystem;
    using render::ui::ExternalInstanceRef;
    using render::ui::UIImageInstance;

    constexpr uint32_t NO_SLOT = core::INVALID_TEXTURE_INDEX;

    UIImageInstance makeInstance(float x, uint32_t textureIndex)
    {
        UIImageInstance instance{};
        instance.posAndSize = glm::vec4(x, 20.0f, 100.0f, 50.0f);
        instance.colorTint = glm::vec4(1.0f);
        instance.textureIndex = textureIndex;
        return instance;
    }

    using SlotTable = std::map<std::string, std::vector<uint32_t>>;

    std::vector<UIImageInstance> resolve(const std::vector<UIImageInstance>& prepared,
                                         const std::vector<ExternalInstanceRef>& refs, const SlotTable& table,
                                         uint32_t imageIndex)
    {
        std::vector<UIImageInstance> resolved;
        render::ui::resolveExternalInstances(prepared, refs, imageIndex,
            [&table](const std::string& key) -> const std::vector<uint32_t>*
            {
                const auto it = table.find(key);
                return it != table.end() ? &it->second : nullptr;
            },
            resolved);
        return resolved;
    }

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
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

    // Each needle appears in `body`, in the given order.
    void checkInOrder(const std::string& body, std::initializer_list<const char*> needles)
    {
        size_t from = 0;
        for (const char* needle : needles)
        {
            CAPTURE(needle);
            const size_t at = body.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + 1;
        }
    }
}

TEST_SUITE("UIExternalImageIndex")
{
    TEST_CASE("VK-1895: an external texture is resolved to the slot of the image being rendered")
    {
        const std::vector<UIImageInstance> prepared{makeInstance(0.0f, 7), makeInstance(1.0f, 0),
                                                    makeInstance(2.0f, 0)};
        const std::vector<ExternalInstanceRef> refs{{1, "__rtt_1__"}, {2, "__plugintex_4__"}};
        const SlotTable table{{"__rtt_1__", {10, 11, 12}}, {"__plugintex_4__", {20, 21, 22}}};

        // The same prepared list for every image, in any order: nothing of one image leaks into the next.
        for (const uint32_t image : {0u, 2u, 1u, 0u})
        {
            CAPTURE(image);
            const auto resolved = resolve(prepared, refs, table, image);
            REQUIRE(resolved.size() == prepared.size());
            CHECK(resolved[0].textureIndex == 7); // a file texture has one slot for every image
            CHECK(resolved[1].textureIndex == 10 + image);
            CHECK(resolved[2].textureIndex == 20 + image);
            for (size_t i = 0; i < prepared.size(); ++i)
                CHECK(resolved[i].posAndSize == prepared[i].posAndSize);
        }
    }

    TEST_CASE("VK-1895: the UI shows the render texture of its own frame")
    {
        // Each frame a render texture's view goes into the slot of the acquired image; the slot's value here is the
        // frame that filled it. The list is prepared before the acquire and resolved after it.
        const std::vector<UIImageInstance> prepared{makeInstance(0.0f, 0)};
        const std::vector<ExternalInstanceRef> refs{{0, "__rtt_1__"}};
        SlotTable table{{"__rtt_1__", {NO_SLOT, NO_SLOT, NO_SLOT}}};

        uint32_t frame = 1;
        for (const uint32_t acquired : {0u, 1u, 2u, 0u, 2u, 1u})
        {
            CAPTURE(frame);
            table["__rtt_1__"][acquired] = frame;
            const auto resolved = resolve(prepared, refs, table, acquired);
            CHECK(resolved[0].textureIndex == frame);
            CHECK(resolved[0].posAndSize.z > 0.0f); // drawn from the first frame on
            ++frame;
        }
    }

    TEST_CASE("VK-1895: an external texture without a slot for the image draws nothing, and only until it has one")
    {
        const std::vector<UIImageInstance> prepared{makeInstance(0.0f, 3), makeInstance(1.0f, 0),
                                                    makeInstance(2.0f, 5)};
        const std::vector<ExternalInstanceRef> refs{{1, "__rtt_1__"}};

        const auto checkHidden = [&](const std::vector<UIImageInstance>& resolved)
        {
            REQUIRE(resolved.size() == 3); // the batches' instance ranges stay valid
            CHECK(resolved[1].textureIndex == 0);
            CHECK(resolved[1].posAndSize.z == 0.0f);
            CHECK(resolved[1].posAndSize.w == 0.0f);
            CHECK(resolved[0].textureIndex == 3);
            CHECK(resolved[0].posAndSize == prepared[0].posAndSize);
            CHECK(resolved[2].textureIndex == 5);
            CHECK(resolved[2].posAndSize == prepared[2].posAndSize);
        };

        SUBCASE("not registered") { checkHidden(resolve(prepared, refs, {}, 0)); }
        SUBCASE("this image's slot is still empty")
        {
            checkHidden(resolve(prepared, refs, {{"__rtt_1__", {10, NO_SLOT, 12}}}, 1));
        }
        SUBCASE("registered for fewer images")
        {
            checkHidden(resolve(prepared, refs, {{"__rtt_1__", {10, 11}}}, 2));
        }

        const auto shown = resolve(prepared, refs, {{"__rtt_1__", {10, 11, 12}}}, 2);
        CHECK(shown[1].textureIndex == 12);
        CHECK(shown[1].posAndSize == prepared[1].posAndSize);
    }

    TEST_CASE("VK-1895: the UI draw list never asks for the image index; the upload is given it")
    {
        const std::string code = compactSource("graphics/render/ui/UIRenderPipelineRecord.cpp");
        CHECK(code.find("getImageIndex(") == std::string::npos);

        const std::string prepare = bodyOf(code, "voidUIRenderPipeline::setUIImageDrawList(",
                                           "voidUIRenderPipeline::uploadInstances(uint32_timageIndex){");
        CHECK(prepare.find("bindlessIndices") == std::string::npos);
        CHECK(prepare.find("updateInstanceBuffer(") == std::string::npos);
        checkInOrder(prepare, {"externalRefs.clear();", "externalRefs.push_back("});

        const std::string upload = bodyOf(code, "voidUIRenderPipeline::uploadInstances(uint32_timageIndex){",
                                          "voidUIRenderPipeline::recordCommandBuffer(");
        checkInOrder(upload, {"bufferManager.updateInstanceBuffer(imageIndex,preparedInstances);",
                              "resolveExternalInstances(preparedInstances,externalRefs,imageIndex,",
                              "bufferManager.updateInstanceBuffer(imageIndex,resolvedInstances);"});

        // Every record path reads the buffer of its own image.
        CHECK(countOccurrences(code, "getInstanceBuffer(") == 2);
        CHECK(countOccurrences(code, "getInstanceBuffer(imageIndex)") == 2);
        const std::string manager = compactSource("graphics/render/ui/UIRenderBufferManager.cpp");
        CHECK(manager.find("instanceBuffers.upload(device,deletionQueue,imageIndex,instances);") != std::string::npos);
        const std::string buffers = compactSource("graphics/render/common/PerImageInstanceBuffers.hpp");
        CHECK(buffers.find("Slot&slot=slots[imageIndex];") != std::string::npos);
    }

    TEST_CASE("VK-1895: the slots are filled, then the instances uploaded, then the UI recorded")
    {
        const std::string draw = bodyOf(compactSource("graphics/render/RenderPassHandlerDraw.cpp"),
                                        "voidRenderPassHandler::draw(", "voidRenderPassHandler::beginPipelineWarmup(");
        checkInOrder(draw, {"registerExternalTexture(key,imageIndex,view,sampler);",
                            "uiPipeline->uploadInstances(imageIndex);", "frameGraph->execute(commandBuffer,imageIndex);"});
        CHECK(countOccurrences(draw, "uiPipeline->uploadInstances(") == 1);

        // Before that, the viewport waited for the image's previous frame and the render textures registered theirs.
        const std::string viewport = compactSource("graphics/render/OffScreenViewPort.cpp");
        checkInOrder(viewport.substr(viewport.find("OffScreenViewPort::render(constPreRenderCallback&")),
                     {"waitForFences(1,&inFlightFences[currentFrame]", "preRenderCallback();",
                      "draw(commandBuffer,imageIndex);"});

        const std::string preview = compactSource("graphics/controllers/preview/UILayerPreviewController.cpp");
        checkInOrder(preview, {"waitForFences(1,&inFlightFences[imageIndex]", "uiPipeline->setUIImageDrawList(",
                               "uiPipeline->uploadInstances(imageIndex);",
                               "uiPipeline->recordCommandBufferGraphManaged(commandBuffer,imageIndex,"});
    }

    TEST_CASE("VK-1895: an external texture entry grows with the swapchain")
    {
        const std::string body = bodyOf(compactSource("graphics/render/ui/UIRenderPipelineRecord.cpp"),
                                        "voidUIRenderPipeline::registerExternalTexture(",
                                        "voidUIRenderPipeline::unregisterExternalTexture(");
        checkInOrder(body, {"if(imageIndex>=entry.bindlessIndices.size()){",
                            "entry.bindlessIndices.resize(swapChain.getImageCount(),",
                            "entry.imageViews.resize(swapChain.getImageCount());",
                            "entry.samplers.resize(swapChain.getImageCount());", "uiBindless.registerTexture("});
    }
}
