#pragma once

#include "Mesh.hpp"
#include "animator/IKTypes.hpp"
#include "animator/SocketTypes.hpp"
#include "resource/Types.hpp"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace types
{
    // Takes over what the editor stored in the file a reimport replaces, and logs what is lost.
    void keepAuthoredData(const std::filesystem::path& meshPath, ExtractedSkeleton& skeleton);

    // Sockets and IK chains are authored in the editor but live in the .vfMesh, so a reimport hands them from the
    // file it replaces (`old`) to the skeleton it is about to write. Bones are matched by name. A socket or chain
    // whose bone is gone stays in the file: it works again once the bone is back or another one is picked. Returns
    // one line for everything the user must be told; an empty `old` (a first import) leaves the skeleton bare.
    inline std::vector<std::string> carryOverAuthoredData(resource::SkeletonData old, ExtractedSkeleton& skeleton)
    {
        std::vector<std::string> problems;

        for (const animator::SocketDefinition& socket : old.sockets)
        {
            // No bone name = a socket of the mesh itself (VK-1427).
            if (!socket.targetBoneName.empty() && !skeleton.boneNameToIndex.contains(socket.targetBoneName))
            {
                problems.push_back("socket '" + socket.name + "' follows no bone any more: the new mesh has no bone '" +
                                   socket.targetBoneName + "'");
            }
        }
        skeleton.sockets = std::move(old.sockets);

        skeleton.ikChains.clear();
        for (animator::ik::IKChainConfig& chain : old.ikChains)
        {
            if (!skeleton.hasSkinning)
            {
                problems.push_back("IK chain '" + chain.chainName + "' is lost: the new mesh has no skeleton");
                continue;
            }

            std::string missing;
            const auto check = [&](const std::string& bone)
            {
                if (!skeleton.boneNameToIndex.contains(bone))
                    missing += (missing.empty() ? "'" : ", '") + bone + "'";
            };
            for (const std::string& bone : chain.chainBoneNames)
                check(bone);
            // The tip is usually the last bone of the chain too.
            if (chain.chainBoneNames.empty() || chain.chainBoneNames.back() != chain.tipBoneName)
                check(chain.tipBoneName);
            if (!missing.empty())
            {
                problems.push_back("IK chain '" + chain.chainName + "' does nothing now: the new mesh has no bone " +
                                   missing);
            }

            skeleton.ikChains.push_back(std::move(chain));
        }
        return problems;
    }
}
