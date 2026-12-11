// VK-1805: volumetric fog turned the whole viewport black in a scene without geometry. The fog compute
// ran only behind the "has mesh objects or terrain tiles" check, while the composite ran whenever fog was
// enabled and applied a volume nobody had filled. These are the two pure rules that replace that: which
// compute path a frame takes, and whether the composite may run.
#include "doctest.h"

#include <render/volumetric/VolumetricFogComputePlan.hpp>
#include <render/volumetric/VolumetricIntegrationGate.hpp>

#include <cstdint>

using render::volumetric::FogComputeMode;
using render::volumetric::FogComputePlan;
using render::volumetric::planFogCompute;
using render::volumetric::VolumetricIntegrationGate;

TEST_CASE("fog compute plan: a frame without geometry still integrates the volume")
{
    const FogComputePlan plan = planFogCompute(true, false, false);

    CHECK(plan.mode == FogComputeMode::FogOnly);
    // No shadow pass ran, so the inject pass must not sample the sun's shadow map.
    CHECK_FALSE(plan.sunShadowsValid);
}

TEST_CASE("fog compute plan: a frame with geometry keeps the regular path and its sun shadows")
{
    const FogComputePlan plan = planFogCompute(true, true, false);

    CHECK(plan.mode == FogComputeMode::WithGeometry);
    CHECK(plan.sunShadowsValid);
}

TEST_CASE("fog compute plan: nothing is integrated while fog is off")
{
    CHECK(planFogCompute(false, true, false) == FogComputePlan{FogComputeMode::None, false});
    CHECK(planFogCompute(false, false, false) == FogComputePlan{FogComputeMode::None, false});
}

TEST_CASE("fog compute plan: a render-texture pre-pass never integrates the main view's volume")
{
    CHECK(planFogCompute(true, true, true).mode == FogComputeMode::None);
    CHECK(planFogCompute(true, false, true).mode == FogComputeMode::None);
    CHECK(planFogCompute(false, true, true).mode == FogComputeMode::None);
}

TEST_CASE("fog compute plan is usable in constant expressions")
{
    static_assert(planFogCompute(true, false, false).mode == FogComputeMode::FogOnly);
    static_assert(planFogCompute(true, true, false).sunShadowsValid);
    CHECK(true);
}

TEST_CASE("integration gate: a volume that was never integrated is not composited")
{
    VolumetricIntegrationGate gate;

    // Serial 0 = the pipeline has not integrated anything yet. This is the black-viewport case.
    CHECK_FALSE(gate.shouldComposite(0));
    CHECK_FALSE(gate.shouldComposite(0));
}

TEST_CASE("integration gate: each integration is composited exactly once")
{
    VolumetricIntegrationGate gate;

    CHECK(gate.shouldComposite(1));
    // The compute did not run again (for example the last geometry was removed before the fog-only path
    // existed): the stale volume is not applied a second time.
    CHECK_FALSE(gate.shouldComposite(1));
    CHECK(gate.shouldComposite(2));
    CHECK_FALSE(gate.shouldComposite(2));
}

TEST_CASE("integration gate: several integrations between two composites still composite once")
{
    VolumetricIntegrationGate gate;

    CHECK(gate.shouldComposite(1));
    CHECK(gate.shouldComposite(5));
    CHECK_FALSE(gate.shouldComposite(5));
}

TEST_CASE("integration gate: a fresh gate skips a fresh pipeline whatever the old one had reached")
{
    VolumetricIntegrationGate gate;
    CHECK(gate.shouldComposite(std::uint64_t{500}));

    // The composite is re-initialised together with a rebuilt pipeline, whose serial starts at 0 again.
    gate = VolumetricIntegrationGate{};
    CHECK_FALSE(gate.shouldComposite(0));
    CHECK(gate.shouldComposite(1));
}
