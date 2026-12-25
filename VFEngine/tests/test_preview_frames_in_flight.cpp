#include <doctest.h>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "render/preview/PreviewFrameSlot.hpp"
#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1906: the editor previews (material, mesh, animated mesh, prefab rig, VFX) wrote their camera, bones and
// particles into ONE mapped buffer, while a preview waits only for the frame that used the same swapchain image:
// the previous preview frame could still read it. The pipelines now remember the data on the CPU and copy it into
// the recorded image's own buffer. They need a Vulkan device, so the call sites are pinned as source text.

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

    bool contains(const std::string& haystack, const std::string& needle)
    {
        return haystack.find(needle) != std::string::npos;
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

    // One function that runs on every camera or animation update, with no wait for the GPU before it.
    struct Update
    {
        const char* source;
        const char* signature;
        const char* next;
    };

    constexpr Update UPDATES[] = {
        {"graphics/render/mesh/StaticMeshPipeline.cpp", "voidStaticMeshPipeline::updateCameraUBO(",
         "voidStaticMeshPipeline::cleanUpForReinit("},
        {"graphics/render/mesh/SkinnedMeshPipelineRender.cpp", "voidSkinnedMeshPipeline::updateCameraUBO(",
         "voidSkinnedMeshPipeline::updateBoneMatrices("},
        {"graphics/render/mesh/SkinnedMeshPipelineRender.cpp", "voidSkinnedMeshPipeline::updateBoneMatrices(",
         "voidSkinnedMeshPipeline::recordCommandBuffer("},
        {"graphics/render/vfx/billboard/VFXBillboardPipelineRender.cpp", "voidVFXBillboardPipeline::updateCameraUBO(",
         "voidVFXBillboardPipeline::setParticleInstances("},
        {"graphics/render/vfx/mesh/VFXMeshPreviewPipelineRender.cpp", "voidVFXMeshPreviewPipeline::updateCameraUBO(",
         "voidVFXMeshPreviewPipeline::setParticleInstances("},
        {"graphics/render/vfx/ribbon/VFXRibbonPreviewPipelineRender.cpp",
         "voidVFXRibbonPreviewPipeline::updateCameraUBO(", "voidVFXRibbonPreviewPipeline::setRibbonSegments("},
    };

    constexpr const char* PIPELINE_HEADERS[] = {
        "graphics/render/mesh/StaticMeshPipeline.hpp",
        "graphics/render/mesh/SkinnedMeshPipeline.hpp",
        "graphics/render/vfx/billboard/VFXBillboardPipeline.hpp",
        "graphics/render/vfx/mesh/VFXMeshPreviewPipeline.hpp",
        "graphics/render/vfx/ribbon/VFXRibbonPreviewPipeline.hpp",
    };

    // Every preview that submits its own command buffer.
    constexpr const char* PREVIEW_SUBMITTERS[] = {
        "graphics/render/preview/PreviewViewPort.cpp",
        "graphics/controllers/preview/AnimatedMeshPreviewController.cpp",
        "graphics/controllers/preview/PrefabRigPreviewController.cpp",
        "graphics/controllers/preview/VFXPreviewController.cpp",
        "graphics/controllers/preview/UILayerPreviewController.cpp",
    };

    constexpr const char* ORDER_DEPTH = "orderDepthStencilPasses(commandBuffer);";
}

TEST_SUITE("PreviewFramesInFlight")
{
    TEST_CASE("VK-1906: a camera or bone update writes no GPU buffer")
    {
        for (const Update& update : UPDATES)
        {
            CAPTURE(update.signature);
            const std::string body = bodyOf(compactSource(update.source), update.signature, update.next);
            for (const char* write : {"memcpy(", "mappedPtr", ".write(", ".upload("})
            {
                CAPTURE(write);
                CHECK_FALSE(contains(body, write));
            }
        }
        for (const char* header : PIPELINE_HEADERS)
        {
            CAPTURE(header);
            const std::string code = compactSource(header);
            CHECK(contains(code, "common::PerImageBuffercameraBuffers;"));
            for (const char* shared : {"vk::BuffercameraUBO;", "vk::BufferinstanceBuffer;", "vk::BufferboneSSBO;",
                                       "vk::DescriptorSetdescriptorSet;"})
            {
                CAPTURE(shared);
                CHECK_FALSE(contains(code, shared));
            }
        }
    }

    TEST_CASE("VK-1906: each record function fills the recorded image's buffers and binds its set")
    {
        const std::string mesh = compactSource("graphics/render/mesh/StaticMeshPipelineRender.cpp");
        checkInOrder(bodyOf(mesh, "voidStaticMeshPipeline::bindCameraSet(", "voidStaticMeshPipeline::recordCommandBuffer("),
                     {"if(!externalCameraBuffer)", "cameraBuffers.write(imageIndex,&camera,sizeof(camera));",
                      "bindDescriptorSets(", "getIBLDescriptorSet(imageIndex)"});
        CHECK(countOccurrences(mesh, "bindCameraSet(commandBuffer,imageIndex);") == 3);
        CHECK(countOccurrences(mesh, "getIBLDescriptorSet(") == 1);

        const std::string skinned = compactSource("graphics/render/mesh/SkinnedMeshPipelineRender.cpp");
        checkInOrder(skinned.substr(skinned.find("voidSkinnedMeshPipeline::recordCommandBuffer(")),
                     {"cameraBuffers.write(imageIndex,&camera,sizeof(camera));",
                      "boneBuffers.write(imageIndex,&bones,sizeof(bones));",
                      "cameraIBLDescriptorSets[imageIndex%cameraIBLDescriptorSets.size()]",
                      "boneDescriptorSets[imageIndex%boneDescriptorSets.size()]"});

        for (const char* source : {"graphics/render/vfx/billboard/VFXBillboardPipelineRender.cpp",
                                   "graphics/render/vfx/mesh/VFXMeshPreviewPipelineRender.cpp",
                                   "graphics/render/vfx/ribbon/VFXRibbonPreviewPipelineRender.cpp"})
        {
            CAPTURE(source);
            const std::string code = compactSource(source);
            CHECK(countOccurrences(code, "instanceBuffers.upload(device,core::RenderManager::getGlobalDeletionQueue(),imageIndex,") == 1);
            checkInOrder(code.substr(code.find("::recordDraws(")),
                         {"instanceBuffers.get(imageIndex)", "cameraBuffers.write(imageIndex,&camera,sizeof(camera));",
                          "descriptorSets[imageIndex%descriptorSets.size()]", "drawIndexed("});
        }

        const std::string controller = compactSource("graphics/controllers/preview/VFXPreviewController.cpp");
        CHECK(countOccurrences(controller, "setParticleInstances(imageIndex,") == 4);
        CHECK(countOccurrences(controller, "setParticleInstances(") == 4);
        CHECK(countOccurrences(controller, "setRibbonSegments(imageIndex,") == 2);
        CHECK(countOccurrences(controller, "setRibbonSegments(") == 2);
    }

    TEST_CASE("VK-1906: the scene keeps one camera set and its own camera buffer")
    {
        const std::string setup = compactSource("graphics/render/mesh/StaticMeshPipelineSetup.cpp");
        CHECK(contains(setup, "returnexternalCameraBuffer?1u:swapChain.getImageCount();"));
        CHECK(contains(setup, "layouts(cameraSetCount(),descriptorSetLayout);"));
        CHECK(contains(setup, "externalCameraBuffer?externalCameraUBO:cameraBuffers.get(i)"));
        CHECK_FALSE(contains(setup, "eUniformBufferDynamic"));
        checkInOrder(bodyOf(setup, "voidStaticMeshPipeline::setReflectionProbeResources(",
                            "voidStaticMeshPipeline::createCameraUBO("),
                     {":descriptorSets)", "writeProbeBindings("});
    }

    TEST_CASE("VK-1906: the per-image buffer never leaves its slots")
    {
        const std::string code = compactSource("graphics/render/common/PerImageBuffer.hpp");
        CHECK(countOccurrences(code, "slots[imageIndex%slots.size()]") == 2);
        CHECK(countOccurrences(code, "slots[") == 2);
    }

    TEST_CASE("VK-1906: a preview's frame slot fits what the preview owns")
    {
        using render::preview::frameSlot;
        CHECK(frameSlot(0, 3, 3) == 0);
        CHECK(frameSlot(2, 3, 3) == 2);
        CHECK(frameSlot(3, 3, 3) == 0); // the recreated swapchain has more images
        CHECK(frameSlot(3, 4, 3) == 0); // only the images were recreated
        CHECK(frameSlot(3, 3, 4) == 0);
        CHECK(frameSlot(5, 0, 0) == 0);
    }

    TEST_CASE("VK-1906: every preview waits for its slot, records, and resets the fence right before the submit")
    {
        for (const char* source : PREVIEW_SUBMITTERS)
        {
            CAPTURE(source);
            const std::string code = compactSource(source);
            checkInOrder(code, {"frameSlot(core::RenderManager::getImageIndex(),inFlightFences.size(),",
                                "waitForFences(1,&inFlightFences[imageIndex],", "commandBuffer.begin(",
                                "commandBuffer.end();", "resetFences(1,&inFlightFences[imageIndex]);(void)result;"
                                "device.submitGraphics(submitInfo,inFlightFences[imageIndex]);"});
            CHECK(countOccurrences(code, "resetFences(") == 1);
            CHECK(countOccurrences(code, "getImageIndex()") ==
                  countOccurrences(code, "frameSlot(core::RenderManager::getImageIndex(),"));
        }
    }

    TEST_CASE("VK-1906: the passes that share a preview's one depth-stencil image are ordered")
    {
        const std::string clear = compactSource("graphics/render/ClearColor.cpp");
        checkInOrder(bodyOf(clear, "voidClearColor::recordCommandBuffer(",
                            "voidClearColor::recordCommandBufferGraphManaged("),
                     {ORDER_DEPTH, "core::beginDynamicRendering(", "core::endDynamicRendering(", ORDER_DEPTH});

        for (const char* source : {"graphics/render/preview/PreviewGridRenderer.cpp",
                                   "graphics/render/preview/PreviewSkeletonOverlayRenderer.cpp",
                                   "graphics/controllers/preview/VFXPreviewController.cpp"})
        {
            CAPTURE(source);
            checkInOrder(compactSource(source), {ORDER_DEPTH, "core::beginDynamicRendering("});
        }

        const std::string ui = compactSource("graphics/controllers/preview/UILayerPreviewController.cpp");
        CHECK(countOccurrences(ui, "orderPasses();uiPipeline->recordCommandBufferGraphManaged(") == 2);
        CHECK(countOccurrences(ui, "orderPasses();textPipeline->recordCommandBufferGraphManaged(") == 2);
    }

    TEST_CASE("VK-1906: the skybox has one camera per swapchain image")
    {
        const std::string header = compactSource("graphics/render/ibl/SkyboxRenderer.hpp");
        CHECK(contains(header, "common::PerImageBufferuniformBuffers;"));
        CHECK_FALSE(contains(header, "vk::BufferuniformBuffer;"));

        const std::string code = compactSource("graphics/render/ibl/SkyboxRenderer.cpp");
        checkInOrder(bodyOf(code, "voidSkyboxRenderer::renderSkyGraphManaged(", "voidSkyboxRenderer::renderToTarget("),
                     {"updateUniformBuffer(imageIndex,viewMatrix,projectionMatrix);",
                      "descriptorSets[imageIndex%descriptorSets.size()]", "commandBuffer.draw("});
        CHECK(contains(code, "uniformBuffers.write(imageIndex,&ubo,sizeof(ubo));"));
    }

    TEST_CASE("VK-1906: a skybox that was never initialized is not drawn, and every removal hides it")
    {
        // Without its descriptor sets the draw would index them modulo zero.
        const std::string skybox = compactSource("graphics/render/ibl/SkyboxRenderer.cpp");
        CHECK(contains(bodyOf(skybox, "voidSkyboxRenderer::renderSkyGraphManaged(",
                              "voidSkyboxRenderer::renderToTarget("),
                       "{if(isDisplay&&initialized){updateUniformBuffer("));

        const std::string ibl = compactSource("graphics/render/IBL.cpp");
        CHECK(contains(bodyOf(ibl, "voidIBL::remove()", "voidIBL::cleanUp()"),
                       "voidIBL::remove(){skyboxRenderer->disable();if(iblInitialized)"));
    }

    TEST_CASE("VK-1906: the skybox's buffers and sets follow the swapchain's image count")
    {
        const std::string skybox = compactSource("graphics/render/ibl/SkyboxRenderer.cpp");
        checkInOrder(bodyOf(skybox, "voidSkyboxRenderer::recreate()", "voidSkyboxRenderer::renderSkyGraphManaged("),
                     {"if(!initialized||uniformBuffers.count()==swapChain.getImageCount())return;",
                      "destroyFrameResources();", "createFrameResources();"});
        checkInOrder(bodyOf(skybox, "voidSkyboxRenderer::createFrameResources()",
                            "voidSkyboxRenderer::destroyFrameResources()"),
                     {"imageCount=swapChain.getImageCount();", "poolInfo.maxSets=imageCount;",
                      "uniformBuffers.create(device,imageCount,", "allocInfo.descriptorSetCount=imageCount;"});
        CHECK(contains(compactSource("graphics/render/IBL.cpp"),
                       "voidIBL::recreate(){skyboxRenderer->recreate();}"));

        // It destroys buffers and sets the frames in flight use, so only behind the viewport's wait for the GPU.
        CHECK(contains(bodyOf(compactSource("graphics/render/RenderPassHandler.cpp"),
                              "voidRenderPassHandler::recreate()", "voidRenderPassHandler::cleanUpPipelines()"),
                       "iblRenderer->recreate();"));
        checkInOrder(bodyOf(compactSource("graphics/render/OffScreenViewPort.cpp"),
                            "voidOffScreenViewPort::recreate()", "OffScreenViewPort::getPresentImage("),
                     {"device.getLogicalDevice().waitIdle();", "renderPassHandler->recreate();"});
    }

    TEST_CASE("VK-1906: a preview viewport's command buffers are counted when it is initialized")
    {
        // The thumbnail renderer constructs its material viewport with the first mesh job and initializes it later.
        const std::string code = compactSource("graphics/render/preview/PreviewViewPort.cpp");
        checkInOrder(bodyOf(code, "voidPreviewViewPort::init()", "PreviewViewPort::render("),
                     {"commandPool->recreate();", "createOffscreenResources();",
                      "inFlightFences.resize(swapChain.getImageCount());"});
    }

    TEST_CASE("VK-1906: the material preview draws no grid")
    {
        const std::string code = compactSource("graphics/controllers/preview/MaterialPreviewController.cpp");
        checkInOrder(bodyOf(code, "voidMaterialPreviewController::init()", "intMaterialPreviewController::getTextureSlot("),
                     {"environment.showGrid=false;", "setEnvironmentParams(environment);"});
    }
}
