#include <doctest.h>
#include "providers/render/DebugDrawBudget.hpp"

#include <cstddef>
#include <limits>

// ============================================================
// VK-1806: services::DebugDrawBudget - the immediate debug-draw budget that core::DebugDrawAdapter enforces.
// Core is not linked into Tests, so the rules live in this header-only tracker: a primitive is drawn or
// dropped WHOLE, and an overflow warns once per episode (until a frame drops nothing), not once per frame.
// ============================================================

namespace
{
    using Budget = services::DebugDrawBudget;
    using Admission = services::DebugDrawBudget::Admission;

    constexpr std::size_t kLine = Budget::kVerticesPerLine;
    constexpr std::size_t kBox = Budget::kVerticesPerBox;
    constexpr std::size_t kSphere = Budget::kVerticesPerSphere;
    constexpr std::size_t kMax = Budget::kMaxLineVertices;

    // Whole spheres one frame holds: 682, which leaves 128 vertices that no sphere fits into.
    constexpr std::size_t kSpheresPerFrame = kMax / kSphere;

    // The adapter's side of the contract: one draw list, every primitive admitted once and then appended
    // whole, endFrame() when the list is consumed.
    struct DrawListModel
    {
        Budget budget;
        std::size_t used = 0; // vertices in this frame's list
        int drops = 0;        // since the model was made
        int warnings = 0;     // since the model was made

        bool draw(std::size_t primitiveVertices)
        {
            const Admission admission = budget.admit(used, primitiveVertices);
            if (admission == Admission::Draw)
            {
                used += primitiveVertices;
                return true;
            }

            ++drops;
            if (admission == Admission::DropAndWarn)
                ++warnings;
            return false;
        }

        // Returns how many of the `count` primitives were drawn.
        std::size_t drawMany(std::size_t count, std::size_t primitiveVertices)
        {
            std::size_t drawn = 0;
            for (std::size_t i = 0; i < count; ++i)
            {
                if (draw(primitiveVertices))
                    ++drawn;
            }
            return drawn;
        }

        void endFrame()
        {
            budget.endFrame();
            used = 0;
        }
    };

    // The tracker is usable in constant expressions: the episode rule, checked by the compiler.
    constexpr bool warnsOncePerEpisode()
    {
        Budget budget;
        const bool firstDropWarns = budget.admit(kMax, kLine) == Admission::DropAndWarn;
        const bool sameFrameIsQuiet = budget.admit(kMax, kLine) == Admission::Drop;
        budget.endFrame();
        const bool nextFrameIsQuiet = budget.admit(kMax, kLine) == Admission::Drop;
        budget.endFrame();
        budget.endFrame(); // a frame that dropped nothing closes the episode
        const bool warnsAgain = budget.admit(kMax, kLine) == Admission::DropAndWarn;
        return firstDropWarns && sameFrameIsQuiet && nextFrameIsQuiet && warnsAgain;
    }

    static_assert(warnsOncePerEpisode());
    static_assert(Budget::kVerticesPerSphere == 3 * Budget::kSphereSegments * Budget::kVerticesPerLine);
}

TEST_SUITE("DebugDrawBudget")
{
    TEST_CASE("the budget and the primitive sizes")
    {
        CHECK(Budget::kMaxLineVertices == 131072);
        CHECK(Budget::kVerticesPerLine == 2);
        CHECK(Budget::kVerticesPerBox == 24);      // 12 edges
        CHECK(Budget::kSphereSegments == 32);
        CHECK(Budget::kVerticesPerSphere == 192);  // 3 circles of 32 segments
        CHECK(Budget::kVerticesPerCross == 6);     // 3 segments
        CHECK(kSpheresPerFrame == 682);
    }

    TEST_CASE("a primitive that fits is drawn")
    {
        Budget budget;
        CHECK(budget.admit(0, kLine) == Admission::Draw);
        CHECK(budget.admit(0, kBox) == Admission::Draw);
        CHECK(budget.admit(0, kSphere) == Admission::Draw);
        CHECK(budget.admit(kMax - kSphere, kSphere) == Admission::Draw); // it exactly fills the budget
        CHECK(budget.admit(kMax, 0) == Admission::Draw);                 // nothing to append always fits
    }

    TEST_CASE("a primitive that does not fit is dropped whole, and the first drop of an episode warns")
    {
        DrawListModel list;
        CHECK(list.drawMany(kSpheresPerFrame, kSphere) == kSpheresPerFrame);
        CHECK(list.used == kSpheresPerFrame * kSphere);
        CHECK(list.drops == 0);
        CHECK(list.warnings == 0);

        // 128 vertices are left: the next sphere would be drawn two thirds by a per-line check.
        REQUIRE(kMax - list.used == 128);
        CHECK(list.budget.admit(list.used, kSphere) == Admission::DropAndWarn);
        CHECK(list.used == kSpheresPerFrame * kSphere); // nothing of it was appended
        CHECK(list.used % kSphere == 0);                // the list holds whole spheres only
    }

    TEST_CASE("later drops in the same frame and in the following overflowing frames do not warn")
    {
        DrawListModel list;

        // The EQS overlay at its candidate cap: 1024 candidates and the best marker, all as spheres.
        constexpr std::size_t overlaySpheres = 1025;
        for (int frame = 0; frame < 5; ++frame)
        {
            CAPTURE(frame);
            CHECK(list.drawMany(overlaySpheres, kSphere) == kSpheresPerFrame);
            CHECK(list.warnings == 1); // the first drop of the first frame, never again
            list.endFrame();
        }
        CHECK(list.drops == 5 * static_cast<int>(overlaySpheres - kSpheresPerFrame));
    }

    TEST_CASE("after a frame without drops the next drop warns again")
    {
        DrawListModel list;
        list.drawMany(kSpheresPerFrame + 1, kSphere);
        list.endFrame();
        list.drawMany(kSpheresPerFrame + 1, kSphere);
        list.endFrame();
        REQUIRE(list.warnings == 1);

        SUBCASE("a frame that drew a little")
        {
            CHECK(list.drawMany(10, kSphere) == 10);
            list.endFrame();
        }
        SUBCASE("a frame that drew nothing")
        {
            list.endFrame();
        }
        CHECK(list.warnings == 1);

        list.drawMany(kSpheresPerFrame + 1, kSphere);
        CHECK(list.warnings == 2); // a new episode
        list.endFrame();
        list.drawMany(kSpheresPerFrame + 1, kSphere);
        CHECK(list.warnings == 2); // and again one warning for all of it
    }

    TEST_CASE("a frame that exactly fills the budget is not an overflow")
    {
        DrawListModel list;

        SUBCASE("on its own it neither drops nor warns")
        {
            CHECK(list.drawMany(kMax / kLine, kLine) == kMax / kLine);
            CHECK(list.used == kMax);
            CHECK(list.drops == 0);
            CHECK(list.warnings == 0);

            // The list is full now: one more line is an overflow.
            CHECK_FALSE(list.draw(kLine));
            CHECK(list.warnings == 1);
        }
        SUBCASE("after an overflowing frame it closes the episode")
        {
            list.drawMany(kMax / kLine + 1, kLine);
            REQUIRE(list.warnings == 1);
            list.endFrame();

            // 682 spheres and 64 lines: exactly the budget, nothing dropped.
            CHECK(list.drawMany(kSpheresPerFrame, kSphere) == kSpheresPerFrame);
            CHECK(list.drawMany(64, kLine) == 64);
            CHECK(list.used == kMax);
            CHECK(list.warnings == 1);
            list.endFrame();

            CHECK_FALSE(list.draw(kMax + kLine)); // larger than the whole budget
            CHECK(list.warnings == 2);
        }
    }

    TEST_CASE("a smaller primitive is still admitted after a larger one was dropped")
    {
        DrawListModel list;
        list.drawMany(kSpheresPerFrame, kSphere);
        REQUIRE(kMax - list.used == 128);

        CHECK_FALSE(list.draw(kSphere)); // 192 > 128
        CHECK(list.warnings == 1);

        CHECK(list.draw(kLine)); // 2 fit
        CHECK(list.draw(kBox));  // 24 fit
        CHECK(list.used == kSpheresPerFrame * kSphere + kLine + kBox);

        // 102 vertices are left: 51 lines fill the list, and what follows is dropped in the same episode.
        CHECK(list.drawMany(60, kLine) == 51);
        CHECK(list.used == kMax);
        CHECK(list.warnings == 1);
    }

    TEST_CASE("no vertex count wraps the check")
    {
        constexpr std::size_t huge = std::numeric_limits<std::size_t>::max();

        Budget budget;
        CHECK(budget.admit(huge, kLine) == Admission::DropAndWarn);
        CHECK(budget.admit(kLine, huge) == Admission::Drop);
        CHECK(budget.admit(huge, huge) == Admission::Drop);
        CHECK(budget.admit(kMax + 1, 0) == Admission::Drop); // a list already past the budget takes nothing
    }
}
