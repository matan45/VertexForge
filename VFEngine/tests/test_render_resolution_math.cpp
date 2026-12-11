#include <doctest.h>
#include <render/upscaling/RenderResolutionMath.hpp>

// VK-1723: the internal render size ResolutionManager picks. At scale 1 (DLAA / Native, no dynamic
// resolution) it is exactly the display size, odd or not; below 1 it stays even and never exceeds the
// display.

using render::upscaling::computeRenderAxis;

TEST_SUITE("RenderResolutionMath")
{
    TEST_CASE("DLAA renders at exactly the display size, odd axes included")
    {
        CHECK(computeRenderAxis(1459, 1.0f, 1.0f) == 1459); // was 1460
        CHECK(computeRenderAxis(2560, 1.0f, 1.0f) == 2560);
        CHECK(computeRenderAxis(1, 1.0f, 1.0f) == 1);
        CHECK(computeRenderAxis(1081, 1.0f, 1.0f) == 1081);
    }

    TEST_CASE("upscaled sizes are unchanged: even, below the display")
    {
        CHECK(computeRenderAxis(1920, 1.0f, 1.5f) == 1280);  // Quality
        CHECK(computeRenderAxis(1080, 1.0f, 1.5f) == 720);
        CHECK(computeRenderAxis(1080, 1.0f, 1.7f) == 636);   // Balanced: 635.29 -> 635 -> 636
        CHECK(computeRenderAxis(1459, 1.0f, 1.5f) == 972);   // 972.67 -> 972, already even
        CHECK(computeRenderAxis(1080, 1.0f, 2.0f) == 540);   // Performance
        CHECK(computeRenderAxis(1080, 1.0f, 3.0f) == 360);   // Ultra Performance
    }

    TEST_CASE("dynamic resolution below the preset stays even and in range")
    {
        for (uint32_t display = 1; display <= 2161; display += 37)
        {
            for (float dyn : {0.05f, 0.5f, 0.73f, 1.0f})
            {
                for (float factor : {1.0f, 1.5f, 1.7f, 2.0f, 3.0f})
                {
                    CAPTURE(display);
                    CAPTURE(dyn);
                    CAPTURE(factor);
                    const uint32_t axis = computeRenderAxis(display, dyn, factor);
                    CHECK(axis >= 1u);
                    CHECK(axis <= display);
                    // Even, unless it is the (odd) display size itself.
                    CHECK(((axis % 2u) == 0u || axis == display));
                }
            }
        }
    }

    TEST_CASE("a degenerate display or factor does not divide by zero")
    {
        CHECK(computeRenderAxis(0, 1.0f, 1.0f) == 1);
        CHECK(computeRenderAxis(1080, 1.0f, 0.0f) == 1080);
    }
}
