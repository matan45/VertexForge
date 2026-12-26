#include <doctest.h>
#include <windows/vfx/SequencePreviewSignature.hpp>

#include <asset/AssetGUID.hpp>
#include <functional>
#include <string>

// VK-1779: the VFX Sequence editor rebuilds its composited preview when, and only when, something
// buildSequenceDesc() reads has changed.

using windows::vfxsequence::sequencePreviewSignature;

namespace
{
    vfx::VFXSequenceData baseSequence()
    {
        vfx::VFXSequenceData data;
        data.seed = 11;
        data.fixedStep = 0.0f;
        data.eventMarkers.push_back(vfx::VFXSequenceEventMarker{0.5f, "Hit", {}});

        vfx::VFXSequenceStep step;
        step.vfxRef = asset::AssetRef::fromGUID(asset::AssetGUID::fromValue(0x0123456789abcdefull));
        step.startTime = 0.25f;
        step.duration = 2.0f;
        step.localPosition = glm::vec3(1.0f, 2.0f, 3.0f);
        step.overrides.push_back(vfx::VFXParamOverride{"startSize", 1.5f});
        data.steps.push_back(step);

        vfx::VFXSequenceStep second = step;
        second.startTime = 1.0f;
        data.steps.push_back(second);
        return data;
    }

    uint64_t signatureOf(const vfx::VFXSequenceData& data)
    {
        return sequencePreviewSignature(data, 0u, 1.0f);
    }

    // The signature after `edit`, compared with the unedited one.
    bool changes(const std::function<void(vfx::VFXSequenceData&)>& edit)
    {
        const vfx::VFXSequenceData before = baseSequence();
        vfx::VFXSequenceData after = baseSequence();
        edit(after);
        return signatureOf(before) != signatureOf(after);
    }
}

TEST_SUITE("VFXSequencePreviewSignature")
{
    TEST_CASE("stable: the same data gives the same signature")
    {
        CHECK(signatureOf(baseSequence()) == signatureOf(baseSequence()));
        CHECK_FALSE(changes([](vfx::VFXSequenceData&) {}));
    }

    TEST_CASE("every step field that feeds the composite changes it (the fields of the bug included)")
    {
        CHECK(changes([](auto& d) { d.steps[0].localPosition.x += 0.5f; }));
        CHECK(changes([](auto& d) { d.steps[0].localEulerDeg.y = 45.0f; }));
        CHECK(changes([](auto& d) { d.steps[0].localScale.z = 2.0f; }));
        CHECK(changes([](auto& d) { d.steps[0].loop = true; }));
        CHECK(changes([](auto& d) { d.steps[0].duration = 3.0f; }));
        CHECK(changes([](auto& d) { d.steps[0].stopMode = vfx::VFXStepStopMode::StopAfterDuration; }));
        CHECK(changes([](auto& d) { d.steps[0].startTime = 0.75f; }));
        CHECK(changes([](auto& d) { d.steps[0].cueName = "Fire"; }));
        CHECK(changes([](auto& d) { d.steps[0].kind = vfx::VFXStepKind::Sound; }));
        CHECK(changes([](auto& d) { d.steps[0].trigger = vfx::VFXStepTrigger::Cue; }));
        CHECK(changes([](auto& d) { d.steps[0].vfxRef = asset::AssetRef(); }));
        CHECK(changes([](auto& d) { d.steps[0].probability = 0.5f; }));
        CHECK(changes([](auto& d) { d.steps[0].variantGroup = 2; }));
        CHECK(changes([](auto& d) { std::get<float>(d.steps[0].overrides[0].value) = 2.0f; }));
        CHECK(changes([](auto& d) { d.steps[0].overrides[0].name = "lifetime"; }));
        CHECK(changes([](auto& d) { d.steps[0].overrides.clear(); }));
        CHECK(changes([](auto& d) { d.steps.pop_back(); }));
    }

    TEST_CASE("the sequence-level inputs change it")
    {
        CHECK(changes([](auto& d) { d.seed = 12; }));
        CHECK(changes([](auto& d) { d.fixedStep = 1.0f / 60.0f; }));
        CHECK(changes([](auto& d) { d.eventMarkers[0].time = 0.6f; }));
        CHECK(changes([](auto& d) { d.eventMarkers[0].cueName = "Land"; }));
        CHECK(changes([](auto& d) { d.eventMarkers.clear(); }));

        const vfx::VFXSequenceData data = baseSequence();
        CHECK(sequencePreviewSignature(data, 0u, 1.0f) != sequencePreviewSignature(data, 99u, 1.0f));
        CHECK(sequencePreviewSignature(data, 0u, 1.0f) != sequencePreviewSignature(data, 0u, 0.5f));
    }

    TEST_CASE("fields the composite does not read leave it alone")
    {
        CHECK_FALSE(changes([](auto& d) { d.steps[0].label = "Sparks"; }));
        CHECK_FALSE(changes([](auto& d) { d.steps[0].socketName = "hand_r"; }));
        CHECK_FALSE(changes([](auto& d) { d.steps[0].volume = 0.25f; }));
        CHECK_FALSE(changes([](auto& d) { d.steps[0].emitCueName = "Boom"; }));
        CHECK_FALSE(changes([](auto& d) { d.steps[0].outputEventName = "impact"; }));
        CHECK_FALSE(changes([](auto& d) { d.steps[0].eventBudget = 4; }));
        CHECK_FALSE(changes([](auto& d) { d.name = "Renamed"; }));
        CHECK_FALSE(changes([](auto& d) { d.prewarm = 1.0f; }));
        CHECK_FALSE(changes([](auto& d) { d.stableLoop = true; }));
        CHECK_FALSE(changes([](auto& d) { d.eventMarkers[0].payload.scalar = 3.0f; }));
    }

    TEST_CASE("curve and gradient overrides are compared by value")
    {
        auto withCurve = [](float y)
        {
            vfx::VFXSequenceData d = baseSequence();
            vfx::VFXCurve curve;
            curve.keys.push_back({0.0f, 0.0f, 0.0f, 0.0f});
            curve.keys.push_back({1.0f, y, 0.0f, 0.0f});
            d.steps[0].overrides.push_back(vfx::VFXParamOverride{"sizeOverLifetime", curve});
            return d;
        };
        CHECK(signatureOf(withCurve(1.0f)) == signatureOf(withCurve(1.0f)));
        CHECK(signatureOf(withCurve(1.0f)) != signatureOf(withCurve(0.5f)));

        auto withGradient = [](float alpha)
        {
            vfx::VFXSequenceData d = baseSequence();
            vfx::VFXGradient gradient;
            gradient.stops.push_back({0.0f, glm::vec4(1.0f)});
            gradient.stops.push_back({1.0f, glm::vec4(1.0f, 1.0f, 1.0f, alpha)});
            d.steps[0].overrides.push_back(vfx::VFXParamOverride{"colorOverLifetime", gradient});
            return d;
        };
        CHECK(signatureOf(withGradient(0.0f)) != signatureOf(withGradient(1.0f)));
    }
}
