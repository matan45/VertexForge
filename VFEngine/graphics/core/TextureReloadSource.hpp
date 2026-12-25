#pragma once
#include <vulkan/vulkan.hpp>
#include <memory>
#include <string>

namespace resource
{
    struct TextureData;
}

namespace core
{
    class Device;
    class Texture;

    // VK-1900: one .vfImage whose file was rewritten in place, offered to every cache that may hold a copy. The file
    // is read at most once, by the first cache that asks. An owner builds the new copy, points its descriptor or
    // bindless slot at it, then drops the old one; when create() fails the old copy stays.
    // Main thread, render thread idle, and the caller has waited for the device.
    class TextureReloadSource
    {
    private:
        Device& device;
        std::string path;
        std::shared_ptr<const resource::TextureData> data;
        bool wasRead = false;

    public:
        TextureReloadSource(Device& device, std::string path);

        const std::string& getPath() const { return path; }

        // Whether a cache key names this asset; keys may be project-relative.
        bool matches(const std::string& key) const;

        // A new copy of the file, or nullptr (logged). requestedFormat is what the old copy was asked for
        // (Texture::getRequestedFormat), so its owner keeps its choice of sRGB or linear.
        std::unique_ptr<Texture> create(vk::Format requestedFormat);
    };
}
