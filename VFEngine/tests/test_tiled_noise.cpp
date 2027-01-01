#include <doctest.h>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

// VK-1960: the cloud and fog noise textures are read with a repeating sampler, but their noise did not repeat. Every
// tile of the texture ended in a straight line. This file runs the noise code of the shaders itself.
namespace
{
    namespace shader
    {
        using namespace glm;
#include "../../resources/shaders/cloud/tiled_noise.glsl"
    }
}

#include <export/ShaderCompiler.hpp>
#include <resource/ShaderResource.hpp>
#include <resource/Types.hpp>

#include "test_repo_scan_helpers.hpp"

namespace
{
    namespace fs = std::filesystem;

    // The noise as it was: the same cells, which never wrap.
    float endlessPerlin(const glm::vec3& p)
    {
        const glm::vec3 cell = glm::floor(p);
        const glm::vec3 f = glm::fract(p);
        const glm::vec3 u = f * f * (3.0f - 2.0f * f);
        const auto corner = [&cell](int x, int y, int z) { return shader::hash3D(cell + glm::vec3(x, y, z)); };
        const float x0 = glm::mix(corner(0, 0, 0), corner(1, 0, 0), u.x);
        const float x1 = glm::mix(corner(0, 1, 0), corner(1, 1, 0), u.x);
        const float x2 = glm::mix(corner(0, 0, 1), corner(1, 0, 1), u.x);
        const float x3 = glm::mix(corner(0, 1, 1), corner(1, 1, 1), u.x);
        return glm::mix(glm::mix(x0, x1, u.y), glm::mix(x2, x3, u.y), u.z);
    }

    struct Steps
    {
        float inside = 0.0f; // the largest difference between two neighbour texels
        float edge = 0.0f;   // the same between the last texel and the first one of the next tile
    };

    // Walks lines of texels along each axis, spread over the texture.
    template <typename Noise>
    Steps measureSteps(Noise noise)
    {
        constexpr int size = 64;
        Steps steps;
        for (int axis = 0; axis < 3; ++axis)
        {
            for (int a = 0; a < size; a += 7)
            {
                for (int b = 0; b < size; b += 7)
                {
                    std::array<float, size> line{};
                    for (int i = 0; i < size; ++i)
                    {
                        glm::vec3 texel;
                        texel[axis] = static_cast<float>(i);
                        texel[(axis + 1) % 3] = static_cast<float>(a);
                        texel[(axis + 2) % 3] = static_cast<float>(b);
                        line[static_cast<size_t>(i)] = noise(texel / static_cast<float>(size));
                    }
                    for (size_t i = 1; i < line.size(); ++i)
                        steps.inside = (std::max)(steps.inside, std::abs(line[i] - line[i - 1]));
                    steps.edge = (std::max)(steps.edge, std::abs(line.front() - line.back()));
                }
            }
        }
        return steps;
    }

    fs::path shaderFile(const char* relativePath)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE(root.has_value());
        return *root / "resources" / "shaders" / relativePath;
    }
}

TEST_SUITE("TiledNoise")
{
    TEST_CASE("a cell wraps into its period")
    {
        CHECK(shader::wrapCell({-1, 0, 4}, {0, 0, 0}, {4, 4, 4}) == glm::ivec3(3, 0, 0));
        // The type map of the weather starts at cell (42, 17), which keeps its old look.
        CHECK(shader::wrapCell({45, 20, 16}, {42, 17, 0}, {3, 3, 16}) == glm::ivec3(42, 17, 0));
        CHECK(shader::wrapCell({41, 16, 9}, {42, 17, 0}, {3, 3, 16}) == glm::ivec3(44, 19, 9));
        CHECK(shader::wrapCell({43, 18, 9}, {42, 17, 0}, {3, 3, 16}) == glm::ivec3(43, 18, 9));
    }

    TEST_CASE("the noise repeats after its period, on every axis")
    {
        for (const int frequency : {4, 8, 16, 32})
        {
            CAPTURE(frequency);
            const glm::ivec3 period(frequency);
            for (int axis = 0; axis < 3; ++axis)
            {
                CAPTURE(axis);
                glm::vec3 oneTile(0.0f);
                oneTile[axis] = static_cast<float>(frequency);
                int different = 0;
                for (int i = 0; i < 512; ++i)
                {
                    // Eighths of a cell, so that adding the period loses no bits.
                    const glm::vec3 p = glm::vec3(i % 8, (i / 8) % 8, i / 64) * 0.375f;
                    different += shader::tiledWorleyNoise3D(p, period) != shader::tiledWorleyNoise3D(p + oneTile, period);
                    different += shader::tiledPerlinNoise3D(p, glm::ivec3(0), period) !=
                                 shader::tiledPerlinNoise3D(p + oneTile, glm::ivec3(0), period);
                }
                CHECK(different == 0);
            }
        }
    }

    TEST_CASE("a texture has no step where the next tile begins")
    {
        const Steps shape = measureSteps([](const glm::vec3& p) { return shader::tiledPerlinWorley(p, 4); });
        CHECK(shape.edge <= shape.inside);
        const Steps octave = measureSteps([](const glm::vec3& p) { return shader::tiledWorley(p, 8); });
        CHECK(octave.edge <= octave.inside);

        // The measure sees the old fault.
        const Steps endless = measureSteps([](const glm::vec3& p) { return endlessPerlin(p * 4.0f); });
        CHECK(endless.edge > endless.inside * 4.0f);
    }

    TEST_CASE("away from the edge the noise is what it was")
    {
        int different = 0;
        for (int i = 0; i < 1000; ++i)
        {
            const glm::vec3 p = glm::vec3(i % 10, (i / 10) % 10, i / 100) * 0.29f; // cells 0 to 2 of 4
            different += shader::tiledPerlinNoise3D(p, glm::ivec3(0), glm::ivec3(4)) != endlessPerlin(p);
        }
        CHECK(different == 0);
    }

    TEST_CASE("the noise shaders compile, and a texture takes only noise that repeats")
    {
        for (const char* name : {"cloud/cloud_noise_gen.glsl", "cloud/cloud_weather_gen.glsl",
                                 "volumetric/fog_noise_gen.glsl", "cloud/cloud_raymarch.glsl"})
        {
            CAPTURE(name);
            const fs::path path = shaderFile(name);
            const auto stages = resource::ShaderResource::readShaderFile(path.string());
            REQUIRE(!stages.empty());
            shaderCompiler::CompileOptions options;
            options.includeBasePath = path.parent_path();
            for (const auto& stage : stages)
            {
                const auto spirv = shaderCompiler::compile(
                    stage.source, shaderCompiler::shaderTypeToVulkanStage(static_cast<uint8_t>(stage.type)), name, options);
                CHECK(!spirv.empty());
            }

            // perlinNoise3D of cloud_common.glsl does not repeat. The ray march reads it at world positions.
            if (std::string(name) != "cloud/cloud_raymarch.glsl")
            {
                const std::string code = repo_scan::readFile(path);
                CHECK(code.find("tiled") != std::string::npos);
                CHECK(code.find("perlinNoise3D(") == std::string::npos);
            }
        }
    }
}
