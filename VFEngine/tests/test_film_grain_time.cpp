#include <doctest.h>

#include <render/postprocess/effects/FilmGrainEffect.hpp>

#include <chrono>

// The film grain changes with a real-time clock that may count from boot. Its milliseconds were converted to float
// BEFORE the wrap, so after days of uptime several frames in a row got the same grain.

TEST_CASE("Film grain gets a new pattern every frame, however long the computer runs")
{
    using render::postprocess::filmGrainTime;
    using std::chrono::steady_clock;
    const auto frame = std::chrono::milliseconds(2);

    for (const int days : {0, 1, 7, 60})
    {
        CAPTURE(days);
        const auto uptime = std::chrono::duration_cast<steady_clock::duration>(std::chrono::hours(24 * days)
                                                                               + std::chrono::milliseconds(1));
        for (int i = 0; i < 100; ++i)
        {
            const float now = filmGrainTime(uptime + i * frame);
            const float next = filmGrainTime(uptime + (i + 1) * frame);
            CHECK(next - now == doctest::Approx(2.0f).epsilon(0.01));
        }
    }
    CHECK(filmGrainTime(std::chrono::seconds(250)) == doctest::Approx(50000.0f)); // wrapped every 100 s
}
