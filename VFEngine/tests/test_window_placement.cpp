#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include "../Window/window/WindowPlacement.hpp"

#include <array>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <span>
#include <string>

// VK-1819: where the editor window goes when editor_window_set resizes it. The math is pure; Window.cpp needs a real
// window, so the order of its GLFW calls is pinned as source text.

namespace
{
    namespace fs = std::filesystem;
    using namespace window::placement;

    constexpr FrameInsets frame{8, 31, 8, 8}; // left, top, right, bottom
    constexpr Rect primary{0, 0, 2560, 1400};
    constexpr Rect leftMonitor{-1920, 0, 1920, 1040};

    void checkPosition(const Rect& rect, int x, int y)
    {
        CHECK(rect.x == x);
        CHECK(rect.y == y);
    }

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
}

TEST_SUITE("WindowPlacement")
{
    TEST_CASE("the largest client area is the work area without the frame")
    {
        const SizeLimits limits = contentLimits(primary, frame);
        CHECK(limits.minWidth == 640);
        CHECK(limits.minHeight == 360);
        CHECK(limits.maxWidth == 2544);  // 2560 - 8 - 8
        CHECK(limits.maxHeight == 1361); // 1400 - 31 - 8

        const SizeLimits left = contentLimits(leftMonitor, frame);
        CHECK(left.maxWidth == 1904);
        CHECK(left.maxHeight == 1001);
    }

    TEST_CASE("both ends of the limits are allowed")
    {
        const SizeLimits limits = contentLimits(primary, frame);
        CHECK(withinLimits(640, 360, limits));
        CHECK(withinLimits(2544, 1361, limits));
        CHECK_FALSE(withinLimits(639, 360, limits));
        CHECK_FALSE(withinLimits(640, 359, limits));
        CHECK_FALSE(withinLimits(2545, 1361, limits));
        CHECK_FALSE(withinLimits(2544, 1362, limits));
    }

    TEST_CASE("a monitor smaller than the minimum lowers the minimum to its maximum")
    {
        const SizeLimits limits = contentLimits(Rect{0, 0, 600, 300}, frame);
        CHECK(limits.maxWidth == 584);  // 600 - 16
        CHECK(limits.maxHeight == 261); // 300 - 39
        CHECK(limits.minWidth == 584);
        CHECK(limits.minHeight == 261);
        CHECK(withinLimits(584, 261, limits));
        CHECK_FALSE(withinLimits(585, 261, limits));

        // No monitor at all: nothing is negative.
        const SizeLimits none = contentLimits(Rect{}, frame);
        CHECK(none.maxWidth == 0);
        CHECK(none.maxHeight == 0);
        CHECK(none.minWidth == 0);
        CHECK(none.minHeight == 0);
    }

    TEST_CASE("the window moves only as far as its frame needs, and keeps its size")
    {
        checkPosition(keepInside(Rect{100, 100, 1920, 1080}, frame, primary), 100, 100);
        // 2560 - 8 - 1920 and 1400 - 8 - 1080
        checkPosition(keepInside(Rect{1000, 500, 1920, 1080}, frame, primary), 632, 312);
        checkPosition(keepInside(Rect{-500, -20, 1920, 1080}, frame, primary), 8, 31);
        // On the monitor left of the primary one: -1920 + 1920 - 8 - 1024
        checkPosition(keepInside(Rect{-300, 100, 1024, 768}, frame, leftMonitor), -1032, 100);

        const Rect moved = keepInside(Rect{1000, 500, 1920, 1080}, frame, primary);
        CHECK(moved.width == 1920);
        CHECK(moved.height == 1080);
    }

    TEST_CASE("a window that cannot fit keeps its title bar and left edge on screen")
    {
        checkPosition(keepInside(Rect{50, 50, 3000, 2000}, frame, primary), 8, 31);
    }

    TEST_CASE("the monitor is the one that shows most of the window")
    {
        const std::array<Rect, 2> workAreas{primary, leftMonitor};
        CHECK(mostOverlapping(Rect{-1500, 50, 1024, 768}, workAreas) == 1);
        CHECK(mostOverlapping(Rect{100, 50, 1024, 768}, workAreas) == 0);
        // Across the edge: 900 columns on the primary monitor, 100 on the left one, then the other way round.
        CHECK(mostOverlapping(Rect{-100, 0, 1000, 500}, workAreas) == 0);
        CHECK(mostOverlapping(Rect{-900, 0, 1000, 500}, workAreas) == 1);
        // Windows parks a minimized window far off screen: the primary monitor.
        CHECK(mostOverlapping(Rect{-32000, -32000, 0, 0}, workAreas) == 0);
        CHECK(mostOverlapping(Rect{0, 0, 100, 100}, std::span<const Rect>{}) == 0);
    }

    TEST_CASE("Window reads its real size at the start and restores a maximized window before it resizes")
    {
        const std::string code = compactSource(fs::path("VFEngine") / "Window" / "window" / "Window.cpp");

        // The window is created maximized before the size callback exists, so getWidth/getHeight stayed 1024x768
        // until the first resize.
        const std::size_t init = code.find("voidWindow::initWindow(");
        const std::size_t callback =
            code.find("glfwSetFramebufferSizeCallback(window,framebufferResizeCallback);", init);
        const std::size_t size = code.find("glfwGetFramebufferSize(window,&width,&height);", callback);
        const std::size_t initEnd = code.find("uint32_tWindow::getRefreshRate()const", init);
        REQUIRE(init != std::string::npos);
        REQUIRE(callback != std::string::npos);
        REQUIRE(size != std::string::npos);
        REQUIRE(initEnd != std::string::npos);
        CHECK(size < initEnd);

        // GLFW keeps a window marked maximized when only its size is set.
        const std::size_t resize = code.find("boolWindow::resizeContent(intnewWidth,intnewHeight)");
        REQUIRE(resize != std::string::npos);
        const std::size_t restore = code.find("glfwRestoreWindow(window);", resize);
        const std::size_t setSize = code.find("glfwSetWindowSize(window,newWidth,newHeight);", resize);
        REQUIRE(restore != std::string::npos);
        REQUIRE(setSize != std::string::npos);
        CHECK(restore < setSize);
    }
}
