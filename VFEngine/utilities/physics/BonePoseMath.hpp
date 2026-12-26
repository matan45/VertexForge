#pragma once
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cmath>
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

    // The transform a rigid body can take: the same position and rotation, no scale (VK-1876).
    inline glm::mat4 withoutScale(const glm::mat4& transform)
    {
        glm::mat4 rigid = glm::mat4_cast(rotationWithoutScale(transform));
        rigid[3] = glm::vec4(glm::vec3(transform[3]), 1.0f);
        return rigid;
    }

    // The palette that draws a character at its ragdoll bodies: the inverse of boneWorldTransforms() + withoutScale().
    // bodyWorlds[p] is the world transform of physics bone p, which stands for animation bone physicsToAnim[p].
    // - A bone with a body is drawn at the body. The scale the body cannot hold comes back from the bind pose.
    // - A bone without one keeps its animated offset from its nearest ancestor with a body (VK-1876: it used to stay at
    //   the animated pose, so fingers and toes stood where the character fell from).
    // - Without such an ancestor it keeps its animated pose, or the bind pose when animatedPalette does not cover it.
    // Bones are ordered parent before child.
    inline std::vector<glm::mat4> ragdollPalette(const std::vector<glm::mat4>& bodyWorlds,
                                                 const std::vector<int>& physicsToAnim,
                                                 const std::vector<int>& parentIndices,
                                                 const std::vector<glm::mat4>& bindPoses,
                                                 const std::vector<glm::mat4>& inverseBindPoses,
                                                 const std::vector<glm::mat4>& animatedPalette,
                                                 const glm::mat4& entityWorld)
    {
        const auto invertible = [](const glm::mat4& m) { return std::abs(glm::determinant(m)) > 1e-20f; };
        const auto animated = [&](std::size_t bone)
        { return bone < animatedPalette.size() ? animatedPalette[bone] : glm::mat4(1.0f); };

        const std::size_t boneCount = parentIndices.size();
        std::vector<glm::mat4> palette(boneCount);
        for (std::size_t i = 0; i < boneCount; ++i)
            palette[i] = animated(i);
        if (!invertible(entityWorld))
            return palette; // scaled to nothing: no mesh space to bring the bodies back into

        std::vector<int> bodyOf(boneCount, -1);
        for (std::size_t p = 0; p < physicsToAnim.size() && p < bodyWorlds.size(); ++p)
        {
            const int bone = physicsToAnim[p];
            if (bone >= 0 && static_cast<std::size_t>(bone) < boneCount &&
                static_cast<std::size_t>(bone) < bindPoses.size() && static_cast<std::size_t>(bone) < inverseBindPoses.size())
                bodyOf[bone] = static_cast<int>(p);
        }

        const glm::mat4 worldToMesh = glm::inverse(entityWorld);
        std::vector<int> followed(boneCount, -1); // the bone itself, or its nearest ancestor, with a body
        for (std::size_t i = 0; i < boneCount; ++i)
        {
            if (bodyOf[i] >= 0)
            {
                const glm::mat4 bindWorld = entityWorld * bindPoses[i];
                const glm::mat4 scaleOfBone = glm::inverse(withoutScale(bindWorld)) * bindWorld;
                palette[i] = worldToMesh * bodyWorlds[bodyOf[i]] * scaleOfBone * inverseBindPoses[i];
                followed[i] = static_cast<int>(i);
                continue;
            }

            const int parent = parentIndices[i];
            if (parent < 0 || static_cast<std::size_t>(parent) >= i || followed[parent] < 0)
                continue;
            followed[i] = followed[parent];
            const std::size_t ancestor = static_cast<std::size_t>(followed[i]);
            const glm::mat4 ancestorAnimated = animated(ancestor);
            palette[i] = invertible(ancestorAnimated) ? palette[ancestor] * glm::inverse(ancestorAnimated) * animated(i)
                                                      : palette[ancestor];
        }
        return palette;
    }
}
