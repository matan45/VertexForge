#pragma once

#include "material/MaterialTypes.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>

// VK-1720: the strict check of material_set. Header-only so the Tests project pins it
// (test_mcp_material_set.cpp).
namespace mcp::tools
{
    // Name -> the value types the entity's material(s) declare under that name (a default material
    // and per-submesh materials may each declare it).
    using DeclaredMaterialParameters = std::map<std::string, std::set<::material::ParameterType>>;

    inline const char* materialParameterTypeName(::material::ParameterType type)
    {
        switch (type)
        {
        case ::material::ParameterType::Scalar: return "scalar";
        case ::material::ParameterType::Vec2:   return "vec2";
        case ::material::ParameterType::Vec3:   return "vec3";
        case ::material::ParameterType::Vec4:   return "vec4";
        case ::material::ParameterType::Color:  return "color (rgba)";
        }
        return "unknown";
    }

    // The value shape the renderer applies to a parameter of this type (MaterialParameterSet.cpp:
    // Color takes a vec4 like Vec4); anything else is skipped at draw time, i.e. a silent no-op.
    inline bool materialValueMatchesType(const ::material::ParameterValue& value, ::material::ParameterType type)
    {
        switch (type)
        {
        case ::material::ParameterType::Scalar: return std::holds_alternative<float>(value);
        case ::material::ParameterType::Vec2:   return std::holds_alternative<glm::vec2>(value);
        case ::material::ParameterType::Vec3:   return std::holds_alternative<glm::vec3>(value);
        case ::material::ParameterType::Vec4:
        case ::material::ParameterType::Color:  return std::holds_alternative<glm::vec4>(value);
        }
        return false;
    }

    inline const char* materialValueShape(::material::ParameterType type)
    {
        switch (type)
        {
        case ::material::ParameterType::Scalar: return "a number";
        case ::material::ParameterType::Vec2:   return "[x,y]";
        case ::material::ParameterType::Vec3:   return "[x,y,z]";
        case ::material::ParameterType::Vec4:   return "[x,y,z,w]";
        case ::material::ParameterType::Color:  return "[r,g,b,a]";
        }
        return "?";
    }

    // "baseTint (color (rgba)), roughnessScale (scalar)", or "none" when nothing is declared.
    inline std::string describeDeclaredMaterialParameters(const DeclaredMaterialParameters& declared)
    {
        if (declared.empty())
            return "none";
        std::string text;
        for (const auto& [name, types] : declared)
        {
            for (::material::ParameterType type : types)
            {
                if (!text.empty())
                    text += ", ";
                text += name + " (" + materialParameterTypeName(type) + ")";
            }
        }
        return text;
    }

    // The error for overriding `name` with `value`, or nullopt when some declaration accepts it.
    inline std::optional<std::string> checkMaterialParameterOverride(const std::string& name,
                                                                     const ::material::ParameterValue& value,
                                                                     const DeclaredMaterialParameters& declared)
    {
        const auto it = declared.find(name);
        if (it == declared.end() || it->second.empty())
        {
            std::string message = "parameter '" + name + "' is not declared by the entity's material";
            if (declared.empty())
            {
                message += "; the material declares no parameters (a new material has only a PBR Output node: "
                           "add Parameter nodes in the Material Editor)";
            }
            else
            {
                message += "; declared parameters: " + describeDeclaredMaterialParameters(declared);
            }
            return message;
        }

        if (std::any_of(it->second.begin(), it->second.end(),
                        [&value](::material::ParameterType type) { return materialValueMatchesType(value, type); }))
        {
            return std::nullopt;
        }

        std::string expected;
        for (::material::ParameterType type : it->second)
        {
            if (!expected.empty())
                expected += " or ";
            expected += std::string(materialValueShape(type)) + " (" + materialParameterTypeName(type) + ")";
        }
        return "parameter '" + name + "' expects " + expected;
    }
}
