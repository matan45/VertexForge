#pragma once

#include "AssetFieldSupport.hpp"
#include "SettingsTable.hpp"

#include "asset/AssetRef.hpp"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <string_view>

// VK-1844: the asset field of a settings table, hoisted from UIToolSupport.cpp (VK-1659) so the Destructible table
// (DestructionToolSupport.cpp) shares it.
namespace mcp::tools
{
    // A compile-time string: the full argument path ("image.textureRef") of an asset field's error messages,
    // and its extension. Template parameter objects have static storage, so views into them stay valid.
    template <std::size_t N>
    struct FieldLiteral
    {
        char text[N]{};

        constexpr FieldLiteral(const char (&value)[N])
        {
            for (std::size_t i = 0; i < N; ++i)
            {
                text[i] = value[i];
            }
        }

        constexpr std::string_view view() const
        {
            return std::string_view(text, N - 1);
        }
    };

    constexpr std::string_view afterLastDot(std::string_view path)
    {
        const std::size_t dot = path.rfind('.');
        return dot == std::string_view::npos ? path : path.substr(dot + 1);
    }

    // assetField's writer: a function template rather than a lambda, so the template parameter objects are only
    // named in a function template body.
    template <typename T, asset::AssetRef T::*Member, FieldLiteral Path, FieldLiteral Ext, AssetScope Scope>
    void setAssetField(T& value, const nlohmann::json& v)
    {
        value.*Member = assetFieldFromJson(v, Path.text, Ext.view(), Scope);
    }

    // An asset reference exchanged as a project-relative path ("" = none, "guid:<hex>" for a registered asset
    // whose file cannot be found), checked by assetFieldFromJson: the right extension, the file exists, and with
    // InsideProject it lies in the project. A stored table (what an undo replays) takes Anywhere; both report the
    // same form. Main thread (the project root and the asset database).
    template <typename T, asset::AssetRef T::*Member, FieldLiteral Path, FieldLiteral Ext,
              AssetScope Scope = AssetScope::InsideProject>
    env::FieldDesc<T> assetField(std::string_view help)
    {
        env::FieldDesc<T> field;
        field.key = afterLastDot(Path.view());
        field.kind = env::FieldKind::String;
        field.pathExtension = Ext.view();
        field.help = help;
        field.get = [](const T& value) -> nlohmann::json
        {
            return assetFieldJson(value.*Member, AssetScope::InsideProject);
        };
        field.set = &setAssetField<T, Member, Path, Ext, Scope>;
        return field;
    }
}
