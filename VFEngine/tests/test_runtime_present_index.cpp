#include <doctest.h>

#include <core/BlitSource.hpp>
#include <impl/render/PreparedFrameGate.hpp>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1673: the Runtime rendered the scene on the main thread, before RenderManager::render acquired the swapchain
// image, so the scene went into the offscreen images of the PREVIOUS acquire's index while the present blit read the
// ones of the new index: an older frame, whose images nothing kept from being rewritten. The render now runs in
// preRenderCallback, after the acquire, as in the editor. The gate is tested directly and the index order with a small
// model; the hosts and the Vulkan code need a device and a window, so their call sites are pinned as source text.

namespace
{
    namespace fs = std::filesystem;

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

    // Which frame each offscreen image holds, and which frame every present showed.
    struct PresentModel
    {
        std::vector<int> imageHoldsFrame;
        uint32_t publishedIndex = 0;

        explicit PresentModel(size_t imageCount) : imageHoldsFrame(imageCount, -1) {}

        // Render inside preRenderCallback: acquire, publish the index, render, blit.
        int presentAfterAcquire(int frame, uint32_t acquired)
        {
            publishedIndex = acquired;
            imageHoldsFrame[publishedIndex] = frame;
            return imageHoldsFrame[acquired];
        }

        // The old order: render with the published (previous) index, then acquire and blit.
        int presentBeforeAcquire(int frame, uint32_t acquired)
        {
            imageHoldsFrame[publishedIndex] = frame;
            publishedIndex = acquired;
            return imageHoldsFrame[acquired];
        }
    };
}

TEST_SUITE("RuntimePresentIndex")
{
    TEST_CASE("VK-1673: a prepared frame is rendered once")
    {
        services::PreparedFrameGate gate;
        CHECK_FALSE(gate.consume()); // nothing prepared yet

        gate.markPrepared();
        CHECK(gate.consume());
        CHECK_FALSE(gate.consume());

        // Frames the render thread skipped collapse into the newest one.
        gate.markPrepared();
        gate.markPrepared();
        CHECK(gate.consume());
        CHECK_FALSE(gate.consume());
    }

    TEST_CASE("VK-1673: rendering after the acquire presents this frame, whatever order the images come in")
    {
        const std::vector<uint32_t> acquires{0, 1, 2, 0, 2, 1, 1, 0, 2};

        PresentModel fixed(3);
        PresentModel old(3);
        int oldMismatches = 0;
        for (size_t i = 0; i < acquires.size(); ++i)
        {
            const int frame = static_cast<int>(i);
            CAPTURE(frame);
            CHECK(fixed.presentAfterAcquire(frame, acquires[i]) == frame);
            if (old.presentBeforeAcquire(frame, acquires[i]) != frame)
                ++oldMismatches;
        }
        CHECK(oldMismatches > 0); // the model does reproduce the bug
    }

    TEST_CASE("VK-1673: an empty blit source has no image and no size")
    {
        const core::BlitSource none;
        CHECK(none.image == nullptr);
        CHECK(none.width == 0u);
        CHECK(none.height == 0u);
    }

    TEST_CASE("VK-1673: the render service prepares on the main thread and renders only a prepared frame")
    {
        const std::string code = compactSource("services/impl/render/RuntimeRenderServiceImpl.cpp");

        const std::string get = bodyOf(code, "RuntimeRenderServiceImpl::getViewportTexture()",
                                       "voidRuntimeRenderServiceImpl::prepareViewport()");
        CHECK(get == "RuntimeRenderServiceImpl::getViewportTexture(){returnlastViewportHandle;}");

        const std::string prepare = bodyOf(code, "voidRuntimeRenderServiceImpl::prepareViewport()",
                                           "voidRuntimeRenderServiceImpl::renderPreparedViewport()");
        checkInOrder(prepare, {"prepareCameras();", "prepareSceneData();", "prepareFrameUIImages();",
                               "preparedFrame.markPrepared();"});
        CHECK(prepare.find("->render(") == std::string::npos);

        const std::string render = bodyOf(code, "voidRuntimeRenderServiceImpl::renderPreparedViewport()",
                                          "voidRuntimeRenderServiceImpl::resizeViewport(");
        checkInOrder(render, {"!preparedFrame.consume()", "offScreenProvider->render(", "lastViewportHandle=handle;"});
        CHECK(countOccurrences(code, "offScreenProvider->render(") == countOccurrences(render, "offScreenProvider->render("));
    }

    TEST_CASE("VK-1673: the Runtime renders in the pre-render callback, not in PostUpdate")
    {
        const std::string handler = compactSource("runtime/handlers/RuntimeHandler.cpp");
        CHECK(handler.find("getViewportTexture") == std::string::npos);
        CHECK(countOccurrences(handler, "renderPreparedViewport()") == 1);
        CHECK(handler.find("bootstrap->setPreRenderCallback([this](){if(runtimeRenderService)"
                           "{runtimeRenderService->renderPreparedViewport();}});") != std::string::npos);

        const std::string postUpdate =
            bodyOf(handler, "addTask(\"PostUpdate\"", "addRenderHandoff(\"Render\"");
        checkInOrder(postUpdate, {"prepareCameras();", "execute(meshCameraCmd);",
                                  "runtimeRenderService->prepareViewport();"});

        // The render thread is joined before the service goes.
        const std::string cleanUp = bodyOf(handler, "voidRuntimeHandler::cleanUp()", "boolRuntimeHandler::loadProject(");
        checkInOrder(cleanUp, {"bootstrap->stopRenderThread();", "runtimeRenderService=nullptr;renderService.reset();"});
    }

    TEST_CASE("VK-1673: nothing the render thread reads is written after the render handoff")
    {
        // VK-1891: both hosts hand the debug lines over inside the "Render" task, before the render thread wakes. The
        // editor did it after the frame callback, while the render thread was already reading the same buffers.
        struct Host
        {
            const char* frameFile;
            const char* graphFile;
            const char* className;
        };
        for (const Host& host : {Host{"core/bootstrap/editor/EditorBootstrapFrame.cpp",
                                      "editor/handlers/EditorFrameTaskGraph.cpp", "EditorBootstrap"},
                                 Host{"core/bootstrap/runtime/RuntimeBootstrapFrame.cpp",
                                      "runtime/handlers/RuntimeHandler.cpp", "RuntimeBootstrap"}})
        {
            CAPTURE(host.frameFile);
            const std::string frame = compactSource(host.frameFile);
            const std::string name = host.className;

            const std::string consume = "offScreen->updateImmediateDebugDrawList(debugDrawAdapter->consumeDrawList());";
            CHECK(countOccurrences(frame, "updateImmediateDebugDrawList(") == 1);
            CHECK(countOccurrences(frame, "consumeDrawList(") == 1);
            const size_t renderFn = frame.find("std::function<void()>" + name + "::getRenderFn()const{");
            REQUIRE(renderFn != std::string::npos);
            checkInOrder(frame.substr(renderFn), {"coreInterface->getRenderFn()", "return[this,renderFn=",
                                                  consume.c_str(), "renderFn();", "};}"});

            // The host runs that function as the task that wakes the render thread, and nowhere else.
            const std::string graph = compactSource(host.graphFile);
            CHECK(countOccurrences(graph, "getRenderFn()") == 1);
            CHECK(graph.find("autorenderFn=bootstrap->getRenderFn();frameTaskGraph->addRenderHandoff(\"Render\","
                             "[renderFn](){if(renderFn)renderFn();});") != std::string::npos);

            CHECK(frame.find("coreInterface->setPreRenderCallback(std::move(callback));") != std::string::npos);
        }
    }

    TEST_CASE("VK-1891: a frame the render thread skipped does not use up a debug-line vertex slot")
    {
        const std::string code = compactSource("graphics/render/tools/ImmediateDebugRenderer.cpp");
        const std::string update = bodyOf(code, "voidImmediateDebugRenderer::updateDrawList(",
                                          "voidImmediateDebugRenderer::render(");
        checkInOrder(update, {"slotIndex=currentSlotDrawn?(currentSlot+1)%VERTEX_SLOT_COUNT:currentSlot;",
                              "currentSlot=slotIndex;", "currentSlotDrawn=false;"});
        const std::string render = code.substr(code.find("voidImmediateDebugRenderer::render("));
        checkInOrder(render, {"commandBuffer.draw(currentVertexCount,1,0,0);", "currentSlotDrawn=true;"});
    }

    TEST_CASE("VK-1673: RenderManager acquires, waits for the image, renders, then blits the image and extent it is given")
    {
        const std::string code = compactSource("graphics/core/RenderManager.cpp");

        const std::string render = bodyOf(code, "voidRenderManager::render(", "voidRenderManager::recreate(");
        checkInOrder(render, {"acquireNextImageKHR(", "imageIndex.store(acquiredImageIndex",
                              "waitForFences(1,&imagesInFlight[acquiredImageIndex]", "preRenderCallback();",
                              "imagesInFlight[acquiredImageIndex]=inFlightFences[currentFrame];",
                              "draw(commandBuffer,acquiredImageIndex);"});

        const std::string draw = bodyOf(code, "voidRenderManager::draw(", "voidRenderManager::drawPresentClear(");
        checkInOrder(draw, {"constBlitSourcesource=blitSourceProvider(imageIdx);",
                            "if(!source.image||source.width==0||source.height==0){"
                            "drawPresentClear(commandBuffer,imageIdx);return;}",
                            "constvk::Extent2Dextent{source.width,source.height};",
                            "srcBarrier.oldLayout=vk::ImageLayout::eShaderReadOnlyOptimal;", "blitImage("});
        CHECK(draw.find("getSwapchainExtent()") == std::string::npos);
    }

    TEST_CASE("VK-1673: a resize gives every swapchain image its own sync objects")
    {
        const std::string code = compactSource("graphics/core/RenderManager.cpp");
        const std::string recreate =
            bodyOf(code, "voidRenderManager::recreate(", "voidRenderManager::resizeImageSyncObjects()");
        checkInOrder(recreate, {"waitIdle();", "resizeImageSyncObjects();", "onResizeCallback();"});

        const std::string resize =
            bodyOf(code, "voidRenderManager::resizeImageSyncObjects()", "voidRenderManager::cleanUp()const");
        checkInOrder(resize, {"imagesInFlight.assign(imageCount,vk::Fence{});",
                              "if(renderFinishedSemaphores.size()==imageCount)return;", "destroySemaphore(semaphore);",
                              "renderFinishedSemaphores.assign(imageCount,vk::Semaphore{});", "createSemaphore("});
    }

    TEST_CASE("VK-1673: the viewport leaves the image it presents in eShaderReadOnlyOptimal")
    {
        const std::string code = compactSource("graphics/render/OffScreenViewPort.cpp");
        const std::string render = bodyOf(code, "OffScreenViewPort::render(", "voidOffScreenViewPort::setAsyncComputeManager(");
        checkInOrder(render, {"draw(commandBuffer,imageIndex);", "constboolpresentDisplayImage=presentsDisplayImage();",
                              "offscreenResources.colorImages[imageIndex].colorImage,vk::ImageLayout::eColorAttachmentOptimal,",
                              "toPresented.oldLayout=vk::ImageLayout::eColorAttachmentOptimal;",
                              "toPresented.newLayout=vk::ImageLayout::eShaderReadOnlyOptimal;",
                              "commandBuffer.pipelineBarrier2KHR(dependency);", "commandBuffer.end();"});

        // The blit takes the same image, with the extent that belongs to it.
        const std::string present = bodyOf(code, "OffScreenViewPort::getPresentImage(",
                                           "boolOffScreenViewPort::presentsDisplayImage()const");
        checkInOrder(present, {"constbooldisplay=presentsDisplayImage();",
                               "display?offscreenResources.displayColorImages:offscreenResources.colorImages;",
                               "display?swapChain.getDisplayExtent():swapChain.getSwapchainExtent();"});

        const std::string init = compactSource("core/bootstrap/runtime/RuntimeBootstrapInit.cpp");
        CHECK(init.find("returnoffScreen->getPresentImage(imageIndex);") != std::string::npos);
    }

    TEST_CASE("VK-1673: per-frame plugin queues do not grow while no frame is rendered")
    {
        // Both hosts drop unrendered custom draws before the frame's tasks queue new ones.
        for (const char* file : {"core/bootstrap/editor/EditorBootstrapFrame.cpp",
                                 "core/bootstrap/runtime/RuntimeBootstrapFrame.cpp"})
        {
            CAPTURE(file);
            const std::string frame = compactSource(file);
            checkInOrder(frame, {"offScreen->dropUnrenderedCustomDraws();", "cb();"});
        }
        CHECK(compactSource("graphics/render/RenderPassHandler.cpp")
                  .find("voidRenderPassHandler::dropUnrenderedCustomDraws(){if(customPipelineManager)"
                        "customPipelineManager->endFrame();}") != std::string::npos);

        // Post-process parameters sent every frame replace the ones still waiting.
        const std::string postProcess = compactSource("graphics/render/postprocess/PostProcessPipeline.cpp");
        const std::string setParams = bodyOf(postProcess, "voidPostProcessPipeline::setPluginEffectParams(",
                                             "voidPostProcessPipeline::drainPendingOps()");
        checkInOrder(setParams, {"std::find_if(pendingOps.begin(),pendingOps.end()",
                                 "waiting->params=std::move(params);return;", "pendingOps.push_back("});
    }
}
