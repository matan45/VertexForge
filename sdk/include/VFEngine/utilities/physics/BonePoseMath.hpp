#pragma once
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cstddef>
#include <vector>

// Jolt-free bone placement (VK-1851), on the Utilities "physics" surface so the Tests project can cover it (see
// RagdollSafety.hpp).
namespace physics
{
    // The world transform of every bone of a character drawn with `palette`. The palette holds skinning matrices (they
    // take a bind-pose vertex to the drawn pose, both in mesh space), so a bone is drawn at palette * bind pose. A bone
    // the palette does not cover stays in its bind pose, which is what the renderer shows without a palette.
    inline std::vector<glm::mat4> boneWorldTransforms(const std::vector<glm::mat4>& palette,
                                                      const std::vector<glm::mat4>& bindPoses,
                                                      const glm::mat4& entityWorld)
    {
        std::vector<glm::mat4> result;
        result.reserve(bindPoses.size());
        for (std::size_t i = 0; i < bindPoses.size(); ++i)
            result.push_back(i < palette.size() ? entityWorld * palette[i] * bindPoses[i] : entityWorld * bindPoses[i]);
        return result;
    }

    // The rotation of a transform that may also scale or mirror (glm::quat_cast needs an orthonormal matrix).
    // Identity when an axis has collapsed.
    inline glm::quat rotationWithoutScale(const glm::mat4& transform)
    {
        glm::mat3 axes(transform);
        for (int axis = 0; axis < 3; ++axis)
        {
            const float length = glm::length(axes[axis]);
            if (!(length > 1e-8f))
                return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
            axes[axis] /= length;
        }
        if (glm::determinant(axes) < 0.0f)
            axes[0] = -axes[0];
        return glm::normalize(glm::quat_cast(axes));
    }
}
