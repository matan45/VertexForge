#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <core/SwapchainRecreatePolicy.hpp>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>

// VK-1812: the render thread answered an out-of-date acquire, and an out-of-date or suboptimal present, with
// RenderManager::recreate(height, width): the arguments swapped, the swapchain itself never recreated (so every
// later acquire failed again), the offscreen targets rebuilt at the old size every frame, and no ImGui skip after
// their textures were freed. Now the render thread only reports the status, and the main thread recreates at the top
// of the next frame through the regular resize path (RenderController::reSize). The policy is pure and pinned here;
// RenderManager, RenderController and MainLoop need Vulkan and a window, so their call sites are pinned as source
// text.

using core::SwapchainStatus;
using core::shouldRecreateSwapchain;
using core::worse;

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

    fs::path graphicsDir()
    {
        return fs::path("VFEngine") / "graphics";
    }
}

TEST_SUITE("SwapchainRecreatePolicy")
{
    TEST_CASE("worse keeps the more severe status")
    {
        static_assert(worse(SwapchainStatus::Ok, SwapchainStatus::Ok) == SwapchainStatus::Ok);
        static_assert(worse(SwapchainStatus::Ok, SwapchainStatus::Suboptimal) == SwapchainStatus::Suboptimal);
        static_assert(worse(SwapchainStatus::Suboptimal, SwapchainStatus::Ok) == SwapchainStatus::Suboptimal);
        static_assert(worse(SwapchainStatus::Suboptimal, SwapchainStatus::OutOfDate) == SwapchainStatus::OutOfDate);
        static_assert(worse(SwapchainStatus::OutOfDate, SwapchainStatus::Suboptimal) == SwapchainStatus::OutOfDate);
        static_assert(worse(SwapchainStatus::OutOfDate, SwapchainStatus::Ok) == SwapchainStatus::OutOfDate);
        CHECK(worse(SwapchainStatus::Suboptimal, SwapchainStatus::OutOfDate) == SwapchainStatus::OutOfDate);
    }

    TEST_CASE("only a stale swapchain on a surface with a size is recreated")
    {
        constexpr uint32_t undefined = 0xFFFFFFFFu; // the surface lets the swapchain decide its size

        // Nothing reported.
        CHECK_FALSE(shouldRecreateSwapchain(SwapchainStatus::Ok, 2560, 1440, 1920, 1080));

        // A minimised window: nothing can be created; the next acquire reports the status again.
        CHECK_FALSE(shouldRecreateSwapchain(SwapchainStatus::OutOfDate, 0, 0, 1920, 1080));
        CHECK_FALSE(shouldRecreateSwapchain(SwapchainStatus::OutOfDate, 1920, 0, 1920, 1080));
        CHECK_FALSE(shouldRecreateSwapchain(SwapchainStatus::Suboptimal, 0, 1080, 1280, 720));

        // Out of date: the swapchain can no longer present, whatever the sizes say.
        CHECK(shouldRecreateSwapchain(SwapchainStatus::OutOfDate, 1920, 1080, 1920, 1080));
        CHECK(shouldRecreateSwapchain(SwapchainStatus::OutOfDate, 2560, 1440, 1920, 1080));
        CHECK(shouldRecreateSwapchain(SwapchainStatus::OutOfDate, undefined, undefined, 1920, 1080));

        // Suboptimal: only when the surface moved away from the swapchain's size. At the same size it would be
        // recreated every frame (the old code rebuilt the offscreen targets on every suboptimal present).
        CHECK_FALSE(shouldRecreateSwapchain(SwapchainStatus::Suboptimal, 1920, 1080, 1920, 1080));
        CHECK(shouldRecreateSwapchain(SwapchainStatus::Suboptimal, 2560, 1440, 1920, 1080));
        CHECK(shouldRecreateSwapchain(SwapchainStatus::Suboptimal, 1921, 1080, 1920, 1080));
        CHECK(shouldRecreateSwapchain(SwapchainStatus::Suboptimal, 1920, 1081, 1920, 1080));
        CHECK_FALSE(shouldRecreateSwapchain(SwapchainStatus::Suboptimal, undefined, undefined, 1920, 1080));
    }

    TEST_CASE("the render thread only reports a stale swapchain, it never recreates anything")
    {
        const std::string code = compactSource(graphicsDir() / "core" / "RenderManager.cpp");
        CHECK(code.find("recreate(window->getHeight(),window->getWidth())") == std::string::npos);

        const std::string render = bodyOf(code, "voidRenderManager::render(", "voidRenderManager::recreate(");
        const std::string present = bodyOf(code, "voidRenderManager::present(", "voidRenderManager::raiseSwapchainStatus(");
        CHECK(render.find("recreate(") == std::string::npos);
        CHECK(present.find("recreate(") == std::string::npos);

        // Acquire: out of date skips the frame; suboptimal still renders and presents the acquired image; any other
        // failure skips the frame too. All of it before the fence is reset, so the next wait does not block forever.
        const size_t outOfDate =
            render.find("if(result==vk::Result::eErrorOutOfDateKHR){raiseSwapchainStatus(SwapchainStatus::OutOfDate);return;}");
        const size_t suboptimal = render.find("if(result==vk::Result::eSuboptimalKHR){raiseSwapchainStatus(SwapchainStatus::Suboptimal);}");
        const size_t otherFailure = render.find("elseif(result!=vk::Result::eSuccess){");
        const size_t fenceReset = render.find("resetFences(");
        REQUIRE(outOfDate != std::string::npos);
        REQUIRE(suboptimal != std::string::npos);
        REQUIRE(otherFailure != std::string::npos);
        REQUIRE(fenceReset != std::string::npos);
        CHECK(outOfDate < suboptimal);
        CHECK(suboptimal < otherFailure);
        CHECK(otherFailure < fenceReset);
        CHECK(render.substr(otherFailure, fenceReset - otherFailure).find("return;") != std::string::npos);

        // Present: reported, nothing else.
        CHECK(present.find("if(result==vk::Result::eErrorOutOfDateKHR){raiseSwapchainStatus(SwapchainStatus::OutOfDate);}"
                           "elseif(result==vk::Result::eSuboptimalKHR){raiseSwapchainStatus(SwapchainStatus::Suboptimal);}")
              != std::string::npos);
    }

    TEST_CASE("the main thread recreates through the regular resize path at the top of the frame")
    {
        const std::string controller = compactSource(graphicsDir() / "controllers" / "RenderController.cpp");

        // The regular resize path is unchanged: the render thread, then the device, then the swapchain before
        // everything sized from it, then the ImGui skip.
        const std::string reSize =
            bodyOf(controller, "voidRenderController::reSize()", "voidRenderController::recreateSwapchainIfStale(");
        checkInOrder(reSize, {"renderThread->getSynchronizer().waitUntilIdle();",
                              "device.getLogicalDevice().waitIdle();",
                              "swapChain.recreate(window->getWidth(),window->getHeight());",
                              "renderManager->recreate(window->getWidth(),window->getHeight());",
                              "renderManager->skipImguiNextFrame();"});
        CHECK(countOccurrences(controller, "renderManager->recreate(") == 1);

        const std::string stale = bodyOf(controller, "voidRenderController::recreateSwapchainIfStale(boolresizeEventPending)",
                                         "RenderController::~RenderController()");
        checkInOrder(stale, {"constcore::SwapchainStatusstatus=renderManager->takeSwapchainStatus();",
                             "if(status==core::SwapchainStatus::Ok||resizeEventPending)return;",
                             "getSurfaceCapabilitiesKHR(device.getSurface()).currentExtent",
                             "catch(constvk::SystemError&e)",
                             "constvk::Extent2DswapchainExtent=swapChain.getDisplayExtent();",
                             "if(!core::shouldRecreateSwapchain(status,surfaceExtent.width,surfaceExtent.height,"
                             "swapchainExtent.width,swapchainExtent.height))",
                             "reSize();"});

        // Main thread, after beginFrame() (the render thread is idle) and the event poll, before any frame task.
        const std::string loop = compactSource(fs::path("VFEngine") / "core" / "core" / "MainLoop.cpp");
        const std::string run = bodyOf(loop, "voidMainLoop::run()", "voidMainLoop::triggerResize()");
        checkInOrder(run, {"renderController->beginFrame();",
                           "mainWindow->pollEvents();",
                           "renderController->recreateSwapchainIfStale(mainWindow->isWindowResized());",
                           "frameCallback();"});
    }
}
