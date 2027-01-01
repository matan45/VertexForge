#include <doctest.h>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1982: the light culling kept the view of the Hi-Z image that a resize or a DLSS change had destroyed: the HiZBuffer
// object stays the same, so nothing told it. Others compared the raw view handle, which a driver may hand out again. The
// code needs a Vulkan device, so it is pinned as source text.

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

TEST_SUITE("HiZDescriptorRefresh")
{
    TEST_CASE("VK-1982: every new Hi-Z image has another generation and starts as far away")
    {
        const std::string header = compactSource("graphics/render/occlusion/HiZBuffer.hpp");
        // One counter for all objects: a HiZBuffer that replaces another must not repeat its value.
        CHECK(countOccurrences(header, "inlinestaticstd::atomic<uint32_t>lastGeneration{0};") == 1);

        const std::string code = compactSource("graphics/render/occlusion/HiZBuffer.cpp");
        CHECK(countOccurrences(code, "generation=") == 1);
        checkInOrder(bodyOf(code, "voidHiZBuffer::init(", "voidHiZBuffer::createHiZImage()"),
                     {"createHiZImage();", "generation=++lastGeneration;", "initialized=true;"});
        // The culling samples the image before the first generate() writes it.
        checkInOrder(bodyOf(code, "voidHiZBuffer::createHiZImage()", "voidHiZBuffer::createHiZSampler()"),
                     {"newLayout=vk::ImageLayout::eTransferDstOptimal;", "farPlane{std::array<float,4>{1.0f,1.0f,1.0f,1.0f}};",
                      "cmd.clearColorImage(hiZImage,vk::ImageLayout::eTransferDstOptimal,farPlane,barrier.subresourceRange);",
                      "newLayout=vk::ImageLayout::eShaderReadOnlyOptimal;", "device.submitGraphics(submitInfo);"});
    }

    TEST_CASE("VK-1982: light culling rewrites its set for a new Hi-Z image")
    {
        const std::string cull = bodyOf(compactSource("graphics/render/occlusion/LightOcclusionCulling.cpp"),
                                        "voidLightOcclusionCulling::cull(",
                                        "voidLightOcclusionCulling::copyResultsToStaging(");
        checkInOrder(cull, {"if(needsDescriptorUpdate||boundHiZGeneration!=hiZBuffer->getGeneration())",
                            "hiZInfo.imageView=hiZBuffer->getHiZImageView();", "updateDescriptorSets(writes,{});",
                            "boundHiZGeneration=hiZBuffer->getGeneration();", "cmd.bindDescriptorSets("});
    }

    TEST_CASE("VK-1982: a recreate hands every new view on at once")
    {
        const std::string recreate = bodyOf(compactSource("graphics/render/RenderPassHandler.cpp"),
                                            "voidRenderPassHandler::recreate()",
                                            "voidRenderPassHandler::cleanUpPipelines()");
        // The render textures cull before the main view of the next frame does. The mask is bound by every mesh draw.
        checkInOrder(recreate, {"cameraOcclusionManager->recreateCameraHiZ(", "updateGPUDrivenHiZ();",
                                "terrainRaycastPipeline->updateDepthImageView(",
                                "gpuDrivenRenderer->ensureSelectionMaskResources();",
                                "selectionOutlineComposite->forgetMaskInput();"});
        CHECK(compactSource("graphics/render/RenderPassHandlerDelegates.cpp").find("camera->hiZBuffer->getGeneration()")
              != std::string::npos);
    }

    TEST_CASE("VK-1982: nobody tells a new view by its handle")
    {
        const std::string cull = compactSource("graphics/render/gpudriven/scene/GPUCullLODPipeline.cpp");
        CHECK(cull.find("if(cachedHiZGeneration==generation){return;}") != std::string::npos);
        CHECK(cull.find("cachedHiZView==") == std::string::npos);

        const std::string raycast =
            bodyOf(compactSource("graphics/render/gpudriven/terrain/TerrainRaycastPipeline.cpp"),
                   "voidTerrainRaycastPipeline::updateDepthImageView(vk::ImageViewdepthImageView){", "}");
        CHECK(raycast.find("if(") == std::string::npos);
        checkInOrder(raycast, {"cachedDepthImageView=depthImageView;", "descriptorsNeedUpdate=true;"});
    }
}
