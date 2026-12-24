#include <doctest.h>

#include <components/Components.hpp>
#include <math/TransformUtils.hpp>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1890: an entity's rotation is Rx * Ry * Rz (TransformComponent::getMatrix). Physics built its bodies with
// glm::quat(vec3) and read them back with glm::eulerAngles, which are Rz * Ry * Rx, so any rotation about two axes put
// the body somewhere else than the mesh. math::quatFromEulerDegrees / eulerDegreesFromQuat are the only way between an
// entity's Euler angles and a quaternion; the last test cases scan the sources for the glm functions.

namespace
{
    namespace fs = std::filesystem;

    glm::mat3 meshRotation(const glm::vec3& eulerDegrees)
    {
        components::TransformComponent transform;
        transform.rotation = eulerDegrees;
        return glm::mat3(transform.getMatrix());
    }

    float largestDifference(const glm::mat3& a, const glm::mat3& b)
    {
        float largest = 0.0f;
        for (int column = 0; column < 3; ++column)
            for (int row = 0; row < 3; ++row)
                largest = std::fmax(largest, std::abs(a[column][row] - b[column][row]));
        return largest;
    }

    // Angles 360 degrees apart are the same angle: 180 may come back as -180.
    float angleBetween(float a, float b)
    {
        return std::abs(std::remainder(a - b, 360.0f));
    }

    bool sameAngles(const glm::vec3& a, const glm::vec3& b, float tolerance)
    {
        return angleBetween(a.x, b.x) < tolerance && angleBetween(a.y, b.y) < tolerance &&
               angleBetween(a.z, b.z) < tolerance;
    }

    std::vector<glm::vec3> eulerGrid()
    {
        std::vector<glm::vec3> grid;
        for (float x : {-170.0f, -90.0f, -35.0f, 0.0f, 30.0f, 90.0f, 135.0f, 180.0f})
            for (float y : {-180.0f, -100.0f, -90.0f, -45.0f, 0.0f, 45.0f, 89.99f, 90.0f, 120.0f})
                for (float z : {-150.0f, -60.0f, 0.0f, 20.0f, 90.0f, 175.0f})
                    grid.emplace_back(x, y, z);
        return grid;
    }

    std::string compact(const fs::path& path)
    {
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        return compact(path);
    }

    std::size_t countOf(const std::string& code, const std::string& needle)
    {
        std::size_t count = 0;
        for (std::size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + needle.size()))
            ++count;
        return count;
    }

    // Whether whitespace-free code calls glm::quat with ONE argument, which is glm::quat(eulerRadians).
    bool buildsQuatFromVector(const std::string& code)
    {
        const std::string call = "glm::quat(";
        for (std::size_t at = code.find(call); at != std::string::npos; at = code.find(call, at + call.size()))
        {
            int depth = 1;
            bool severalArguments = false;
            std::size_t end = at + call.size();
            const std::size_t begin = end;
            for (; end < code.size() && depth > 0; ++end)
            {
                const char c = code[end];
                if (c == '(' || c == '{') ++depth;
                else if (c == ')' || c == '}') --depth;
                else if (c == ',' && depth == 1) severalArguments = true;
            }
            if (!severalArguments && end - begin > 1)
                return true;
        }
        return false;
    }

    // glm's Rz * Ry * Rx functions and ImGuizmo's, which use the same order.
    bool usesZyxAngles(const std::string& code)
    {
        return buildsQuatFromVector(code) || code.find("eulerAngles(") != std::string::npos ||
               code.find("MatrixFromComponents(") != std::string::npos ||
               code.find("MatrixToComponents(") != std::string::npos;
    }
}

TEST_SUITE("EulerRotationOrder")
{
    TEST_CASE("VK-1890 quatFromEulerDegrees is the rotation the mesh is drawn with")
    {
        for (const glm::vec3& euler : eulerGrid())
        {
            CAPTURE(euler.x);
            CAPTURE(euler.y);
            CAPTURE(euler.z);
            const glm::mat3 rotation = glm::mat3_cast(math::quatFromEulerDegrees(euler));
            CHECK(largestDifference(rotation, meshRotation(euler)) < 1e-5f);
            CHECK(largestDifference(rotation, glm::mat3(math::composeMatrix(glm::vec3(0.0f), euler, glm::vec3(1.0f)))) <
                  1e-5f);
        }
    }

    TEST_CASE("VK-1890 glm::quat(vec3) is another rotation as soon as two axes are turned")
    {
        const glm::vec3 euler(90.0f, 90.0f, 0.0f);
        const glm::vec3 forward(0.0f, 0.0f, 1.0f);

        const glm::vec3 drawn = meshRotation(euler) * forward;
        CHECK(drawn.x == doctest::Approx(1.0f));
        const glm::vec3 body = math::quatFromEulerDegrees(euler) * forward;
        CHECK(body.x == doctest::Approx(1.0f));

        // The old body: 90 degrees away from the mesh.
        const glm::vec3 oldBody = glm::quat(glm::radians(euler)) * forward;
        CHECK(oldBody.y == doctest::Approx(-1.0f));

        // One axis alone is the same in both orders, which is why nobody saw it.
        const glm::vec3 yaw(0.0f, 70.0f, 0.0f);
        CHECK(largestDifference(glm::mat3_cast(glm::quat(glm::radians(yaw))), meshRotation(yaw)) < 1e-5f);
    }

    TEST_CASE("VK-1890 eulerDegreesFromQuat gives the angles that draw the mesh where the body is")
    {
        const std::array<glm::vec3, 3> previous = {glm::vec3(0.0f), glm::vec3(170.0f, -95.0f, 20.0f),
                                                   glm::vec3(-725.0f, 400.0f, 90.0f)};
        for (const glm::vec3& euler : eulerGrid())
        {
            const glm::quat body = math::quatFromEulerDegrees(euler);
            for (const glm::vec3& before : previous)
            {
                CAPTURE(euler.x);
                CAPTURE(euler.y);
                CAPTURE(euler.z);
                const glm::vec3 written = math::eulerDegreesFromQuat(body, before);
                CHECK(largestDifference(meshRotation(written), glm::mat3_cast(body)) < 5e-4f);
                CHECK(glm::all(glm::lessThanEqual(glm::abs(written), glm::vec3(180.0f))));
            }
        }

        // A body that is not normalized any more is still a rotation.
        const glm::vec3 euler(30.0f, 45.0f, 60.0f);
        const glm::vec3 written = math::eulerDegreesFromQuat(math::quatFromEulerDegrees(euler) * 1.01f, euler);
        CHECK(sameAngles(written, euler, 1e-2f));
    }

    TEST_CASE("VK-1890 a body at rest keeps its authored angles, also past yaw 90")
    {
        for (const glm::vec3& euler : {glm::vec3(0.0f, 120.0f, 0.0f), glm::vec3(0.0f, 180.0f, 0.0f),
                                       glm::vec3(10.0f, -135.0f, 5.0f), glm::vec3(20.0f, 90.0f, 35.0f),
                                       glm::vec3(20.0f, -90.0f, 35.0f), glm::vec3(30.0f, 45.0f, 60.0f)})
        {
            CAPTURE(euler.x);
            CAPTURE(euler.y);
            CAPTURE(euler.z);
            CHECK(sameAngles(math::eulerDegreesFromQuat(math::quatFromEulerDegrees(euler), euler), euler, 2e-2f));
        }
    }

    TEST_CASE("VK-1890 a body spinning about Y only changes its yaw")
    {
        glm::vec3 angles(0.0f);
        for (int degrees = 0; degrees <= 720; ++degrees)
        {
            CAPTURE(degrees);
            const glm::quat body = glm::angleAxis(glm::radians(static_cast<float>(degrees)), glm::vec3(0.0f, 1.0f, 0.0f));
            angles = math::eulerDegreesFromQuat(body, angles);
            CHECK(sameAngles(angles, glm::vec3(0.0f, static_cast<float>(degrees), 0.0f), 2e-2f));
        }
    }

    TEST_CASE("VK-1890 the viewport gizmo reads back what it composed, at any scale")
    {
        const glm::vec3 position(1.0f, -2.0f, 3.0f);
        // glm::decompose refuses the second (its determinant is under epsilon) and negates every axis of the third.
        for (const glm::vec3& scale : {glm::vec3(1.0f, 2.0f, 0.5f), glm::vec3(0.001f), glm::vec3(1.0f, -2.0f, 3.0f)})
        {
            for (const glm::vec3& euler : {glm::vec3(30.0f, 45.0f, 60.0f), glm::vec3(0.0f, 120.0f, 0.0f)})
            {
                CAPTURE(scale.x);
                CAPTURE(scale.y);
                CAPTURE(euler.y);
                const math::DecomposedTransform before{position, euler, scale};
                const glm::mat4 matrix = math::composeMatrix(position, euler, scale);

                const math::DecomposedTransform same = math::decomposeEditedMatrix(matrix, before);
                CHECK(sameAngles(same.rotation, euler, 1e-2f));
                for (int i = 0; i < 3; ++i)
                {
                    CHECK(same.position[i] == doctest::Approx(position[i]));
                    CHECK(same.scale[i] == doctest::Approx(scale[i]).epsilon(1e-4));
                }

                // A drag of the world Y ring: the mesh turns by exactly that.
                const glm::mat3 drag = glm::mat3(glm::rotate(glm::mat4(1.0f), glm::radians(10.0f), glm::vec3(0.0f, 1.0f, 0.0f)));
                glm::mat4 dragged = glm::mat4(drag) * matrix;
                dragged[3] = matrix[3];
                const math::DecomposedTransform after = math::decomposeEditedMatrix(dragged, before);
                CHECK(largestDifference(meshRotation(after.rotation), drag * meshRotation(euler)) < 1e-4f);
                CHECK(after.scale.y == doctest::Approx(scale.y).epsilon(1e-4));
            }
        }
    }

    TEST_CASE("VK-1890 a matrix is decomposed at any scale")
    {
        const glm::vec3 position(1.0f, -2.0f, 3.0f);
        const glm::vec3 euler(30.0f, 45.0f, 60.0f);
        for (const glm::vec3& scale : {glm::vec3(1.0f, 2.0f, 0.5f), glm::vec3(0.001f), glm::vec3(10.0f, 1e-5f, 0.01f)})
        {
            CAPTURE(scale.y);
            const math::DecomposedTransform read = math::decomposeMatrix(math::composeMatrix(position, euler, scale));
            CHECK(read.position == position);
            CHECK(sameAngles(read.rotation, euler, 1e-2f));
            for (int i = 0; i < 3; ++i)
                CHECK(read.scale[i] == doctest::Approx(scale[i]).epsilon(1e-4));
        }

        // A flat entity has no rotation to read, but it still has a place and a size.
        const math::DecomposedTransform flat =
            math::decomposeMatrix(math::composeMatrix(position, euler, glm::vec3(2.0f, 0.0f, 3.0f)));
        CHECK(flat.position == position);
        CHECK(flat.rotation == glm::vec3(0.0f));
        CHECK(glm::distance(flat.scale, glm::vec3(2.0f, 0.0f, 3.0f)) < 1e-4f);
    }

    TEST_CASE("VK-1890 physics, destruction, root motion, the gizmo and the HLOD baker use the entity's order")
    {
        const std::string enter = compactSource("VFEngine/services/impl/physics/PhysicsPlayModeEnter.cpp");
        CHECK(countOf(enter, "setRotation(handle,math::quatFromEulerDegrees(transform.rotation));") == 2);

        const std::string sync = compactSource("VFEngine/services/impl/physics/PhysicsPlayModeHandler.cpp");
        CHECK(sync.find("transform.rotation=math::eulerDegreesFromQuat(snapshot.rotation,transform.rotation);") !=
              std::string::npos);
        CHECK(sync.find("setRotation(handle,math::quatFromEulerDegrees(transform.rotation));") != std::string::npos);
        CHECK(sync.find("rotQuat=math::quatFromEulerDegrees(transform.rotation);") != std::string::npos);

        const std::string runtime = compactSource("VFEngine/services/impl/physics/PhysicsServiceImpl.cpp");
        CHECK(runtime.find("setRotation(cmd.entity,math::quatFromEulerDegrees(transform.rotation));") != std::string::npos);

        const std::string debris = compactSource("VFEngine/services/impl/destruction/DebrisManager.cpp");
        CHECK(debris.find("rotCmd.rotation=math::quatFromEulerDegrees(request.rotation);") != std::string::npos);

        const std::string gameplay = compactSource("VFEngine/core/adapters/physics/PhysicsAdapterAnimationOps.cpp");
        CHECK(gameplay.find("outRotation=math::quatFromEulerDegrees(transform.rotation);") != std::string::npos);

        const std::string rootMotion = compactSource("VFEngine/graphics/animation/RuntimeAnimatorSystem.cpp");
        CHECK(rootMotion.find("transform.position+=math::quatFromEulerDegrees(transform.rotation)*delta;") !=
              std::string::npos);

        const std::string gizmo = compactSource("VFEngine/editor/windows/viewport/ViewPortGizmo.cpp");
        CHECK(gizmo.find("math::composeMatrix(transform.position,transform.rotation,scale);") != std::string::npos);
        CHECK(gizmo.find("math::decomposeEditedMatrix(matrix,") != std::string::npos);

        // The sector file's angles are degrees, as composeMatrix takes them.
        const std::string hlod = compactSource("VFEngine/utilities/world/HLODGenerator.cpp");
        CHECK(hlod.find("returnmath::composeMatrix(position,rotation,scale);") != std::string::npos);
        CHECK(hlod.find("glm::radians(") == std::string::npos);
    }

    TEST_CASE("VK-1890 the script library's Transform uses the entity's order")
    {
        const std::string transform = compactSource("assets/scripts/lib/engine/oop/Transform.mt");
        CHECK(transform.find("returnqx.multiply(qy).multiply(qz);") != std::string::npos);
        CHECK(transform.find("this.setLocalEulerAngles(Transform::eulerDegreesFromQuaternion(rotation));") !=
              std::string::npos);
        CHECK(transform.find("fromEulerAngles") == std::string::npos);
        CHECK(transform.find("toEulerAngles") == std::string::npos);
    }

    TEST_CASE("VK-1890 no source turns an entity's angles with glm's or ImGuizmo's Euler functions")
    {
        CHECK(usesZyxAngles("q=glm::quat(glm::radians(transform.rotation));"));
        CHECK(usesZyxAngles("q=glm::quat(glm::vec3(a,b,c));"));
        CHECK(usesZyxAngles("e=glm::eulerAngles(q);"));
        CHECK_FALSE(usesZyxAngles("q=glm::quat(1.0f,0.0f,0.0f,0.0f);p=glm::quat();r=glm::quat_cast(m);"));

        // These edit a STORED QUATERNION (bone shapes, reflected fields) or an angle field with one reader
        // (combo steps) through a matching pair, so the order never leaves them.
        const std::vector<std::string> allowed = {
            "VFEngine/editor/windows/animation/AnimationPhysicsPanel.cpp",
            "VFEngine/editor/windows/animation/AnimationSkeletonPanel.cpp",
            "VFEngine/editor/windows/details/MetaComponentDrawer.cpp",
            "VFEngine/utilities/vfx/VFXComboTimeline.hpp",
        };

        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");

        std::size_t scanned = 0;
        for (const char* top : {"VFEngine", "plugins"})
        {
            std::error_code ec;
            fs::recursive_directory_iterator it(*root / top, fs::directory_options::skip_permission_denied, ec);
            REQUIRE_MESSAGE(!ec, "cannot scan " << (*root / top).string() << ": " << ec.message());
            for (const fs::recursive_directory_iterator end; it != end; it.increment(ec))
            {
                const std::string name = it->path().filename().string();
                std::error_code typeError;
                if (it->is_directory(typeError))
                {
                    if (name == "obj" || name == "tests")
                        it.disable_recursion_pending();
                    continue;
                }
                const std::string extension = it->path().extension().string();
                if (extension != ".cpp" && extension != ".hpp" && extension != ".h")
                    continue;

                ++scanned;
                const std::string relative = it->path().lexically_relative(*root).generic_string();
                if (std::find(allowed.begin(), allowed.end(), relative) != allowed.end())
                    continue;
                CHECK_MESSAGE(!usesZyxAngles(compact(it->path())),
                              relative << " reads or writes Euler angles as Rz * Ry * Rx: an entity's rotation needs "
                                          "math::quatFromEulerDegrees / eulerDegreesFromQuat");
            }
            CHECK_MESSAGE(!ec, "scan of " << top << " stopped early: " << ec.message());
        }
        CHECK(scanned > 1000u);
    }
}
