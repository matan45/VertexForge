#pragma once
#define GLM_ENABLE_EXPERIMENTAL
#include <glm/glm.hpp>
#include <glm/gtx/matrix_decompose.hpp>
#include <glm/gtx/euler_angles.hpp>
#include <cmath>

namespace math
{
    // Shared NaN/Inf guards. Transform decomposition and gizmo math can produce
    // non-finite components on degenerate input; these are the single source of
    // truth used by the viewport gizmo, prefab rig, and transform service.
    inline bool isFinite(const glm::vec3& v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    inline bool isFinite(const glm::mat4& m)
    {
        for (int c = 0; c < 4; ++c)
        {
            for (int r = 0; r < 4; ++r)
            {
                if (!std::isfinite(m[c][r])) return false;
            }
        }
        return true;
    }

    struct DecomposedTransform
    {
        glm::vec3 position{0.0f};
        glm::vec3 rotation{0.0f};  // Euler angles in degrees (XYZ order)
        glm::vec3 scale{1.0f};
    };

    // Decompose a transformation matrix into position, rotation (Euler degrees), and scale
    // Rotation uses XYZ order to match TransformComponent::getMatrix()
    inline DecomposedTransform decomposeMatrix(const glm::mat4& matrix)
    {
        DecomposedTransform result;
        result.position = glm::vec3(matrix[3]);

        // glm::decompose refuses a determinant under epsilon, which a uniform scale of 0.004 already gives, so it gets
        // axes of unit length.
        glm::mat4 unitAxes = matrix;
        glm::vec3 lengths;
        for (int i = 0; i < 3; ++i)
        {
            lengths[i] = glm::length(glm::vec3(matrix[i]));
            if (lengths[i] > 0.0f)
                unitAxes[i] /= lengths[i];
        }

        glm::quat rotationQuat;
        glm::vec3 translation;
        glm::vec3 skew;
        glm::vec4 perspective;
        if (!glm::decompose(unitAxes, result.scale, rotationQuat, translation, skew, perspective))
        {
            // An axis has collapsed, so there is no rotation to read.
            result.scale = lengths;
            return result;
        }
        result.scale *= lengths;

        // Extract Euler angles in XYZ order (matching compose order)
        // Build rotation matrix from quaternion and extract XYZ angles
        glm::mat4 rotationMatrix = glm::mat4_cast(rotationQuat);
        float x, y, z;
        glm::extractEulerAngleXYZ(rotationMatrix, x, y, z);
        result.rotation = glm::degrees(glm::vec3(x, y, z));

        return result;
    }

    // Compose a transformation matrix from position, rotation (Euler degrees), and scale
    inline glm::mat4 composeMatrix(const glm::vec3& position, const glm::vec3& rotation, const glm::vec3& scale)
    {
        glm::mat4 transform = glm::mat4(1.0f);
        transform = glm::translate(transform, position);
        transform = glm::rotate(transform, glm::radians(rotation.x), glm::vec3(1, 0, 0));
        transform = glm::rotate(transform, glm::radians(rotation.y), glm::vec3(0, 1, 0));
        transform = glm::rotate(transform, glm::radians(rotation.z), glm::vec3(0, 0, 1));
        transform = glm::scale(transform, scale);
        return transform;
    }

    // VK-1890: the rotation of TransformComponent::getMatrix (Rx * Ry * Rz). Never glm::quat(vec3)
    // or glm::eulerAngles for an entity's rotation: they use Rz * Ry * Rx.
    inline glm::quat quatFromEulerDegrees(const glm::vec3& eulerDegrees)
    {
        const glm::vec3 radians = glm::radians(eulerDegrees);
        return glm::angleAxis(radians.x, glm::vec3(1.0f, 0.0f, 0.0f))
             * glm::angleAxis(radians.y, glm::vec3(0.0f, 1.0f, 0.0f))
             * glm::angleAxis(radians.z, glm::vec3(0.0f, 0.0f, 1.0f));
    }

    // VK-1890: the inverse, each angle in (-180, 180]. Two triples give the same rotation; the one
    // nearer to previousDegrees is returned, so a body turning past yaw 90 keeps x and z.
    inline glm::vec3 eulerDegreesFromQuat(const glm::quat& rotation, const glm::vec3& previousDegrees)
    {
        const auto wrapAngle = [](float degrees) { return degrees - 360.0f * std::ceil((degrees - 180.0f) / 360.0f); };
        const auto wrapAngles = [&](const glm::vec3& v) { return glm::vec3(wrapAngle(v.x), wrapAngle(v.y), wrapAngle(v.z)); };

        const glm::mat3 m = glm::mat3_cast(glm::normalize(rotation));
        const float cosY = std::hypot(m[0][0], m[1][0]);
        const float y = std::atan2(m[2][0], cosY);

        // At y = +-90 x and z turn about the same axis: x keeps its previous value. z is solved for the x chosen, so
        // the noise x has near there cancels out.
        constexpr float minCosY = 1e-4f;
        const float x = cosY < minCosY ? glm::radians(previousDegrees.x) : std::atan2(-m[2][1], m[2][2]);
        const float sinX = std::sin(x);
        const float cosX = std::cos(x);
        const float z = std::atan2(cosX * m[0][1] + sinX * m[0][2], cosX * m[1][1] + sinX * m[1][2]);

        const glm::vec3 angles = glm::degrees(glm::vec3(x, y, z));
        const glm::vec3 direct = wrapAngles(angles);
        const glm::vec3 flipped = wrapAngles(glm::vec3(angles.x + 180.0f, 180.0f - angles.y, angles.z + 180.0f));

        const auto distance = [&](const glm::vec3& v)
        {
            const glm::vec3 delta = glm::abs(wrapAngles(v - previousDegrees));
            return delta.x + delta.y + delta.z;
        };
        return distance(flipped) < distance(direct) ? flipped : direct;
    }

    // VK-1890: decomposes a matrix that was composed from `previous` and then edited (the viewport gizmo). Unlike
    // glm::decompose it accepts any scale that is not 0 and keeps each scale's sign, which a matrix does not tell.
    inline DecomposedTransform decomposeEditedMatrix(const glm::mat4& matrix, const DecomposedTransform& previous)
    {
        DecomposedTransform result;
        result.position = glm::vec3(matrix[3]);

        glm::mat3 axes(1.0f);
        for (int i = 0; i < 3; ++i)
        {
            const glm::vec3 axis = glm::vec3(matrix[i]);
            result.scale[i] = std::copysign(glm::length(axis), previous.scale[i]);
            axes[i] = axis / result.scale[i];
        }
        result.rotation = eulerDegreesFromQuat(glm::quat_cast(axes), previous.rotation);
        return result;
    }

    // The rotation (Euler degrees) of an entity standing on a surface: turned by yawDegrees about its own up axis, which
    // is then tipped onto `normal` (unit length).
    inline glm::vec3 eulerDegreesOnSurface(const glm::vec3& normal, float yawDegrees)
    {
        const glm::vec3 yaw(0.0f, yawDegrees, 0.0f);
        const glm::quat tilt(glm::vec3(0.0f, 1.0f, 0.0f), normal); // the shortest turn from up to the normal
        return eulerDegreesFromQuat(tilt * quatFromEulerDegrees(yaw), yaw);
    }

    // The unit direction an entity is drawn to point: its local -Z (as cameras and lights) turned by its world matrix.
    // World -Z when the matrix has collapsed that axis.
    inline glm::vec3 forwardFromWorldMatrix(const glm::mat4& worldMatrix)
    {
        const glm::vec3 forward = -glm::vec3(worldMatrix[2]);
        const float length = glm::length(forward);
        return length > 1e-8f ? forward / length : glm::vec3(0.0f, 0.0f, -1.0f);
    }

    // Unit forward vector (-Z) of a CAMERA's own Euler rotation in DEGREES (x = pitch, y = yaw), which turns by yaw
    // first (VK-1350). An entity turns in another order: its direction is forwardFromWorldMatrix.
    inline glm::vec3 forwardFromEulerDegrees(const glm::vec3& eulerDegrees)
    {
        const float yawRad = glm::radians(eulerDegrees.y);
        const float pitchRad = glm::radians(eulerDegrees.x);
        glm::vec3 forward;
        forward.x = -std::sin(yawRad) * std::cos(pitchRad);
        forward.y = std::sin(pitchRad);
        forward.z = -std::cos(yawRad) * std::cos(pitchRad);
        return glm::normalize(forward);
    }

    // Dirty-check predicate: true when b has moved from a by more than eps.
    // Squared-distance compare (no sqrt); reused for both position and direction deltas.
    inline bool positionMovedBeyond(const glm::vec3& a, const glm::vec3& b, float eps)
    {
        const glm::vec3 d = b - a;
        return glm::dot(d, d) > eps * eps;
    }

    // VK-1506 doppler: per-frame velocity from a finite position difference.
    // Returns zero for dt <= 0 (paused frame / first sample) and when the implied
    // speed exceeds maxSpeed (teleport guard — a warp must not chirp). Squared
    // compare avoids the sqrt. maxSpeed is expected to be > 0.
    inline glm::vec3 computeClampedVelocity(const glm::vec3& prev, const glm::vec3& curr,
                                            float dt, float maxSpeed)
    {
        if (dt <= 0.0f) return glm::vec3(0.0f);
        const glm::vec3 v = (curr - prev) / dt;
        if (glm::dot(v, v) > maxSpeed * maxSpeed) return glm::vec3(0.0f);
        return v;
    }

    // VK-1511: polar offset of an audition source relative to a listener, expressed
    // in the listener's own basis. Returns the WORLD vector to ADD to the listener
    // position. Engine convention (right-handed, -Z forward, +Y up):
    //   azimuth     0deg -> +forward  (in front)
    //   azimuth   +90deg -> +right    (right = normalize(cross(forward, up)))
    //   elevation +90deg -> +up
    // The passed-in up is re-orthogonalized (Gram-Schmidt), so a listener up that is
    // not exactly perpendicular to forward still yields an orthonormal basis. A
    // degenerate forward, or an up parallel to forward, falls back to a world
    // reference axis so the result is always finite (no NaN).
    inline glm::vec3 polarOffsetInBasis(const glm::vec3& forwardIn, const glm::vec3& upIn,
                                        float distance, float azimuthDeg, float elevationDeg)
    {
        // Normalize forward; fall back to engine -Z if degenerate.
        glm::vec3 forward = forwardIn;
        const float fLen = glm::length(forward);
        forward = (fLen > 1e-6f) ? forward / fLen : glm::vec3(0.0f, 0.0f, -1.0f);

        // right = forward x up. If up is parallel to forward the cross collapses;
        // pick a reference axis that isn't parallel to forward and rebuild.
        glm::vec3 right = glm::cross(forward, upIn);
        if (glm::dot(right, right) < 1e-12f)
        {
            const glm::vec3 ref = (std::abs(forward.y) < 0.99f)
                ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(1.0f, 0.0f, 0.0f);
            right = glm::cross(forward, ref);
        }
        right = glm::normalize(right);

        const glm::vec3 up = glm::normalize(glm::cross(right, forward));  // re-orthogonalized

        const float az = glm::radians(azimuthDeg);
        const float el = glm::radians(elevationDeg);
        const glm::vec3 dir = std::cos(el) * (std::cos(az) * forward + std::sin(az) * right)
                            + std::sin(el) * up;
        return distance * dir;
    }
}
