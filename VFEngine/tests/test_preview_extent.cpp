#include <doctest.h>

#include "../graphics/render/preview/PreviewExtent.hpp"

#include <cctype>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1936: an editor preview drew into its images with the window's current size, but they had the size the window had
// when the panel opened. A larger window or another DLSS mode then drew outside the images. The size now lies beside the
// images, in OffscreenResources::extent, and previews have a fixed one.

namespace
{
    // An engine source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const std::string& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const auto path = *root / "VFEngine" / relative;
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    size_t count(const std::string& code, const std::string& needle)
    {
        size_t found = 0;
        for (size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + needle.size())) ++found;
        return found;
    }

    // Every needle, each after the one before.
    void checkInOrder(const std::string& code, const std::vector<std::string>& needles)
    {
        size_t from = 0;
        for (const std::string& needle : needles)
        {
            CAPTURE(needle);
            const size_t at = code.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + needle.size();
        }
    }
}

TEST_SUITE("PreviewExtent")
{
    TEST_CASE("nothing that draws into an editor preview asks the swapchain for the size")
    {
        for (const char* file : {
                 "graphics/render/ClearColor.cpp",
                 "graphics/render/tools/GridRenderer.cpp",
                 "graphics/render/preview/PreviewViewPort.cpp",
                 "graphics/render/preview/PreviewRenderHandler.cpp",
                 "graphics/render/preview/PreviewGridRenderer.cpp",
                 "graphics/render/preview/PreviewBackgroundRenderer.cpp",
                 "graphics/render/preview/PreviewSkeletonOverlayRenderer.cpp",
                 "graphics/render/mesh/StaticMeshPipeline.cpp",
                 "graphics/render/mesh/StaticMeshPipelineSetup.cpp",
                 "graphics/render/mesh/StaticMeshPipelineRender.cpp",
                 "graphics/render/mesh/SkinnedMeshPipeline.cpp",
                 "graphics/render/mesh/SkinnedMeshPipelineSetup.cpp",
                 "graphics/render/mesh/SkinnedMeshPipelineRender.cpp",
                 "graphics/render/vfx/billboard/VFXBillboardPipeline.cpp",
                 "graphics/render/vfx/billboard/VFXBillboardPipelineSetup.cpp",
                 "graphics/render/vfx/billboard/VFXBillboardPipelineRender.cpp",
                 "graphics/render/vfx/mesh/VFXMeshPreviewPipeline.cpp",
                 "graphics/render/vfx/mesh/VFXMeshPreviewPipelineRender.cpp",
                 "graphics/render/vfx/ribbon/VFXRibbonPreviewPipeline.cpp",
                 "graphics/render/vfx/ribbon/VFXRibbonPreviewPipelineRender.cpp",
                 "graphics/controllers/preview/AnimatedMeshPreviewController.cpp",
                 "graphics/controllers/preview/MaterialPreviewController.cpp",
                 "graphics/controllers/preview/MeshPreviewController.cpp",
                 "graphics/controllers/preview/PrefabRigPreviewController.cpp",
                 "graphics/controllers/preview/UILayerPreviewController.cpp",
                 "graphics/controllers/preview/VFXPreviewController.cpp",
             })
        {
            CAPTURE(file);
            const std::string code = compactSource(file);
            CHECK(code.find("getSwapchainExtent(") == std::string::npos);
            CHECK(code.find("getDisplayExtent(") == std::string::npos);
        }
    }

    TEST_CASE("whoever creates the images states their size first")
    {
        struct Owner
        {
            const char* file;
            const char* type;
            const char* extent;
        };
        const std::string preview = "extent=vk::Extent2D{render::preview::PREVIEW_WIDTH,render::preview::PREVIEW_HEIGHT};";
        for (const Owner& owner : {
                 Owner{"graphics/render/OffScreenViewPort.cpp", "OffScreenViewPort",
                       "offscreenResources.extent=swapChain.getSwapchainExtent();"},
                 Owner{"graphics/render/RenderTextureViewPort.cpp", "RenderTextureViewPort",
                       "offscreenResources.extent=vk::Extent2D{width,height};"},
                 Owner{"graphics/render/preview/PreviewViewPort.cpp", "PreviewViewPort",
                       "offscreenResources.extent=vk::Extent2D{PREVIEW_WIDTH,PREVIEW_HEIGHT};"},
                 Owner{"graphics/controllers/preview/AnimatedMeshPreviewController.cpp", "AnimatedMeshPreviewController",
                       preview.c_str()},
                 Owner{"graphics/controllers/preview/PrefabRigPreviewController.cpp", "PrefabRigPreviewController",
                       preview.c_str()},
                 Owner{"graphics/controllers/preview/VFXPreviewController.cpp", "VFXPreviewController", preview.c_str()},
                 Owner{"graphics/controllers/preview/UILayerPreviewController.cpp", "UILayerPreviewController",
                       "offscreenResources->extent=refExtent;"},
             })
        {
            CAPTURE(owner.file);
            const std::string code = compactSource(owner.file);
            const size_t create = code.find("void" + std::string(owner.type) + "::createOffscreenResources(){");
            REQUIRE(create != std::string::npos);
            checkInOrder(code.substr(create), {owner.extent, "createImage("});
            // Before what bakes the size into its pipelines.
            CHECK(code.find(owner.extent) == code.rfind(owner.extent));
        }

        static_assert(render::preview::PREVIEW_WIDTH > 0 && render::preview::PREVIEW_HEIGHT > 0);
    }

    TEST_CASE("a new size of the scene keeps the compiled materials")
    {
        // Every step of the dynamic resolution is one, and a material takes a hitch to compile.
        const std::string cache = compactSource("graphics/render/material/MaterialShaderCache.cpp");
        CHECK(cache.find("xtent") == std::string::npos);
        CHECK(cache.find(".dynamicStates={vk::DynamicState::eViewport,vk::DynamicState::eScissor},") != std::string::npos);
        const std::string setup = compactSource("graphics/render/mesh/StaticMeshPipelineSetup.cpp");
        CHECK(setup.find("pViewports") == std::string::npos);
        checkInOrder(setup, {"meshDynStates[]={vk::DynamicState::eRasterizationSamplesEXT,vk::DynamicState::eViewport,"
                             "vk::DynamicState::eScissor};",
                             "meshDynamicState.dynamicStateCount=3;"});
        const std::string pipeline = compactSource("graphics/render/mesh/StaticMeshPipeline.cpp");
        const std::string invalidate = "materialShaderCache->invalidateAll();";
        const size_t release = pipeline.find("voidStaticMeshPipeline::releaseMaterials(){");
        REQUIRE(release != std::string::npos);
        CHECK(pipeline.find(invalidate) > release);
        CHECK(pipeline.find(invalidate) == pipeline.rfind(invalidate));

        // Whoever binds these pipelines sets the viewport first. Only renderSubmesh binds a material's.
        const std::string render = compactSource("graphics/render/mesh/StaticMeshPipelineRender.cpp");
        size_t draws = 0;
        for (const std::string function : {"recordCommandBuffer(", "renderMeshList(", "recordCommandBufferGraphManaged("})
        {
            CAPTURE(function);
            const size_t start = render.find("voidStaticMeshPipeline::" + function);
            REQUIRE(start != std::string::npos);
            const std::string body = render.substr(start, render.find("voidStaticMeshPipeline::", start + 1) - start);
            checkInOrder(body, {"setViewportToImages(commandBuffer);",
                                "bindPipeline(vk::PipelineBindPoint::eGraphics,graphicsPipeline);", "renderSubmesh("});
            draws += count(body, "renderSubmesh(");
        }
        CHECK(count(render, "StaticMeshPipeline::renderSubmesh(") == 1);
        CHECK(count(render, "renderSubmesh(") == draws + 1);
        CHECK(count(render, "bindSubmeshPipeline(") == 2); // its definition and the call in renderSubmesh
    }
}
