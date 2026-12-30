#include <doctest.h>

#include "test_repo_scan_helpers.hpp"

#include <cstddef>
#include <string>

// VK-1943: the frame preparation used to overwrite the billboard switch in every frame, so the service could not turn
// the world markers off. The switch and "are there markers" are two questions now. The renderer needs Vulkan, so this
// reads the source.
namespace
{
    std::string graphicsCode(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        const std::string code =
            repo_scan::stripComments(repo_scan::readFile(*root / "VFEngine" / "graphics" / relative));
        REQUIRE_FALSE(code.empty());
        return code;
    }

    int count(const std::string& code, const std::string& text)
    {
        int found = 0;
        for (std::size_t at = code.find(text); at != std::string::npos; at = code.find(text, at + text.size()))
        {
            ++found;
        }
        return found;
    }
}

TEST_SUITE("BillboardSwitch")
{
    TEST_CASE("only the service sets the billboard switch")
    {
        const std::string preparation = graphicsCode("controllers/offscreen/FramePreparationSystemData.cpp");
        CHECK(count(preparation, "setBillboardRenderingEnabled(") == 0);
        // A frame that gathers no markers tells the renderer so: without a pipeline, in both ways to prepare a frame.
        CHECK(count(preparation, "updateBillboards({}, {})") == 2);
    }

    TEST_CASE("every billboard draw asks for the switch and the markers")
    {
        const std::string draw = graphicsCode("render/RenderPassHandlerDraw.cpp");
        CHECK(count(draw, "hasBillboardsToDraw()") == 3);
        CHECK(count(draw, "hasBillboards()") == 0);

        const std::string delegates = graphicsCode("render/RenderPassHandlerDelegates.cpp");
        const std::size_t begin = delegates.find("bool RenderPassHandler::hasBillboardsToDraw() const");
        REQUIRE(begin != std::string::npos);
        const std::string body = delegates.substr(begin, delegates.find(';', begin) - begin);
        CHECK(count(body, "billboardRenderingEnabled") == 1);
        CHECK(count(body, "gpuDrivenRenderer->hasBillboards()") == 1);
    }

    TEST_CASE("an empty billboard list records no transfer")
    {
        // The draw is recorded inside a render pass, where vkCmdFillBuffer is not allowed.
        CHECK(count(graphicsCode("render/gpudriven/GPUDrivenRendererBillboard.cpp"), "fillBuffer") == 0);
        CHECK(count(graphicsCode("render/gpudriven/billboard/BillboardBufferManager.cpp"), "fillBuffer") == 0);
    }
}
