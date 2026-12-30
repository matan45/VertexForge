#pragma once
#include "asset/AssetDatabase.hpp"
#include "asset/AssetMetadata.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include "events/EventDispatcher.hpp"
#include "events/project/ResourceEvents.hpp"
#include "resource/AssetTypes.hpp"
#include <ctime>
#include <string>

// VK-1900: what a tool window does after it wrote a .vfImage the user chose the path of. The path may name an
// existing asset: it keeps its GUID, and every loaded copy is told to reload.
namespace windows
{
    // Any thread. source names the tool, e.g. "procedural://heightmap".
    inline void writeGeneratedTextureMeta(const std::string& texturePath, const std::string& source)
    {
        const auto metaPath = asset::AssetMetadataSerializer::getMetaPath(texturePath);
        auto& db = asset::AssetDatabase::instance();
        auto metadata = asset::AssetMetadataSerializer::load(metaPath);
        const bool isNew = !metadata;
        if (isNew)
        {
            if (!asset::AssetMetadataSerializer::mayCreate(metaPath))
                return;
            metadata.emplace();
            metadata->guid = db.guidForNewMeta(texturePath);
        }
        metadata->type = resource::AssetType::Texture;
        metadata->importSourcePath = source;
        metadata->importOptions.clear(); // of the importer that wrote the file before, if any
        metadata->formatVersion = asset::AssetMetadata::kCurrentFormatVersion;

        const auto time = std::time(nullptr);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &time);
#else
        localtime_r(&time, &tm);
#endif
        char buf[32];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
        metadata->importTimestamp = buf;

        if (!asset::AssetMetadataSerializer::save(*metadata, metaPath) && isNew)
            db.noteMetaNotSaved(metadata->guid);
    }

    // Main thread.
    inline void publishGeneratedTexture(const std::string& texturePath, const std::string& source)
    {
        services::ImportResult result;
        result.success = true;
        result.sourcePath = source;
        result.outputPath = texturePath;
        result.assetType = resource::AssetType::Texture;

        events::resource::ImportCompletedNotification notification;
        notification.results.push_back(result);
        events::EventDispatcher::instance().publish(notification);
    }
}
