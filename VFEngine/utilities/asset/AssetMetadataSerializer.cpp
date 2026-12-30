#include "AssetMetadataSerializer.hpp"
#include "../print/Log.hpp"
#include "../resource/AtomicFileWriter.hpp"
#include "../resource/VirtualFileSystem.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace asset
{
    using json = nlohmann::json;

    namespace
    {
        // Everything in a .vfmeta. Throws when a member has the wrong type.
        AssetMetadata parseMetadata(const json& j, const std::filesystem::path& metaPath)
        {
            AssetMetadata metadata;
            metadata.guid = AssetGUID::fromString(j.value("guid", ""));
            metadata.type = AssetMetadataSerializer::stringToAssetType(j.value("type", ""));
            metadata.importSourcePath = j.value("importSource", "");
            metadata.importTimestamp = j.value("importTimestamp", "");
            metadata.formatVersion = j.value("formatVersion", 1u);
            metadata.pluginTypeId = j.value("pluginTypeId", "");

            // VK-1629. The JSON type carries the variant alternative: a bool stays
            // a bool, an integral number an int32_t, a real number a float. An
            // out-of-int32 integer or a nested object/array is dropped rather than
            // silently truncated — the importer then falls back to its default.
            if (j.contains("importOptions") && j["importOptions"].is_object())
            {
                const auto& optionsJson = j["importOptions"];
                for (auto it = optionsJson.begin(); it != optionsJson.end(); ++it)
                {
                    const std::string& key = it.key();
                    const auto& value = it.value();

                    if (value.is_boolean())
                    {
                        metadata.importOptions[key] = value.get<bool>();
                    }
                    else if (value.is_number_integer())
                    {
                        const auto raw = value.get<int64_t>();
                        if (raw < std::numeric_limits<int32_t>::min() ||
                            raw > std::numeric_limits<int32_t>::max())
                        {
                            vfLogWarning("Import option '{}' out of int32 range in {}", key,
                                         metaPath.string());
                            continue;
                        }
                        metadata.importOptions[key] = static_cast<int32_t>(raw);
                    }
                    else if (value.is_number_float())
                    {
                        metadata.importOptions[key] = value.get<float>();
                    }
                    else if (value.is_string())
                    {
                        metadata.importOptions[key] = value.get<std::string>();
                    }
                    else
                    {
                        vfLogWarning("Unsupported import option '{}' in {}", key, metaPath.string());
                    }
                }
            }

            if (j.contains("dependencies") && j["dependencies"].is_array())
            {
                for (const auto& depJson : j["dependencies"])
                {
                    if (!depJson.is_string()) continue;
                    std::string depStr = depJson.get<std::string>();
                    if (!AssetGUID::isStrictHex16(depStr)) continue;

                    AssetGUID dep = AssetGUID::fromString(depStr);
                    if (dep.isValid()) metadata.dependencies.push_back(dep);
                }
            }

            if (j.contains("fractureData"))
            {
                const auto& fj = j["fractureData"];
                FractureMetadata fd;
                fd.fragmentCount = fj.value("fragmentCount", 0u);
                fd.seedDistribution = fj.value("seedDistribution", 0u);
                fd.randomSeed = fj.value("randomSeed", 42u);
                fd.innerUVScale = fj.value("innerUVScale", 1.0f);

                if (fj.contains("fragments"))
                {
                    for (const auto& f : fj["fragments"])
                    {
                        FragmentPhysicsInfo info;
                        if (f.contains("centerOfMass"))
                        {
                            auto& c = f["centerOfMass"];
                            info.centerOfMass = {c[0].get<float>(), c[1].get<float>(), c[2].get<float>()};
                        }
                        info.volume = f.value("volume", 0.0f);
                        if (f.contains("bboxMin"))
                        {
                            auto& b = f["bboxMin"];
                            info.bboxMin = {b[0].get<float>(), b[1].get<float>(), b[2].get<float>()};
                        }
                        if (f.contains("bboxMax"))
                        {
                            auto& b = f["bboxMax"];
                            info.bboxMax = {b[0].get<float>(), b[1].get<float>(), b[2].get<float>()};
                        }
                        fd.fragments.push_back(info);
                    }
                }

                if (fj.contains("connectivity"))
                {
                    for (const auto& c : fj["connectivity"])
                    {
                        fd.connectivity.emplace_back(c[0].get<uint32_t>(), c[1].get<uint32_t>(), c[2].get<float>());
                    }
                }

                metadata.fractureData = fd;
            }

            return metadata;
        }

        // The GUID that a damaged .vfmeta still names, when it names exactly one. A file with version-control conflict
        // marks may name two.
        std::optional<AssetGUID> findGuidInText(std::string_view text)
        {
            constexpr std::string_view key = "\"guid\"";
            constexpr std::string_view blanks = " \t\r\n";
            std::optional<AssetGUID> found;
            for (size_t at = text.find(key); at != std::string_view::npos; at = text.find(key, at + key.size()))
            {
                size_t value = text.find_first_not_of(blanks, at + key.size());
                if (value == std::string_view::npos || text[value] != ':')
                    continue;
                value = text.find_first_not_of(blanks, value + 1);
                if (value == std::string_view::npos || text[value] != '"' || value + 17 >= text.size() ||
                    text[value + 17] != '"')
                    continue;

                const std::string hex(text.substr(value + 1, 16));
                if (!AssetGUID::isStrictHex16(hex))
                    continue;
                const AssetGUID guid = AssetGUID::fromString(hex);
                if (!guid.isValid())
                    continue;
                if (found && *found != guid)
                    return std::nullopt;
                found = guid;
            }
            return found;
        }
    }

    bool AssetMetadataSerializer::save(const AssetMetadata& metadata, const std::filesystem::path& metaPath)
    {
        try
        {
            json j;
            j["guid"] = metadata.guid.toString();
            j["type"] = assetTypeToString(metadata.type);
            j["importSource"] = metadata.importSourcePath;
            j["importTimestamp"] = metadata.importTimestamp;
            j["formatVersion"] = metadata.formatVersion;

            // Plugin-registered asset types (VK-1449): persist the precise
            // type id so the asset survives in DB/search/export even when the
            // owning plugin is currently absent. Absent for built-in types.
            if (!metadata.pluginTypeId.empty())
            {
                j["pluginTypeId"] = metadata.pluginTypeId;
            }

            // VK-1629: the options the asset was imported with, so a reimport can
            // replay them. Written only when non-empty, like the fields above.
            // Each value keeps its variant alternative's natural JSON type, which
            // is what load() discriminates on.
            if (!metadata.importOptions.empty())
            {
                json optionsJson = json::object();
                for (const auto& entry : metadata.importOptions)
                {
                    const std::string key = entry.first;
                    std::visit([&optionsJson, key](const auto& v) { optionsJson[key] = v; },
                               entry.second);
                }
                j["importOptions"] = optionsJson;
            }

            if (!metadata.dependencies.empty())
            {
                // Sorted for deterministic output (stable diffs under VCS)
                auto sorted = metadata.dependencies;
                std::sort(sorted.begin(), sorted.end());

                json depsArr = json::array();
                for (const auto& dep : sorted)
                {
                    depsArr.push_back(dep.toString());
                }
                j["dependencies"] = depsArr;
            }

            if (metadata.fractureData.has_value())
            {
                const auto& fd = metadata.fractureData.value();
                json fractureJson;
                fractureJson["fragmentCount"] = fd.fragmentCount;
                fractureJson["seedDistribution"] = fd.seedDistribution;
                fractureJson["randomSeed"] = fd.randomSeed;
                fractureJson["innerUVScale"] = fd.innerUVScale;

                json fragmentsJson = json::array();
                for (const auto& frag : fd.fragments)
                {
                    json f;
                    f["centerOfMass"] = {frag.centerOfMass.x, frag.centerOfMass.y, frag.centerOfMass.z};
                    f["volume"] = frag.volume;
                    f["bboxMin"] = {frag.bboxMin.x, frag.bboxMin.y, frag.bboxMin.z};
                    f["bboxMax"] = {frag.bboxMax.x, frag.bboxMax.y, frag.bboxMax.z};
                    fragmentsJson.push_back(f);
                }
                fractureJson["fragments"] = fragmentsJson;

                json connectivityJson = json::array();
                for (const auto& [a, b, area] : fd.connectivity)
                {
                    connectivityJson.push_back({a, b, area});
                }
                fractureJson["connectivity"] = connectivityJson;

                j["fractureData"] = fractureJson;
            }

            // The GUID in the old file is what every reference to the asset resolves through, so a write that
            // fails must leave that file whole (VK-1903).
            std::string error;
            if (!resource::writeTextFileAtomically(metaPath, j.dump(2), error))
            {
                vfLogError("Failed to save meta file: {}", error);
                return false;
            }
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to save meta file {}: {}", metaPath.string(), e.what());
            return false;
        }
    }

    MetaFileContent AssetMetadataSerializer::read(const std::filesystem::path& metaPath)
    {
        MetaFileContent content;

        // VK-1842: the same source answers both, the .vfpak entry when the path maps to one, else the loose file.
        const auto& files = resource::VirtualFileSystem::instance();
        if (!files.exists(metaPath.string()))
            return content;

        const std::vector<uint8_t> bytes = files.readFile(metaPath.string());
        if (bytes.empty())
        {
            std::error_code ec;
            const bool emptyFile = std::filesystem::file_size(metaPath, ec) == 0 && !ec;
            content.state = emptyFile ? MetaFileState::Damaged : MetaFileState::InUse;
            content.problem = emptyFile ? "it is empty" : "it cannot be read";
            return content;
        }

        try
        {
            const json j = json::parse(bytes.begin(), bytes.end());
            if (!j.is_object())
                throw std::runtime_error("it holds no JSON object");

            const bool hasGuid = AssetGUID::fromString(j.value("guid", "")).isValid();
            content.state = hasGuid ? MetaFileState::Readable : MetaFileState::NoGuid;
            content.metadata = parseMetadata(j, metaPath);
        }
        catch (const std::exception& e)
        {
            // Without a GUID there is nothing to lose, so the rest of the file does not matter.
            if (content.state == MetaFileState::NoGuid)
                return content;
            content.state = MetaFileState::Damaged;
            content.guidInText =
                findGuidInText(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
            content.problem = e.what();
        }
        return content;
    }

    std::optional<AssetMetadata> AssetMetadataSerializer::load(const std::filesystem::path& metaPath)
    {
        MetaFileContent content = read(metaPath);
        switch (content.state)
        {
        case MetaFileState::Missing:
            return std::nullopt;
        case MetaFileState::Readable:
            return std::move(content.metadata);
        case MetaFileState::NoGuid:
            vfLogWarning("Invalid GUID in meta file: {}", metaPath.string());
            return std::nullopt;
        case MetaFileState::Damaged:
        case MetaFileState::InUse:
            break;
        }
        vfLogError("Failed to load meta file {}: {}", metaPath.string(), content.problem);
        return std::nullopt;
    }

    bool AssetMetadataSerializer::mayCreate(const std::filesystem::path& metaPath)
    {
        const MetaFileState state = read(metaPath).state;
        if (state == MetaFileState::Missing || state == MetaFileState::NoGuid)
            return true;

        vfLogWarning("Leaving unreadable meta file untouched: {}", metaPath.string());
        return false;
    }

    std::filesystem::path AssetMetadataSerializer::getMetaPath(const std::filesystem::path& assetPath)
    {
        auto path = assetPath;
        path += ".vfmeta";
        return path;
    }

    std::string AssetMetadataSerializer::assetTypeToString(resource::AssetType type)
    {
        return resource::assetTypeName(type);
    }

    resource::AssetType AssetMetadataSerializer::stringToAssetType(const std::string& str)
    {
        for (uint8_t i = 0; i < static_cast<uint8_t>(resource::AssetType::COUNT); ++i)
        {
            auto type = static_cast<resource::AssetType>(i);
            if (str == resource::assetTypeName(type)) return type;
        }
        return resource::AssetType::COUNT;
    }
}
