// Transform - Object wrapper over an entity's transform (VK-1458 OOP layer).
//
// Method-based by design (mType has no property getters — a `.position`
// field would be a stale snapshot). Names are explicit about LOCAL vs WORLD:
// the engine's cheap transform natives are local-space, and for parented
// entities the two differ, so there is deliberately no bare `position()`.
//
// Conventions (match the engine): Euler angles in DEGREES, applied as
// Rx * Ry * Rz, +Z is forward, yaw is rotation.y (see BehaviorTreeAdapter's
// forward derivation).
//
// Usage:
//   Transform t = this.transform();
//   t.translate(t.forward().multiply(speed * dt));
//   t.lookAt(target.transform().worldPosition());

import * from "../../math/Vec3f.mt";
import * from "../../math/Quaternion.mt";
import * from "../Entity.mt";

public class Transform {
    public final int entityId;

    public constructor(int entityId) {
        this.entityId = entityId;
    }

    // ============================================
    // Local space (the entity's own TransformComponent)
    // ============================================

    public function localPosition(): Vec3f {
        return Entity::getPosition(this.entityId);
    }

    public function setLocalPosition(Vec3f position): void {
        Entity::setPosition(this.entityId, position);
    }

    // Euler angles in degrees
    public function localEulerAngles(): Vec3f {
        return Entity::getRotation(this.entityId);
    }

    public function setLocalEulerAngles(Vec3f eulerDegrees): void {
        Entity::setRotation(this.entityId, eulerDegrees);
    }

    public function localRotation(): Quaternion {
        return Transform::quaternionFromEulerDegrees(this.localEulerAngles());
    }

    public function setLocalRotation(Quaternion rotation): void {
        this.setLocalEulerAngles(Transform::eulerDegreesFromQuaternion(rotation));
    }

    public function localScale(): Vec3f {
        return Entity::getScale(this.entityId);
    }

    public function setLocalScale(Vec3f scale): void {
        Entity::setScale(this.entityId, scale);
    }

    public function setUniformScale(float scale): void {
        Entity::setUniformScale(this.entityId, scale);
    }

    // ============================================
    // Deltas
    // ============================================

    // Move by a local-space offset
    public function translate(Vec3f delta): void {
        this.setLocalPosition(this.localPosition().add(delta));
    }

    // Rotate by additional Euler degrees
    public function rotate(Vec3f eulerDeltaDegrees): void {
        this.setLocalEulerAngles(this.localEulerAngles().add(eulerDeltaDegrees));
    }

    // ============================================
    // World space (scene-graph resolved; equals local when unparented)
    // ============================================

    public function worldPosition(): Vec3f {
        return Entity::getWorldPosition(this.entityId);
    }

    // Euler angles in degrees, decomposed from the world matrix
    public function worldEulerAngles(): Vec3f {
        return Entity::getWorldRotation(this.entityId);
    }

    public function worldRotation(): Quaternion {
        return Transform::quaternionFromEulerDegrees(this.worldEulerAngles());
    }

    // ============================================
    // Directions (world space, +Z forward convention)
    // ============================================

    public function forward(): Vec3f {
        return this.worldRotation().rotate(Vec3f::unitZ());
    }

    public function right(): Vec3f {
        return this.worldRotation().rotate(Vec3f::unitX());
    }

    public function up(): Vec3f {
        return this.worldRotation().rotate(Vec3f::unitY());
    }

    // Face a world-space point. Writes LOCAL rotation, so this is exact for
    // unparented entities and an approximation under a rotated parent (no
    // set-world-rotation native yet).
    public function lookAt(Vec3f worldTarget): void {
        Vec3f toTarget = worldTarget.subtract(this.worldPosition());
        if (toTarget.lengthSquared() < 0.000001) {
            return;
        }
        Quaternion q = Quaternion::lookRotation(toTarget, Vec3f::unitY());
        this.setLocalRotation(q);
    }

    // ============================================
    // Hierarchy
    // ============================================

    public function parent(): Transform? {
        int parentId = Entity::getParent(this.entityId);
        if (parentId < 0) {
            return null;
        }
        return new Transform(parentId);
    }

    // ============================================
    // Conversion helpers
    // ============================================

    private static final float DEG_TO_RAD = 0.017453292519943295;
    private static final float RAD_TO_DEG = 57.29577951308232;

    // VK-1890: an entity's rotation is Rx * Ry * Rz. Quaternion::fromEulerAngles
    // and toEulerAngles use ZYX, which turns the mesh another way.
    public static function quaternionFromEulerDegrees(Vec3f eulerDegrees): Quaternion {
        Quaternion qx = Quaternion::fromAxisAngle(Vec3f::unitX(), eulerDegrees.x * Transform::DEG_TO_RAD);
        Quaternion qy = Quaternion::fromAxisAngle(Vec3f::unitY(), eulerDegrees.y * Transform::DEG_TO_RAD);
        Quaternion qz = Quaternion::fromAxisAngle(Vec3f::unitZ(), eulerDegrees.z * Transform::DEG_TO_RAD);
        return qx.multiply(qy).multiply(qz);
    }

    public static function eulerDegreesFromQuaternion(Quaternion rotation): Vec3f {
        Quaternion q = rotation.normalize();
        float m00 = 1.0 - 2.0 * (q.y * q.y + q.z * q.z);
        float m01 = 2.0 * (q.x * q.y - q.w * q.z);
        float m02 = 2.0 * (q.x * q.z + q.w * q.y);
        float m11 = 1.0 - 2.0 * (q.x * q.x + q.z * q.z);
        float m12 = 2.0 * (q.y * q.z - q.w * q.x);
        float m21 = 2.0 * (q.y * q.z + q.w * q.x);
        float m22 = 1.0 - 2.0 * (q.x * q.x + q.y * q.y);

        float cosY = sqrt(m00 * m00 + m01 * m01);
        float y = atan2(m02, cosY);
        float x = 0.0;
        float z = 0.0;
        if (cosY < 0.0001) {
            // Yaw +-90: only x and z together are defined, so z stays 0
            x = atan2(m21, m11);
        } else {
            x = atan2(-m12, m22);
            z = atan2(-m01, m00);
        }

        Vec3f angles = new Vec3f(
            x * Transform::RAD_TO_DEG,
            y * Transform::RAD_TO_DEG,
            z * Transform::RAD_TO_DEG);

        // Two triples give the same rotation and their sizes add up to 540. The
        // smaller one is returned: a yaw of 120 is (0, 120, 0), not
        // (180, 60, 180), so rotate() can add to a single angle.
        Vec3f sizes = angles.abs();
        if (sizes.x + sizes.y + sizes.z <= 270.0) {
            return angles;
        }
        float yaw = 180.0 - angles.y;
        if (angles.y < 0.0) { yaw = -180.0 - angles.y; }
        return new Vec3f(Transform::oppositeAngle(angles.x), yaw, Transform::oppositeAngle(angles.z));
    }

    // The angle half a turn away, within -180 to 180
    private static function oppositeAngle(float angle): float {
        if (angle > 0.0) { return angle - 180.0; }
        return angle + 180.0;
    }
}
