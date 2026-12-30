#include <doctest.h>

#include <core/FrameSynchronizer.hpp>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1839: RuntimeHandler::cleanUp ran right after MainLoop::run returned, while the render thread could still be
// drawing the frame the last frame callback's Render handoff kicked. It unloaded plugins, published Play->Edit and
// destroyed services first, and the render thread was only stopped inside bootstrap->cleanUp(), after
// RuntimeBootstrap::cleanUp had already cleaned the offscreen chain. The editor stops it first
// (EditorHandler::cleanUp); the Runtime now does the same through RuntimeBootstrap::stopRenderThread, the twin of
// EditorBootstrap's. The hosts need Vulkan and a window, so the order is pinned as source text. FrameSynchronizer is
// header-only: the handoff that makes the stop safe is checked on this thread alone (no render thread is started, and
// every wait below finds its condition already true, so none blocks).

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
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

    // The text from `signature` to the next `next` (or to the end of the file).
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        return code.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }

    // Each needle appears in `body`, in the given order.
    void checkInOrder(const std::string& body, std::initializer_list<const char*> needles)
    {
        size_t previous = 0;
        bool first = true;
        for (const char* needle : needles)
        {
            CAPTURE(needle);
            const size_t at = body.find(needle);
            REQUIRE(at != std::string::npos);
            if (!first)
                CHECK(previous < at);
            previous = at;
            first = false;
        }
    }
}

TEST_SUITE("RuntimeShutdownOrder")
{
    TEST_CASE("VK-1839: RuntimeBootstrap::stopRenderThread is the twin of EditorBootstrap::stopRenderThread")
    {
        const std::string header = compactSource("VFEngine/core/bootstrap/runtime/RuntimeBootstrap.hpp");
        CHECK(countOccurrences(header, "voidstopRenderThread();") == 1);

        const std::string runtime = compactSource("VFEngine/core/bootstrap/runtime/RuntimeBootstrap.cpp");
        CHECK(countOccurrences(runtime, "voidRuntimeBootstrap::stopRenderThread(){"
                                        "if(coreInterface){coreInterface->stopRenderThread();}}") == 1);

        const std::string editor = compactSource("VFEngine/core/bootstrap/editor/EditorBootstrapFrame.cpp");
        CHECK(countOccurrences(editor, "voidEditorBootstrap::stopRenderThread(){"
                                       "if(coreInterface){coreInterface->stopRenderThread();}}") == 1);
    }

    TEST_CASE("VK-1839: RuntimeHandler::cleanUp stops the render thread first, before it tears anything down")
    {
        const std::string code = compactSource("VFEngine/runtime/handlers/RuntimeHandler.cpp");
        const std::string signature = "voidRuntimeHandler::cleanUp(){";
        const std::string stop = "bootstrap->stopRenderThread();";
        REQUIRE(code.find("boolRuntimeHandler::loadProject(", code.find(signature)) != std::string::npos);
        const std::string body = bodyOf(code, signature, "boolRuntimeHandler::loadProject(");

        CHECK(countOccurrences(code, stop) == 1);
        // The first statement of the body.
        CHECK(body.substr(signature.size()).starts_with(stop));

        checkInOrder(body, {"bootstrap->stopRenderThread();",
                            "frameTaskGraph->unregisterEventHandlers();",
                            "pluginManager.reset();",
                            "cleanupEventSubscriptions();",
                            "destructionService.reset();",
                            "notification.currentMode=services::EditorMode::Edit;",
                            "bootstrap->cleanUp();"});
    }

    TEST_CASE("VK-1839: the editor already stopped the render thread first (after the MCP shutdown)")
    {
        const std::string code = compactSource("VFEngine/editor/handlers/EditorHandler.cpp");
        const std::string body = bodyOf(code, "voidEditorHandler::cleanUp(){", "EditorHandler::loadProject(");

        checkInOrder(body, {"mcpHost->shutdown();",
                            "bootstrap->stopRenderThread();",
                            "frameTaskGraph.reset();",
                            "pluginManager.reset();",
                            "bootstrap->cleanUp();"});
    }

    TEST_CASE("VK-1817: the editor stops the load scheduler before Import stops the JobSystem")
    {
        const std::string code = compactSource("VFEngine/editor/handlers/EditorHandler.cpp");
        const std::string body = bodyOf(code, "voidEditorHandler::cleanUp(){", "EditorHandler::loadProject(");

        // The other way round, JobSystem::shutdown() waits until the whole load queue has run.
        checkInOrder(body, {"windows::ImportJobRunner::instance().shutdown();",
                            "resource::ResourceLoadScheduler::instance().shutdown();",
                            "controllers::Import::shutdown();"});
    }

    TEST_CASE("VK-1854: without a render thread, render, beginFrame and reSize do nothing")
    {
        // The hosts' resize and display-settings subscriptions outlive stopRenderThread().
        const std::string controller = compactSource("VFEngine/graphics/controllers/RenderController.cpp");
        CHECK(countOccurrences(controller, "voidRenderController::render(){if(!renderThread)return;"
                                           "renderThread->getSynchronizer().endFrame();}") == 1);
        CHECK(countOccurrences(controller, "voidRenderController::beginFrame(){if(!renderThread)return;"
                                           "renderThread->getSynchronizer().beginFrame();}") == 1);
        CHECK(countOccurrences(controller, "voidRenderController::reSize(){if(!renderThread)return;"
                                           "renderThread->getSynchronizer().waitUntilIdle();") == 1);
        CHECK(countOccurrences(controller, "getSynchronizer()") == 3); // a new use needs its own check
    }

    TEST_CASE("VK-1839: the stop inside bootstrap->cleanUp() finds no render thread, so stopping first is safe")
    {
        // RenderController::cleanUp (reached through CoreInterface and MainLoop) stops the thread again: the first
        // stop reset it, so the second only waits for the GPU.
        const std::string controller = compactSource("VFEngine/graphics/controllers/RenderController.cpp");
        CHECK(countOccurrences(controller,
                  "voidRenderController::stopRenderThread(){if(renderThread){renderThread->stop();"
                  "renderThread.reset();}device.getLogicalDevice().waitIdle();}") == 1);
        CHECK(countOccurrences(controller, "voidRenderController::cleanUp(){stopRenderThread();") == 1);

        // RenderThread::stop returns at once when the thread is not running; otherwise it requests the stop and joins.
        const std::string thread = compactSource("VFEngine/graphics/core/RenderThread.cpp");
        CHECK(countOccurrences(thread,
                  "voidRenderThread::stop(){if(!running)return;synchronizer.requestStop();"
                  "if(thread.joinable()){thread.join();}") == 1);
        // The render loop leaves on the 0 FrameSynchronizer::waitForFrame returns once a stop was requested.
        CHECK(countOccurrences(thread,
                  "uint64_tframe=synchronizer.waitForFrame();if(frame==0&&synchronizer.isStopRequested())break;") == 1);
    }

    TEST_CASE("VK-1839: a stop drops a frame kicked but not yet started, and the main thread's waits then return")
    {
        core::FrameSynchronizer sync;
        CHECK(sync.getFrameNumber() == 0u);
        CHECK_FALSE(sync.isStopRequested());

        // A regular frame: kicked, taken by the render thread, finished.
        sync.beginFrame(); // nothing in progress: returns at once
        sync.endFrame();
        CHECK(sync.getFrameNumber() == 1u);
        CHECK(sync.waitForFrame() == 1u);
        sync.frameComplete();

        // The last frame callback kicks one more, and the stop comes before the render thread takes it.
        sync.beginFrame();
        sync.endFrame();
        CHECK(sync.getFrameNumber() == 2u);
        sync.requestStop();
        CHECK(sync.isStopRequested());
        CHECK(sync.waitForFrame() == 0u); // dropped: the render loop leaves
        CHECK(sync.waitForFrame() == 0u);

        // That frame stays marked in progress, yet neither main-thread wait blocks once a stop was requested.
        sync.beginFrame();
        sync.waitUntilIdle();
    }

    TEST_CASE("VK-1839: a frame in flight when the stop comes finishes, then the render loop's next wait ends it")
    {
        core::FrameSynchronizer sync;
        sync.endFrame();
        CHECK(sync.waitForFrame() == 1u); // the render thread took the frame
        sync.requestStop();
        sync.frameComplete();             // and finishes it
        CHECK(sync.waitForFrame() == 0u); // then leaves its loop

        sync.beginFrame();
        sync.waitUntilIdle();
    }
}
