#include <doctest.h>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1895: the UI text, the world text and the billboards wrote their instances into ONE mapped buffer while the
// main thread prepared the frame, although the frames in flight still read it: the GPU could draw half-written or
// newer glyphs with an older frame's batches. The list is now prepared on the CPU and copied into the acquired
// image's own buffer. The pipelines need a Vulkan device, so the call sites are pinned as source text.

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const std::string& relative)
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

    struct Overlay
    {
        const char* source;
        const char* className;
        const char* prepare; // the function the main thread calls
    };

    constexpr Overlay OVERLAYS[] = {
        {"graphics/render/billboard/BillboardPipeline.cpp", "BillboardPipeline", "setBillboardList("},
        {"graphics/render/text/TextPipeline.cpp", "TextPipeline", "setTextDrawList("},
        {"graphics/render/ui/UITextPipeline.cpp", "UITextPipeline", "setUITextDrawList("},
    };
}

TEST_SUITE("OverlayInstanceBuffers")
{
    TEST_CASE("VK-1895: preparing a text or billboard list writes no GPU buffer")
    {
        for (const Overlay& overlay : OVERLAYS)
        {
            CAPTURE(overlay.className);
            const std::string code = compactSource(overlay.source);
            const std::string method = "void" + std::string(overlay.className) + "::";

            const std::string prepare = bodyOf(code, method + overlay.prepare, method + "uploadInstances(");
            CHECK(prepare.find("updateInstanceBuffer(") == std::string::npos);
            CHECK(prepare.find("bufferManager.") == std::string::npos);
            // Emptied before the early return for an empty list, or the last list would be uploaded again.
            checkInOrder(prepare, {"preparedInstances.clear();", ".empty()){return;}"});

            const std::string upload = bodyOf(code, method + "uploadInstances(uint32_timageIndex){",
                                              method + "recordCommandBuffer(");
            CHECK(countOccurrences(upload, "bufferManager.updateInstanceBuffer(imageIndex,preparedInstances);") == 1);
            CHECK(countOccurrences(code, "updateInstanceBuffer(") == 1);

            // Both record functions bind the buffer of the image they record for.
            CHECK(countOccurrences(code, "getInstanceBuffer(") == 2);
            CHECK(countOccurrences(code, "getInstanceBuffer(imageIndex)") == 2);
        }
    }

    TEST_CASE("VK-1895: every image has its own instance buffer")
    {
        const std::string quads = compactSource("graphics/render/common/QuadBufferManager.hpp");
        CHECK(quads.find("vk::BufferinstanceBuffer;") == std::string::npos);
        CHECK(quads.find("PerImageInstanceBuffers<InstanceT>instanceBuffers;") != std::string::npos);
        CHECK(quads.find("instanceBuffers.upload(device,deletionQueue,imageIndex,instances);") != std::string::npos);
        CHECK(quads.find("instanceBuffers.cleanUp(device);") != std::string::npos);
    }

    TEST_CASE("VK-1895: the lists are uploaded once per rendered frame, before the frame graph records them")
    {
        const std::string draw = bodyOf(compactSource("graphics/render/RenderPassHandlerDraw.cpp"),
                                        "voidRenderPassHandler::draw(", "voidRenderPassHandler::beginPipelineWarmup(");
        const size_t execute = draw.find("frameGraph->execute(commandBuffer,imageIndex);");
        REQUIRE(execute != std::string::npos);
        for (const char* upload : {"if(billboardPipelineInitialized)billboardPipeline->uploadInstances(imageIndex);",
                                   "if(textPipelineInitialized)textPipeline->uploadInstances(imageIndex);",
                                   "if(uiTextPipelineInitialized)uiTextPipeline->uploadInstances(imageIndex);"})
        {
            CAPTURE(upload);
            CHECK(countOccurrences(draw, upload) == 1);
            CHECK(draw.find(upload) < execute);
        }

        const std::string preview = compactSource("graphics/controllers/preview/UILayerPreviewController.cpp");
        checkInOrder(preview, {"waitForFences(1,&inFlightFences[imageIndex]", "textPipeline->setUITextDrawList(",
                               "textPipeline->uploadInstances(imageIndex);",
                               "textPipeline->recordCommandBufferGraphManaged(commandBuffer,imageIndex,"});
    }

    TEST_CASE("VK-1895: a billboard's external texture entry grows with the swapchain")
    {
        const std::string code = compactSource("graphics/render/billboard/BillboardPipeline.cpp");
        const std::string body = bodyOf(code, "voidBillboardPipeline::registerExternalTexture(",
                                        "voidBillboardPipeline::unregisterExternalTexture(");
        checkInOrder(body, {"imageIndex>=poolImageCount", "if(imageIndex>=entry.descriptorSets.size()){",
                            "entry.descriptorSets.resize(swapChain.getImageCount());",
                            "entry.imageViews.resize(swapChain.getImageCount());",
                            "entry.samplers.resize(swapChain.getImageCount());", "allocateDescriptorSets(allocInfo)"});

        // The pool is created once, so its size cannot follow the swapchain of that moment only.
        const std::string pool = bodyOf(code, "voidBillboardPipeline::createDescriptorPool(){",
                                        "voidBillboardPipeline::createDescriptorSet(){");
        checkInOrder(pool, {"poolImageCount=std::max(MIN_POOL_IMAGES,swapChain.getImageCount());",
                            "MAX_EXTERNAL_TEXTURES*poolImageCount"});
    }
}
