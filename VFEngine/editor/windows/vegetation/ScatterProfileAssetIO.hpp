#pragma once
// VK-1585: save a reusable .vfScatterProfile asset (profile file + .vfmeta sidecar). Shared by the
// grass and foliage scatter panels; mirrors ToonProfileEditorWindow::saveProfile. Loading a profile
// is just vegetation::loadScatterProfileFile — no metadata needed on read.
#include "vegetation/VegetationScatterTypes.hpp"
#include "vegetation/ScatterProfileSerialization.hpp"
#include "asset/AssetDatabase.hpp"
#include "asset/AssetMetadata.hpp"
#include "asset/AssetMetadataSerializer.hpp"
#include "asset/AssetGUID.hpp"
#include "resource/AssetTypes.hpp"
#include <string>

namespace windows
{
    // Writes `profile` to `path` as a .vfScatterProfile plus its .vfmeta sidecar (so the content
    // browser + game export recognise the asset). Returns false if the profile file write failed.
    inline bool saveScatterProfileAsset(const std::string& path, const vegetation::ScatterProfile& profile)
    {
        if (!vegetation::saveScatterProfileFile(path, profile))
            return false;

        const auto metaPath = asset::AssetMetadataSerializer::getMetaPath(path);
        const auto existing = asset::AssetMetadataSerializer::load(metaPath);
        if (!existing && !asset::AssetMetadataSerializer::mayCreate(metaPath))
            return true; // the profile itself is saved

        asset::AssetMetadata meta;
        auto& db = asset::AssetDatabase::instance();
        meta.guid = existing ? existing->guid : db.guidForNewMeta(path); // saving again keeps it
        meta.type = resource::AssetType::ScatterProfile;
        meta.importSourcePath = "editor://scatterprofile";
        meta.formatVersion = 1;
        if (!asset::AssetMetadataSerializer::save(meta, metaPath) && !existing)
            db.noteMetaNotSaved(meta.guid);
        return true;
    }
}
