#pragma once
#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/Body.h>
#include <Jolt/Physics/Body/BodyFilter.h>
#include <cstdint>

// VK-1851: a character's bone bodies follow its drawn pose, so they lie inside its own gameplay collider. Every body
// carries its entity id as user data, and only bone bodies (kinematic bones, ragdoll parts) have a collision-group
// filter.
namespace core::physics
{
    inline bool isBoneBody(const JPH::Body& body)
    {
        return body.GetCollisionGroup().GetGroupFilter() != nullptr;
    }

    // A bone body against another body of its own entity. Two bones are left to their collision group. Static bodies
    // never count: some (vegetation, caves) carry no entity, which reads as entity 0, and a character's own collider is
    // disabled while it ragdolls, the only time a static one could touch its bones.
    inline bool isBoneAgainstOwnCollider(const JPH::Body& a, const JPH::Body& b)
    {
        return a.GetUserData() == b.GetUserData() && isBoneBody(a) != isBoneBody(b) && !a.IsStatic() && !b.IsStatic();
    }

    // For a character controller, which has no body of its own: ignores its entity's bone bodies.
    class IgnoreOwnBonesFilter final : public JPH::BodyFilter
    {
    public:
        explicit IgnoreOwnBonesFilter(uint64_t entityId) : entityId(entityId) {}

        bool ShouldCollideLocked(const JPH::Body& body) const override
        {
            return body.GetUserData() != entityId || !isBoneBody(body);
        }

    private:
        uint64_t entityId;
    };
}
