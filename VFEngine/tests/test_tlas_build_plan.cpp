#include <doctest.h>

#include <render/raytracing/TlasBuildPlan.hpp>

#include <cstdint>
#include <utility>
#include <vector>

// VK-1929: deleting the last mesh left the TLAS as it was, so the GI probes went on tracing freed acceleration structures.

using render::raytracing::planTlasBuild;
using render::raytracing::TlasBuild;

TEST_SUITE("TlasBuildPlan")
{
    TEST_CASE("VK-1929: the first TLAS waits for an instance")
    {
        CHECK(planTlasBuild(false, 0, 0, false) == TlasBuild::None);
        CHECK(planTlasBuild(false, 0, 0, true) == TlasBuild::None);
        CHECK(planTlasBuild(false, 0, 3, false) == TlasBuild::Rebuild);
    }

    TEST_CASE("VK-1929: losing the last instance builds an empty TLAS, once")
    {
        CHECK(planTlasBuild(true, 3, 0, false) == TlasBuild::Rebuild);
        CHECK(planTlasBuild(true, 3, 0, true) == TlasBuild::Rebuild);
        CHECK(planTlasBuild(true, 0, 0, false) == TlasBuild::None);
        CHECK(planTlasBuild(true, 0, 0, true) == TlasBuild::None);
        CHECK(planTlasBuild(true, 0, 2, false) == TlasBuild::Rebuild);
    }

    TEST_CASE("VK-1929: only the same number of instances is an update")
    {
        CHECK(planTlasBuild(true, 3, 3, false) == TlasBuild::Update);
        CHECK(planTlasBuild(true, 3, 3, true) == TlasBuild::Rebuild); // a compacted BLAS has another address
        CHECK(planTlasBuild(true, 3, 2, false) == TlasBuild::Rebuild);
        CHECK(planTlasBuild(true, 3, 4, false) == TlasBuild::Rebuild);
    }

    TEST_CASE("VK-1929: a scene that loses its meshes and gets new ones")
    {
        bool built = false;
        std::uint32_t builtInstances = 0;
        const std::vector<std::pair<std::uint32_t, TlasBuild>> frames = {
            {0, TlasBuild::None},    {3, TlasBuild::Rebuild}, {3, TlasBuild::Update},  {0, TlasBuild::Rebuild},
            {0, TlasBuild::None},    {2, TlasBuild::Rebuild}, {2, TlasBuild::Update},
        };
        for (std::size_t frame = 0; frame < frames.size(); ++frame)
        {
            CAPTURE(frame);
            const auto [instances, expected] = frames[frame];
            const TlasBuild plan = planTlasBuild(built, builtInstances, instances, false);
            CHECK(plan == expected);
            if (plan == TlasBuild::None) continue;
            built = true;
            builtInstances = instances;
        }
    }
}
