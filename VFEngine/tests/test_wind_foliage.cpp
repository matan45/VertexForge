#include <doctest.h>
#include <material/MaterialTypes.hpp>
#include <material/MaterialAsset.hpp>
#include <render/gpudriven/GPUDrivenTypes.hpp>
#include <render/material/MaterialPBRExtractor.hpp>
#include <render/ShaderPhase.hpp>
#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>

namespace {
    // The wind code of the shaders itself.
    namespace shader {
        using namespace glm;
#include "../../resources/shaders/vegetation/wind_common.glsl"
    }
    using shader::windHash;
    using shader::windNoise;
    using shader::windSway;
}

// ============================================================
// VK-1580 foliage wind — CPU-only unit tests (doctest).
// Global wind: a single FoliageWind gate bit + a material receiveWind flag; all sway
// parameters come from the shared grass WindSystem, so there is no per-object GPU data.
// ============================================================

TEST_CASE("FoliageWind is bit 8 and collides with no other packed field") {
    namespace F = render::gpudriven::ObjectFlags;

    CHECK(F::FoliageWind == (1u << 8));

    const uint32_t categoryMask = 0xFu << 13;                                   // bits 13-16
    const uint32_t layerField   = F::LayerMask << F::LayerShift;                // bits 18-22
    const uint32_t shadingField = F::ShadingModelMask << F::ShadingModelShift;  // bits 23-24
    const uint32_t profileField = F::ProfileIndexMask << F::ProfileIndexShift;  // bits 25-31
    // VK-1620 added BlendToTerrain at bit 0; listing it here is what makes the NEXT flag get
    // checked against it too.
    const uint32_t namedBits = F::AlphaMask | F::Translucent | F::NoCull | F::NoOcclude |
                               F::UniformScale | F::AdditiveBlend | F::MultiplyBlend |
                               F::TerrainTile | F::Selected | F::Billboard | F::Instanced |
                               F::ShadowStatic | F::BlendToTerrain;

    CHECK((F::FoliageWind & categoryMask) == 0u);
    CHECK((F::FoliageWind & layerField)   == 0u);
    CHECK((F::FoliageWind & shadingField) == 0u);
    CHECK((F::FoliageWind & profileField) == 0u);
    CHECK((F::FoliageWind & namedBits)    == 0u);
}

TEST_CASE("FoliageWind coexists with toon + layer + instanced packing") {
    namespace F = render::gpudriven::ObjectFlags;

    uint32_t flags = 0;
    flags |= F::Instanced;
    flags |= (7u & F::LayerMask) << F::LayerShift;         // render layer 7
    F::packShadingFlags(flags, F::ShadingModelToon, 42);   // bits 23-31
    const uint32_t before = flags;

    flags |= F::FoliageWind;                               // set the foliage gate

    // The gate bit is set and nothing else changed.
    CHECK((flags & F::FoliageWind) != 0u);
    CHECK((flags & ~F::FoliageWind) == before);
    CHECK((flags & F::Instanced) != 0u);
    CHECK(((flags >> F::LayerShift) & F::LayerMask) == 7u);
    CHECK(((flags >> F::ShadingModelShift) & F::ShadingModelMask) == F::ShadingModelToon);
    CHECK(((flags >> F::ProfileIndexShift) & F::ProfileIndexMask) == 42u);
}

TEST_CASE("MaterialPBRExtractor propagates receiveWind") {
    material::MaterialData windy = material::MaterialAsset::createDefault("WindyMat");
    windy.receiveWind = true;
    auto pbr = render::mesh::MaterialPBRExtractor::extractPBRFromMaterial(windy);
    CHECK(pbr.receiveWind == true);

    material::MaterialData rigid = material::MaterialAsset::createDefault("RigidMat");
    auto pbrRigid = render::mesh::MaterialPBRExtractor::extractPBRFromMaterial(rigid);
    CHECK(pbrRigid.receiveWind == false);
}

namespace {
    // Mirror of the mesh shader's height normalization (mesh_shader_gpudriven.glsl):
    //   vh = clamp((y - aabbMinY) / (aabbMaxY - aabbMinY), 0, 1);  factor = vh*vh.
    // A degenerate AABB (height <= 1e-4) disables wind (windActive = false).
    float foliageHeightFactor(float y, float aabbMinY, float aabbMaxY) {
        const float h = aabbMaxY - aabbMinY;
        if (h <= 1e-4f) return 0.0f;
        const float vh = std::clamp((y - aabbMinY) / h, 0.0f, 1.0f);
        return vh * vh;
    }

    glm::vec2 directionAt(double degrees) {
        const double angle = glm::radians(degrees);
        return {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
    }

    float largestDifference(const glm::vec2& a, const glm::vec2& b) {
        return (std::max)(std::abs(a.x - b.x), std::abs(a.y - b.y));
    }
}

TEST_CASE("VK-1961: a turning wind does not shake a plant far from the origin") {
    // 1000 units away. The phase stands still, so only the turn moves the plant.
    const glm::vec2 position(600.0f, 800.0f);
    float largestStep = 0.0f;
    glm::vec2 previous = windSway(position, directionAt(-60.0), 0.4f);
    for (int i = 1; i <= 13500; ++i) {
        const glm::vec2 sway = windSway(position, directionAt(-60.0 + i * 0.01), 0.4f);
        largestStep = (std::max)(largestStep, largestDifference(sway, previous));
        previous = sway;
    }
    CHECK(largestStep > 0.0f);
    CHECK(largestStep < 0.002f); // a wave along the wind itself takes steps up to 0.087
}

TEST_CASE("VK-1961: the waves run with the wind") {
    for (int i = 0; i < 8; ++i) {
        CAPTURE(i);
        const glm::vec2 wind = directionAt(i * 45.0);
        // The phase grows with time. 0.2 radians later the same sway is found 0.4 units further downwind.
        for (const float along : {0.0f, 3.0f, 9.5f})
            CHECK(largestDifference(windSway(wind * along, wind, 1.5f), windSway(wind * (along + 0.4f), wind, 1.7f)) < 0.0001f);
        CHECK(largestDifference(windSway(glm::vec2(0.0f), wind, 1.5f), windSway(wind * -0.4f, wind, 1.7f)) > 0.01f);
    }
}

TEST_CASE("VK-1961: the wind can turn through 180 degrees") {
    const glm::vec2 position(37.0f, -12.0f);
    CHECK(largestDifference(windSway(position, directionAt(179.99), 2.0f), windSway(position, directionAt(-179.99), 2.0f)) < 0.002f);
}

TEST_CASE("VK-1961: the sway repeats when its phase wraps") {
    const float period = static_cast<float>(render::windSwayPeriod);
    for (const float phase : {0.0f, 1.0f, 2.5f}) {
        CAPTURE(phase);
        const glm::vec2 position(5.0f, 8.0f);
        CHECK(largestDifference(windSway(position, directionAt(20.0), phase), windSway(position, directionAt(20.0), phase + period)) < 0.0005f);
    }
}

TEST_CASE("VK-1961: a wind straight up gives a finite sway") {
    // The Direction field of the grass panel allows (0, 1, 0).
    const glm::vec2 sway = windSway({5.0f, 8.0f}, {0.0f, 0.0f}, 1.0f);
    CHECK(std::isfinite(sway.x));
    CHECK(std::isfinite(sway.y));
}

TEST_CASE("VK-1935: the turbulence offset can wrap after 256 cells") {
    // Quarters, so that adding 256 is exact in float.
    for (const glm::vec2 p : {glm::vec2(0.25f, 0.5f), glm::vec2(255.75f, 12.5f), glm::vec2(-3.25f, -200.75f)}) {
        CAPTURE(p.x);
        CHECK(windNoise(p + 256.0f) == windNoise(p));
        CHECK(windNoise(p + 128.0f) != doctest::Approx(windNoise(p)));
    }
    // No seam where the lattice starts again.
    CHECK(windNoise({255.999f, 7.5f}) == doctest::Approx(windNoise({256.001f, 7.5f})).epsilon(0.01));
}

TEST_CASE("Foliage wind height factor anchors the root and saturates at the tip") {
    // Base anchored (0), tip full (1), midpoint quadratic (0.25).
    CHECK(foliageHeightFactor(0.0f, 0.0f, 4.0f) == doctest::Approx(0.0f));
    CHECK(foliageHeightFactor(4.0f, 0.0f, 4.0f) == doctest::Approx(1.0f));
    CHECK(foliageHeightFactor(2.0f, 0.0f, 4.0f) == doctest::Approx(0.25f));

    // Out-of-bounds clamps.
    CHECK(foliageHeightFactor(-1.0f, 0.0f, 4.0f) == doctest::Approx(0.0f));
    CHECK(foliageHeightFactor(9.0f, 0.0f, 4.0f) == doctest::Approx(1.0f));

    // Non-zero base offset (mesh authored off the origin).
    CHECK(foliageHeightFactor(5.0f, 5.0f, 15.0f) == doctest::Approx(0.0f));
    CHECK(foliageHeightFactor(10.0f, 5.0f, 15.0f) == doctest::Approx(0.25f));

    // Degenerate AABB => no wind (div-by-zero guard).
    CHECK(foliageHeightFactor(3.0f, 3.0f, 3.0f) == doctest::Approx(0.0f));
}

TEST_CASE("windHash is deterministic, decorrelated, and in [0,1)") {
    const glm::vec2 a(12.0f, 7.0f);
    const glm::vec2 b(13.0f, 7.0f);

    CHECK(windHash(a) == doctest::Approx(windHash(a)));   // deterministic
    CHECK(windHash(a) != doctest::Approx(windHash(b)));   // neighbors decorrelate

    for (int i = 0; i < 64; ++i) {
        const float h = windHash(glm::vec2(static_cast<float>(i) * 1.7f, static_cast<float>(i) * 3.1f));
        CHECK(h >= 0.0f);
        CHECK(h < 1.0f);
    }
}
