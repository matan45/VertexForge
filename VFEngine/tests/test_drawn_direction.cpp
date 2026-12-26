#include <doctest.h>

#include "impl/volumetric/VolumetricAgentManager.hpp"
#include "providers/volumetric/IVolumetricNavProvider.hpp"
#include "events/EventDispatcher.hpp"
#include "data/EntityConversion.hpp"
#include "components/Components.hpp"
#include "math/TransformUtils.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cctype>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// Where an entity stands and points is what its WORLD matrix says. The gizmo, the VFX colliders, the audio cones, the
// streaming camera, the flying agents and the mesh brush each worked it out from the local transform or from single
// Euler angles, which is right only for an unparented entity turned about one axis.

namespace
{
    namespace fs = std::filesystem;
    namespace vol = volumetric;

    glm::mat4 rotated(const glm::vec3& eulerDegrees)
    {
        return math::composeMatrix(glm::vec3(0.0f), eulerDegrees, glm::vec3(1.0f));
    }

    // The direction the mesh's own axis is drawn in.
    glm::vec3 drawnAxis(const glm::vec3& eulerDegrees, const glm::vec3& axis)
    {
        return glm::vec3(rotated(eulerDegrees) * glm::vec4(axis, 0.0f));
    }

    float largestDifference(const glm::mat4& a, const glm::mat4& b)
    {
        float largest = 0.0f;
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
                largest = std::fmax(largest, std::abs(a[column][row] - b[column][row]));
        return largest;
    }

    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    bool contains(const std::string& code, const std::string& needle)
    {
        return code.find(needle) != std::string::npos;
    }

    // One volume in which every path is a straight line.
    struct StraightLineProvider : services::IVolumetricNavProvider
    {
        std::shared_ptr<const vol::VoxelGrid> grid = std::make_shared<const vol::VoxelGrid>();

        void setVolume(uint64_t, std::shared_ptr<const vol::VoxelGrid>) override {}
        void removeVolume(uint64_t) override {}
        void clearVolumes() override {}
        std::shared_ptr<const vol::VoxelGrid> getVolume(uint64_t) const override { return grid; }
        std::vector<uint64_t> getVolumeIds() const override { return {1}; }
        uint64_t volumeAt(const glm::vec3&) const override { return 1; }
        vol::VolumePathResult findPath3D(const vol::PathRequest& request) const override
        {
            vol::VolumePathResult result;
            result.status = vol::VolumePathStatus::Found;
            result.waypoints = {request.start, request.end};
            result.volumeId = 1;
            return result;
        }
        vol::VolumetricNavWorld::PointQuery queryPoint(const glm::vec3&, float) const override { return {}; }
    };

    // The rotation of an alignPitch agent after `steps` updates of 0.05 s on its way from the origin to `goal`.
    glm::vec3 rotationInFlight(const glm::vec3& startRotation, const glm::vec3& goal, float turnSpeed, int steps,
                               const glm::vec3& parentRotation = glm::vec3(0.0f))
    {
        events::EventDispatcher::instance().clear();
        scene::EntityRegistry::init();
        auto& registry = scene::EntityRegistry::getRegistry();

        scene::Entity carrier("Carrier");
        carrier.getComponent<components::TransformComponent>().rotation = parentRotation;
        scene::Entity flyer("Flyer");
        registry.emplace_or_replace<components::ParentComponent>(flyer.getHandle()).parent = carrier.getHandle();
        flyer.getComponent<components::TransformComponent>().rotation = startRotation;
        auto& agent = registry.emplace_or_replace<components::VolumetricAgentComponent>(flyer.getHandle());
        agent.alignPitch = true;
        agent.turnSpeed = turnSpeed;

        glm::vec3 rotation(0.0f);
        {
            StraightLineProvider provider;
            services::VolumetricAgentManager manager(&provider);
            CHECK(manager.setDestination(services::internal::toHandle(flyer.getHandle()), goal));
            for (int i = 0; i < steps; ++i)
                manager.update(0.05f);
            rotation = registry.get<components::TransformComponent>(flyer.getHandle()).rotation;
        }
        registry.destroy(flyer.getHandle());
        registry.destroy(carrier.getHandle());
        events::EventDispatcher::instance().clear();
        return rotation;
    }
}

TEST_SUITE("DrawnDirection")
{
    TEST_CASE("an entity points along the -Z axis it is drawn with")
    {
        // Turned about two axes: the yaw/pitch formula, which is a camera's, points it up.
        const glm::vec3 twoAxes(90.0f, 90.0f, 0.0f);
        CHECK(glm::distance(math::forwardFromWorldMatrix(rotated(twoAxes)), glm::vec3(-1.0f, 0.0f, 0.0f)) < 1e-5f);
        CHECK(math::forwardFromEulerDegrees(twoAxes).y == doctest::Approx(1.0f));

        // About one axis both agree, so a sound turned that way keeps its cone.
        for (const glm::vec3& euler : {glm::vec3(0.0f), glm::vec3(30.0f, 0.0f, 0.0f), glm::vec3(0.0f, 120.0f, 0.0f)})
        {
            CAPTURE(euler.x);
            CAPTURE(euler.y);
            CHECK(glm::distance(math::forwardFromWorldMatrix(rotated(euler)), math::forwardFromEulerDegrees(euler)) < 1e-5f);
        }

        // An unturned child points where its parent does.
        const glm::mat4 parent = math::composeMatrix(glm::vec3(5.0f, 0.0f, 0.0f), glm::vec3(0.0f, 90.0f, 0.0f), glm::vec3(3.0f));
        const glm::mat4 child = parent * math::composeMatrix(glm::vec3(1.0f), glm::vec3(0.0f), glm::vec3(1.0f, 2.0f, 0.5f));
        CHECK(glm::distance(math::forwardFromWorldMatrix(child), glm::vec3(-1.0f, 0.0f, 0.0f)) < 1e-5f);

        // A tiny scale still has a direction, a zero one falls back to -Z.
        const glm::mat4 tiny = math::composeMatrix(glm::vec3(0.0f), glm::vec3(0.0f, 90.0f, 0.0f), glm::vec3(1e-4f));
        CHECK(glm::distance(math::forwardFromWorldMatrix(tiny), glm::vec3(-1.0f, 0.0f, 0.0f)) < 1e-5f);
        CHECK(math::forwardFromWorldMatrix(glm::scale(glm::mat4(1.0f), glm::vec3(0.0f))) == glm::vec3(0.0f, 0.0f, -1.0f));
    }

    TEST_CASE("a camera's view tells where it looks, past yaw 90 and under a parent")
    {
        components::CameraComponent camera;
        components::TransformComponent transform;
        for (float yaw : {0.0f, 45.0f, 120.0f, 180.0f, -135.0f})
        {
            for (float pitch : {0.0f, -20.0f})
            {
                CAPTURE(yaw);
                CAPTURE(pitch);
                transform.rotation = glm::vec3(pitch, yaw, 0.0f);
                camera.updateViewMatrixFromWorldEye(transform.getMatrix(), transform);
                CHECK(glm::distance(math::forwardFromWorldMatrix(glm::inverse(camera.viewMatrix)),
                                    math::forwardFromEulerDegrees(transform.rotation)) < 1e-4f);
            }
        }

        // What the streaming camera used: the world matrix's angles, which are (180, 60, 180) for a yaw of 120.
        const glm::vec3 worldAngles = math::decomposeMatrix(rotated(glm::vec3(0.0f, 120.0f, 0.0f))).rotation;
        CHECK(math::forwardFromEulerDegrees(worldAngles).x == doctest::Approx(0.8660f).epsilon(0.001));
        CHECK(math::forwardFromEulerDegrees(glm::vec3(0.0f, 120.0f, 0.0f)).x == doctest::Approx(-0.8660f).epsilon(0.001));

        // A camera mounted on something that turned.
        transform.rotation = glm::vec3(0.0f);
        camera.updateViewMatrixFromWorldEye(rotated(glm::vec3(0.0f, 90.0f, 0.0f)) * transform.getMatrix(), transform);
        CHECK(glm::distance(math::forwardFromWorldMatrix(glm::inverse(camera.viewMatrix)), glm::vec3(-1.0f, 0.0f, 0.0f)) < 1e-4f);
    }

    TEST_CASE("a gizmo drag at the world matrix of a child comes back as its local transform")
    {
        const glm::mat4 frame = math::composeMatrix(glm::vec3(10.0f, 2.0f, -4.0f), glm::vec3(20.0f, 130.0f, -40.0f), glm::vec3(2.0f));
        // A mirrored axis must stay mirrored.
        const math::DecomposedTransform before{glm::vec3(1.0f, -2.0f, 3.0f), glm::vec3(30.0f, 45.0f, 60.0f), glm::vec3(1.0f, -2.0f, 0.5f)};
        const glm::mat4 object = frame * math::composeMatrix(before.position, before.rotation, before.scale);
        const glm::mat4 worldToFrame = glm::inverse(frame);

        SUBCASE("translate")
        {
            const glm::mat4 dragged = glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 0.0f, 0.0f)) * object;
            const glm::vec3 position = math::decomposeEditedMatrix(worldToFrame * dragged, before).position;
            CHECK(largestDifference(frame * math::composeMatrix(position, before.rotation, before.scale), dragged) < 1e-3f);
        }

        SUBCASE("rotate about the world's up axis")
        {
            glm::mat4 dragged = rotated(glm::vec3(0.0f, 10.0f, 0.0f)) * object;
            dragged[3] = object[3];
            const glm::vec3 rotation = math::decomposeEditedMatrix(worldToFrame * dragged, before).rotation;
            CHECK(largestDifference(frame * math::composeMatrix(before.position, rotation, before.scale), dragged) < 1e-3f);
        }

        SUBCASE("scale")
        {
            const glm::mat4 dragged = object * glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 3.0f, 1.0f));
            const glm::vec3 scale = math::decomposeEditedMatrix(worldToFrame * dragged, before).scale;
            CHECK(glm::distance(scale, glm::vec3(1.0f, -6.0f, 0.5f)) < 1e-3f);
        }
    }

    TEST_CASE("the mesh brush stands an instance on the slope at every yaw")
    {
        for (const glm::vec3& slope : {glm::vec3(0.5f, 0.866f, 0.0f), glm::vec3(0.0f, 0.866f, 0.5f),
                                       glm::vec3(-0.5f, 0.6f, 0.4f), glm::vec3(0.0f, 1.0f, 0.0f)})
        {
            const glm::vec3 normal = glm::normalize(slope);
            const glm::mat4 unturned = rotated(math::eulerDegreesOnSurface(normal, 0.0f));
            for (float yaw : {0.0f, 40.0f, 90.0f, 200.0f, 330.0f})
            {
                CAPTURE(normal.x);
                CAPTURE(normal.z);
                CAPTURE(yaw);
                const glm::vec3 angles = math::eulerDegreesOnSurface(normal, yaw);
                CHECK(glm::distance(drawnAxis(angles, glm::vec3(0.0f, 1.0f, 0.0f)), normal) < 1e-3f);
                CHECK(largestDifference(rotated(angles), unturned * rotated(glm::vec3(0.0f, yaw, 0.0f))) < 2e-3f);
            }
        }
    }

    TEST_CASE("a flying agent that pitches points its nose along its flight, on every heading")
    {
        const glm::vec3 nose(0.0f, 0.0f, 1.0f);
        const glm::vec3 right(1.0f, 0.0f, 0.0f);

        for (const glm::vec3& goal : {glm::vec3(3.0f, 4.0f, -10.0f), glm::vec3(-10.0f, -5.0f, 2.0f), glm::vec3(8.0f, 6.0f, 8.0f)})
        {
            CAPTURE(goal.x);
            CAPTURE(goal.y);
            CAPTURE(goal.z);
            const glm::vec3 rotation = rotationInFlight(glm::vec3(0.0f), goal, 0.0f, 10);
            CHECK(glm::distance(drawnAxis(rotation, nose), glm::normalize(goal)) < 1e-2f);
            CHECK(std::abs(drawnAxis(rotation, right).y) < 1e-2f); // it does not bank
        }

        // Under a turned parent too.
        const glm::vec3 parentTurn(0.0f, 90.0f, 0.0f);
        const glm::vec3 goal(3.0f, 4.0f, -10.0f);
        const glm::vec3 local = rotationInFlight(glm::vec3(0.0f), goal, 0.0f, 10, parentTurn);
        CHECK(glm::distance(glm::vec3(rotated(parentTurn) * rotated(local) * glm::vec4(nose, 0.0f)), glm::normalize(goal)) < 1e-2f);

        // Straight up there is no heading: it keeps the one it had.
        const glm::vec3 climbing = rotationInFlight(glm::vec3(0.0f, 50.0f, 0.0f), glm::vec3(0.0f, 20.0f, 0.0f), 0.0f, 10);
        CHECK(glm::distance(drawnAxis(climbing, nose), glm::vec3(0.0f, 1.0f, 0.0f)) < 1e-2f);
        CHECK(glm::distance(drawnAxis(climbing, right), drawnAxis(glm::vec3(0.0f, 50.0f, 0.0f), right)) < 1e-2f);

        // 90 degrees per second for 0.1 s.
        const glm::vec3 turning = rotationInFlight(glm::vec3(0.0f), glm::vec3(10.0f, 0.0f, 0.0f), 90.0f, 2);
        CHECK(glm::distance(drawnAxis(turning, nose), drawnAxis(glm::vec3(0.0f, 9.0f, 0.0f), nose)) < 1e-2f);
    }

    TEST_CASE("the engine takes positions and directions from the world matrix")
    {
        const std::string gizmo = compactSource("VFEngine/editor/windows/viewport/ViewPortGizmo.cpp");
        CHECK(contains(gizmo, "objectMatrix=frame*localMatrix;"));
        CHECK(contains(gizmo, "decomposeTransformMatrix(worldToFrame*objectMatrix,pristine);"));

        const std::string vfx = compactSource("VFEngine/core/adapters/vfx/VFXRuntimeAdapter.cpp");
        CHECK(contains(vfx, "worldPos=glm::vec3(world*glm::vec4(collider.offset,1.0f));"));
        CHECK(contains(vfx, "quat=::physics::rotationWithoutScale(world);"));

        // forwardFromEulerDegrees is for a camera's own angles.
        for (const char* path : {"VFEngine/core/audio/AudioSceneUpdater.cpp", "VFEngine/core/adapters/api/AudioAPI.cpp",
                                 "VFEngine/graphics/controllers/offscreen/DebugFrameBuilder.cpp",
                                 "VFEngine/editor/windows/details/AudioSource3DDrawer.cpp",
                                 "VFEngine/services/impl/world/WorldSectorStreamingOps.cpp"})
        {
            CAPTURE(path);
            const std::string code = compactSource(path);
            CHECK(contains(code, "math::forwardFromWorldMatrix("));
            CHECK_FALSE(contains(code, "forwardFromEulerDegrees("));
            CHECK_FALSE(contains(code, "std::sin(yawRad)"));
        }

        const std::string brush = compactSource("VFEngine/services/impl/meshbrush/MeshBrushServiceImpl.cpp");
        CHECK(contains(brush, "rotation=math::eulerDegreesOnSurface(n,rotY);"));

        // Of the two triples for one rotation the script library writes the smaller: Transform.rotate() adds to it.
        const std::string script = compactSource("assets/scripts/lib/engine/oop/Transform.mt");
        CHECK(contains(script, "if(sizes.x+sizes.y+sizes.z<=270.0){returnangles;}"));
        CHECK(contains(script, "returnnewVec3f(Transform::oppositeAngle(angles.x),yaw,Transform::oppositeAngle(angles.z));"));
    }
}
