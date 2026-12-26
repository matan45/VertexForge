#include "FractureInfo.hpp"

#include "AssetMetadataSerializer.hpp"

namespace asset
{
    std::optional<uint32_t> fracturePieceCount(const std::string& meshPath)
    {
        if (meshPath.empty())
            return std::nullopt;

        const auto metadata = AssetMetadataSerializer::load(AssetMetadataSerializer::getMetaPath(meshPath));
        if (!metadata || !metadata->fractureData)
            return std::nullopt;
        return metadata->fractureData->fragmentCount;
    }
}
