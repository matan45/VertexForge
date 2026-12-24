#pragma once

#include "animator/IKTypes.hpp"
#include "../ImportExport.hpp"
#include <fstream>
#include <string>
#include <vector>

namespace types
{
    class VF_IMPORT_API MeshIKChainWriter
    {
    public:
        static bool saveIKChainsToMesh(const std::string& meshPath,
                                        const std::vector<animator::ik::IKChainConfig>& chains);

        // The chain block alone, at the stream's position: it follows the sockets of a skinned mesh.
        static void writeChainBlock(std::ofstream& file, const std::vector<animator::ik::IKChainConfig>& chains);

    private:
        static std::streampos findIKChainOffset(const std::string& meshPath);
        static bool readFilePrefix(const std::string& meshPath, std::streampos offset,
                                   std::vector<char>& outData);
        static bool writeIKChainFile(const std::string& meshPath, const std::vector<char>& prefixData,
                                     const std::vector<animator::ik::IKChainConfig>& chains);
    };
}
