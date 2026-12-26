#pragma once
#include "config/Config.hpp"
#include "registry/AssetImporter.hpp"
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace windows::reimport
{
    // Whether an engine asset can be regenerated from the source file recorded in
    // its .vfmeta, and what to feed the importer if so.
    struct Eligibility
    {
        bool enabled = false;
        std::string sourcePath;     // the recorded source, absolute or project-relative
        std::string reason;         // why it is unavailable; shown as the menu tooltip
        std::vector<import::ImportOptionDesc> descs;                          // importer-declared options
        std::map<std::string, importConfig::ImportOptionValue> storedOptions;  // as baked, from the sidecar
        resource::AssetType type = resource::AssetType::COUNT;
        // Sidecar predates AssetMetadata v4, so storedOptions is empty because nothing
        // was ever recorded — NOT because the importer has no options. A plain reimport
        // therefore rebakes with importer defaults, which the UI has to say out loud.
        bool optionsUnavailable = false;
        // VK-1847: a mesh with a fractured version whose settings were never recorded.
        // storedOptions then holds a best guess, so the UI asks before replaying it.
        bool fractureSettingsGuessed = false;
        // The asset itself is no longer loadable by this engine (a .vfFont written before
        // the format-2.0.0 header, say). Independent of `enabled`: it says the asset NEEDS
        // reimporting, not that it can be. Worth surfacing because the renderer silently
        // substitutes the default font rather than failing visibly (VK-1628).
        bool staleFormat = false;
    };

    // Reads the sidecar next to `assetPath` and decides whether Reimport applies.
    // Cheap enough to call while building a context menu (one small JSON read plus
    // a registry query), but not per frame.
    Eligibility evaluate(const std::filesystem::path& assetPath);

    // Whether importing `type` with `options` also uses settings the sidecar does not record (texture
    // compression, audio). Those fall back to their defaults on a reimport.
    bool usesUnpersistedSettings(resource::AssetType type,
                                 const std::map<std::string, importConfig::ImportOptionValue>& options);

    // Re-runs the importer on `sourcePath`, writing into `destDir` with `options`.
    // Publishes the same Import{Started,Progress,Completed} notifications as the
    // import dialog, so the progress window and the content browser refresh
    // themselves. Returns immediately; ImportJobRunner runs the import on its own thread.
    void run(const std::string& sourcePath, const std::filesystem::path& destDir,
             const std::map<std::string, importConfig::ImportOptionValue>& options);
}
