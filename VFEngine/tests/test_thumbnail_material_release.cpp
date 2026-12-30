#include <doctest.h>

#include "../core/adapters/render/ThumbnailMaterialRelease.hpp"
#include "../graphics/render/material/MaterialSetPool.hpp"

#include <cctype>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1936: the thumbnail renderer kept the textures, pipelines and descriptor sets of every material it had ever drawn,
// and the pool held 256 sets. It now gives them back when no material has waited for a moment, and after 128 of them.

namespace
{
    // The body of a member function, without comments and without any whitespace.
    std::string bodyOf(const char* relative, const std::string& signature, const std::string& next)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        std::string code = repo_scan::stripComments(repo_scan::readFile(*root / "VFEngine" / relative));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }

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

TEST_SUITE("ThumbnailMaterialRelease")
{
    TEST_CASE("materials are given back when the queue stays empty, or when many were drawn")
    {
        using core::MAX_THUMBNAIL_MATERIALS;
        using core::releasesThumbnailMaterials;
        using core::THUMBNAIL_IDLE_FRAMES;

        CHECK_FALSE(releasesThumbnailMaterials(0, 0));
        CHECK_FALSE(releasesThumbnailMaterials(0, THUMBNAIL_IDLE_FRAMES * 100)); // nothing to give back
        CHECK_FALSE(releasesThumbnailMaterials(1, 0));
        CHECK_FALSE(releasesThumbnailMaterials(1, THUMBNAIL_IDLE_FRAMES - 1));
        CHECK(releasesThumbnailMaterials(1, THUMBNAIL_IDLE_FRAMES));
        CHECK_FALSE(releasesThumbnailMaterials(MAX_THUMBNAIL_MATERIALS - 1, 0));
        CHECK(releasesThumbnailMaterials(MAX_THUMBNAIL_MATERIALS, 0)); // a queue that never ends
        CHECK(MAX_THUMBNAIL_MATERIALS < render::mesh::MaterialSetPool::CAPACITY); // one pool is enough
    }

    TEST_CASE("nothing is freed while a thumbnail is being drawn or the GPU still reads it")
    {
        checkInOrder(bodyOf("core/adapters/render/ThumbnailRenderAdapter.cpp",
                            "voidThumbnailRenderAdapter::releaseMaterialsWhenIdle(){", "voidThumbnailRenderAdapter::"),
                     {"if(activeMaterial){idleMaterialFrames=0;return;}",
                      "if(!releasesThumbnailMaterials(drawnMaterials,idleMaterialFrames))return;",
                      "materialController->releaseMaterials();", "drawnMaterials=0;"});
        checkInOrder(bodyOf("core/adapters/render/ThumbnailRenderAdapter.cpp",
                            "voidThumbnailRenderAdapter::process(){", "voidThumbnailRenderAdapter::"),
                     {"processMaterialSlot();", "releaseMaterialsWhenIdle();"});
        checkInOrder(bodyOf("core/adapters/render/ThumbnailRenderAdapter.cpp",
                            "voidThumbnailRenderAdapter::processMaterialSlot(){", "voidThumbnailRenderAdapter::"),
                     {"materialController->setMaterialParams(", "++drawnMaterials;"});

        // The sets of all images still name the freed views, so each is written again before it is used.
        checkInOrder(bodyOf("graphics/controllers/preview/MaterialPreviewController.cpp",
                            "voidMaterialPreviewController::releaseMaterials(){", "voidMaterialPreviewController::"),
                     {"waitIdle();", "meshPipeline->releaseMaterials();", "destroyTextureImpl(device,texture);",
                      "textureManager->textureCache.clear();", "slot.clear();", "requestDescriptorUpdate();"});
        checkInOrder(bodyOf("graphics/render/mesh/StaticMeshPipeline.cpp", "voidStaticMeshPipeline::releaseMaterials(){",
                            "voidStaticMeshPipeline::"),
                     {"materialCacheManager->clear();", "materialShaderCache->invalidateAll();",
                      "parameterBufferCache->invalidateAll();", "textureCache->releaseMaterials();"});
    }
}
