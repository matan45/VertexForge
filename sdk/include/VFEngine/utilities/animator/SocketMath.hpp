#pragma once
#include "SocketTypes.hpp"
#include "../physics/BonePoseMath.hpp"
#include <cstddef>
#include <vector>

// The one formula that places a socket on a bone (VK-1893). The game, the prefab rig preview and the animation preview
// each had a copy that dropped the bone's rotation, so a weapon kept pointing the same way while the hand turned.
namespace animator
{
    // The mesh-space transform of a socket on a bone, from the bone's own mesh-space transform. The offset turns with
    // the bone, but the bone's scale is left out: a bind pose may hold the import scale, and the offset is authored in
    // mesh units.
    inline glm::mat4 socketOnBone(const glm::mat4& boneModel, const SocketDefinition& socket)
    {
        return ::physics::withoutScale(boneModel) * socket.getLocalOffsetMatrix();
    }

    // The same from a skinning palette, whose bones are drawn at palette * bind pose. A bone the palette does not cover
    // is in its bind pose, so an empty palette places the socket on the unanimated mesh. A socket without a bone keeps
    // its offset from the mesh origin, as on a static mesh; an index the skeleton does not have gives identity.
    inline glm::mat4 skinnedSocketModelTransform(const std::vector<glm::mat4>& palette,
                                                 const std::vector<glm::mat4>& bindPoses,
                                                 const SocketDefinition& socket)
    {
        if (socket.boneIndex < 0)
            return socket.getLocalOffsetMatrix();

        const auto bone = static_cast<std::size_t>(socket.boneIndex);
        if (bone >= bindPoses.size())
            return glm::mat4(1.0f);

        return socketOnBone(bone < palette.size() ? palette[bone] * bindPoses[bone] : bindPoses[bone], socket);
    }
}
