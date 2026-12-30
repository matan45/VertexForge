#pragma once

#include <vulkan/vulkan.hpp>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace core
{
    // What a GPU copy of a texture file is stored under (VK-1923). A file drawn as colour (sRGB) and as data (Unorm)
    // is two images with two bindless slots. The constructor takes both parts, so a bare path does not compile.
    class TextureKey
    {
    private:
        std::string value; // "s:" or "l:" + path

    public:
        TextureKey(std::string_view path, bool srgb) : value(srgb ? "s:" : "l:") { value.append(path); }

        const std::string& text() const { return value; } // the key in a BindlessTextureManager
        std::string path() const { return value.substr(2); }
        std::string_view pathView() const { return std::string_view(value).substr(2); }
        bool srgb() const { return value.front() == 's'; }
        // Of the uncompressed file: core::resolveTextureFormat gives the block format with the same colour space.
        vk::Format format() const { return srgb() ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm; }

        bool operator==(const TextureKey&) const = default;
    };
}

template <>
struct std::hash<core::TextureKey>
{
    size_t operator()(const core::TextureKey& key) const noexcept { return std::hash<std::string>{}(key.text()); }
};
