#include <doctest.h>
#include <tools/MaterialParameterCheck.hpp>

#include <string>

// VK-1720: material_set refuses names the entity's material does not declare, and values whose shape
// the declared type would skip at draw time.

using mcp::tools::DeclaredMaterialParameters;
using mcp::tools::checkMaterialParameterOverride;
using material::ParameterType;

namespace
{
    bool contains(const std::string& text, const std::string& part)
    {
        return text.find(part) != std::string::npos;
    }
}

TEST_SUITE("McpMaterialSet")
{
    TEST_CASE("a material with only a PBR Output node accepts no override")
    {
        const DeclaredMaterialParameters none;
        const auto problem = checkMaterialParameterOverride("baseColor", glm::vec4(1.0f, 0.1f, 0.1f, 1.0f), none);
        REQUIRE(problem.has_value());
        CHECK(contains(*problem, "'baseColor'"));
        CHECK(contains(*problem, "declares no parameters"));
        CHECK(contains(*problem, "Material Editor"));
    }

    TEST_CASE("an unknown name is refused, and the error lists the declared parameters with their types")
    {
        const DeclaredMaterialParameters declared{{"tint", {ParameterType::Color}},
                                                  {"roughnessScale", {ParameterType::Scalar}}};
        const auto problem = checkMaterialParameterOverride("baseColor", 1.0f, declared);
        REQUIRE(problem.has_value());
        CHECK(contains(*problem, "'baseColor' is not declared"));
        CHECK(contains(*problem, "roughnessScale (scalar)"));
        CHECK(contains(*problem, "tint (color (rgba))"));
    }

    TEST_CASE("a declared name takes a value of its shape")
    {
        const DeclaredMaterialParameters declared{{"tint", {ParameterType::Color}},
                                                  {"roughnessScale", {ParameterType::Scalar}},
                                                  {"uvScale", {ParameterType::Vec2}},
                                                  {"offset", {ParameterType::Vec3}}};
        CHECK_FALSE(checkMaterialParameterOverride("tint", glm::vec4(1.0f), declared).has_value());
        CHECK_FALSE(checkMaterialParameterOverride("roughnessScale", 0.5f, declared).has_value());
        CHECK_FALSE(checkMaterialParameterOverride("uvScale", glm::vec2(2.0f), declared).has_value());
        CHECK_FALSE(checkMaterialParameterOverride("offset", glm::vec3(0.0f), declared).has_value());
    }

    TEST_CASE("a value of another arity is refused with the expected shape")
    {
        const DeclaredMaterialParameters declared{{"tint", {ParameterType::Color}},
                                                  {"roughnessScale", {ParameterType::Scalar}}};

        // A color needs four components: [r,g,b] would be skipped by the renderer.
        const auto rgb = checkMaterialParameterOverride("tint", glm::vec3(1.0f), declared);
        REQUIRE(rgb.has_value());
        CHECK(contains(*rgb, "[r,g,b,a]"));

        const auto vector = checkMaterialParameterOverride("roughnessScale", glm::vec2(1.0f), declared);
        REQUIRE(vector.has_value());
        CHECK(contains(*vector, "a number"));
    }

    TEST_CASE("a name declared with two types by two materials takes either")
    {
        const DeclaredMaterialParameters declared{{"amount", {ParameterType::Scalar, ParameterType::Vec3}}};
        CHECK_FALSE(checkMaterialParameterOverride("amount", 1.0f, declared).has_value());
        CHECK_FALSE(checkMaterialParameterOverride("amount", glm::vec3(1.0f), declared).has_value());
        const auto problem = checkMaterialParameterOverride("amount", glm::vec2(1.0f), declared);
        REQUIRE(problem.has_value());
        CHECK(contains(*problem, " or "));
    }
}
