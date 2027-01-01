#pragma once

#include "WorldExport.hpp"
#include "HLODTypes.hpp"
#include "HLODSerialization.hpp"
#include "HLODSource.hpp"
#include "../resource/Types.hpp"
#include <string>
#include <vector>
#include <unordered_map>

namespace world
{
    enum class HLODBakeResult : uint8_t
    {
        Baked,
        Empty,  // the sectors have nothing to draw, and no file was written
        Failed
    };

#pragma warning(push)
#pragma warning(disable: 4251)
    class VF_WORLD_API HLODGenerator
    {
    public:
        // Merges everything that the cell's sectors draw into one .vfHLOD. A sector that cannot be read fails the cell.
        // Materials are stored relative to `projectRoot`. Runs on any thread and never throws.
        HLODBakeResult generateForCell(const HLODCellCoord& cellCoord,
                                       const std::vector<std::string>& sectorFilePaths,
                                       const std::string& projectRoot,
                                       const HLODTierConfig& tierConfig,
                                       const std::string& outputFilePath);

    private:
        struct MergedSubmesh
        {
            std::string materialPath;
            std::vector<resource::Vertex> vertices;
            std::vector<uint32_t> indices;
        };

        HLODBakeResult bakeCell(const HLODCellCoord& cellCoord,
                                const std::vector<std::string>& sectorFilePaths,
                                const std::string& projectRoot,
                                const HLODTierConfig& tierConfig,
                                const std::string& outputFilePath);

        // Adds the LOD0 geometry of one mesh in world space. `materialGroups` is keyed by the material's GUID.
        void mergeSource(const HLODSourceMesh& source,
                         const std::string& projectRoot,
                         std::unordered_map<std::string, MergedSubmesh>& materialGroups);

        // Simplify a merged submesh to target ratio
        void simplifySubmesh(std::vector<resource::Vertex>& vertices,
                             std::vector<uint32_t>& indices,
                             float targetRatio);

        // Build the final HLOD file data from material groups
        bool buildHLODFileData(const HLODCellCoord& cellCoord,
                               const HLODTierConfig& tierConfig,
                               std::unordered_map<std::string, MergedSubmesh>& materialGroups,
                               HLODFileData& outData);
    };
#pragma warning(pop)

} // namespace world
