#include "TextureReloadSource.hpp"
#include "Device.hpp"
#include "Texture.hpp"
#include "asset/AssetPathMatch.hpp"
#include "print/Log.hpp"
#include "resource/TextureResource.hpp"
#include "resource/Types.hpp"
#include <exception>
#include <utility>

namespace core
{
    TextureReloadSource::TextureReloadSource(Device& device, std::string path)
        : device(device), path(std::move(path))
    {
    }

    bool TextureReloadSource::matches(const std::string& key) const
    {
        return asset::isSameAsset(key, path);
    }

    std::unique_ptr<Texture> TextureReloadSource::create(vk::Format requestedFormat)
    {
        try
        {
            if (!wasRead)
            {
                wasRead = true;
                auto fresh = std::make_shared<resource::TextureData>(resource::TextureResource::loadTexture(path));
                if (fresh->mipData.empty())
                {
                    vfLogError("Reimported texture '{}' could not be read, its old copies stay in use", path);
                }
                data = std::move(fresh);
            }
            if (!data || data->mipData.empty()) return nullptr;

            auto texture = std::make_unique<Texture>(device);
            if (texture->loadTextureFromData(*data, requestedFormat, false)) return texture;
        }
        catch (const std::exception& e)
        {
            vfLogError("Reimported texture '{}' could not be uploaded: {}", path, e.what());
        }
        return nullptr;
    }
}
