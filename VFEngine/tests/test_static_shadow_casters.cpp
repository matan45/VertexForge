#include <doctest.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "../graphics/render/gpudriven/scene/StaticCasters.hpp"
#include "../graphics/render/shadow/ShadowTypes.hpp"
#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1981: cached shadow pages were drawn again only when the number of objects changed. The copies of a mesh share one
// object, so deleting one of two, or moving a static mesh, left the old shadow.

namespace
{
    namespace fs = std::filesystem;
    using render::gpudriven::StaticCasters;
    using render::mesh::MeshRenderData;
    using Boxes = std::vector<std::pair<glm::vec3, glm::vec3>>;

    glm::mat4 at(float x, float y = 0.0f, float z = 0.0f) { return glm::translate(glm::mat4(1.0f), glm::vec3(x, y, z)); }

    // Copies of one mesh, as FramePreparationSystem batches them.
    MeshRenderData batch(const std::string& meshPath, std::initializer_list<glm::mat4> places, bool isStatic = true)
    {
        MeshRenderData data;
        data.entity = static_cast<entt::entity>(1);
        data.meshPath = meshPath;
        data.isStatic = isStatic;
        data.modelMatrix = *places.begin();
        for (const glm::mat4& place : places)
        {
            MeshRenderData::InstanceData copy;
            copy.modelMatrix = place;
            data.instanceTransforms.push_back(copy);
        }
        return data;
    }

    // Stands in for MergedMeshBuffer::DrawnMesh.
    struct DrawnMesh
    {
        math::AABB bounds;
        std::uint64_t levels = 0;
    };

    // A house is 2 x 2 x 2 around its origin and so is a barn, a rock is 1 x 1 x 1, and nothing else is drawn yet.
    std::optional<DrawnMesh> drawnMeshOf(const std::string& meshPath)
    {
        if (meshPath == "house" || meshPath == "barn") return DrawnMesh{math::AABB(glm::vec3(-1.0f), glm::vec3(1.0f)), 0xF};
        if (meshPath == "rock") return DrawnMesh{math::AABB(glm::vec3(-0.5f), glm::vec3(0.5f)), 0xF};
        return std::nullopt;
    }

    Boxes changes(StaticCasters& casters, const std::vector<MeshRenderData>& drawList)
    {
        Boxes boxes;
        casters.update(drawList, drawnMeshOf, [&boxes](const math::AABB& box) { boxes.emplace_back(box.min, box.max); });
        std::ranges::sort(boxes, {}, [](const auto& box) { return box.first.x; });
        return boxes;
    }

    std::pair<glm::vec3, glm::vec3> house(float x) { return {glm::vec3(x - 1.0f, -1.0f, -1.0f), glm::vec3(x + 1.0f, 1.0f, 1.0f)}; }
    std::pair<glm::vec3, glm::vec3> rock(float x) { return {glm::vec3(x - 0.5f, -0.5f, -0.5f), glm::vec3(x + 0.5f, 0.5f, 0.5f)}; }

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const std::string& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / "graphics" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }
}

TEST_SUITE("StaticShadowCasters")
{
    TEST_CASE("VK-1981: deleting one of two copies names its place")
    {
        StaticCasters casters;
        CHECK(changes(casters, {batch("house", {at(0), at(10)})}) == Boxes{house(0), house(10)});
        CHECK(changes(casters, {batch("house", {at(0), at(10)})}).empty());

        CHECK(changes(casters, {batch("house", {at(0)})}) == Boxes{house(10)});
        CHECK(changes(casters, {batch("house", {at(0)})}).empty());
        CHECK(changes(casters, {}) == Boxes{house(0)});
        CHECK(changes(casters, {}).empty());
    }

    TEST_CASE("VK-1981: a moved mesh names the old and the new place, in every frame that it moves")
    {
        StaticCasters casters;
        changes(casters, {batch("house", {at(0), at(10)})});
        CHECK(changes(casters, {batch("house", {at(0), at(20)})}) == Boxes{house(10), house(20)});
        CHECK(changes(casters, {batch("house", {at(0), at(30)})}) == Boxes{house(20), house(30)});
        CHECK(changes(casters, {batch("house", {at(0), at(30)})}).empty());

        // Turned by 90 degrees around y it covers the same box, but it is not the same shadow.
        const glm::mat4 turned = glm::rotate(at(30), glm::radians(90.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        CHECK(changes(casters, {batch("house", {at(0), turned})}).size() == 2);
    }

    TEST_CASE("VK-1981: the order of the draw list has no meaning")
    {
        StaticCasters casters;
        changes(casters, {batch("house", {at(0), at(10), at(20)}), batch("rock", {at(5)})});
        CHECK(changes(casters, {batch("rock", {at(5)}), batch("house", {at(20), at(0), at(10)})}).empty());
        CHECK(changes(casters, {batch("house", {at(20)}), batch("rock", {at(5)}), batch("house", {at(10), at(0)})}).empty());

        std::vector<MeshRenderData> street;
        for (int i = 0; i < 40; ++i) street.push_back(batch("house", {at(10.0f * static_cast<float>(i))}));
        CHECK(changes(casters, street).size() == 38); // 37 new houses, and the rock is gone
        std::ranges::reverse(street);
        CHECK(changes(casters, street).empty());
        std::ranges::rotate(street, street.begin() + 7);
        street.erase(street.begin() + 3); // the one at 290
        CHECK(changes(casters, street) == Boxes{house(290)});
    }

    TEST_CASE("VK-1981: two meshes that change places are a change, and so is another mesh at the same place")
    {
        StaticCasters casters;
        changes(casters, {batch("house", {at(0)}), batch("rock", {at(10)})});
        CHECK(changes(casters, {batch("house", {at(10)}), batch("rock", {at(0)})}).size() == 4);
        CHECK(changes(casters, {batch("house", {at(10)}), batch("house", {at(0)})}) == Boxes{house(0), rock(0)});
        CHECK(changes(casters, {batch("house", {at(10)}), batch("barn", {at(0)})}) == Boxes{house(0), house(0)});
    }

    TEST_CASE("VK-1981: of two copies at one place, one can go")
    {
        StaticCasters casters;
        changes(casters, {batch("house", {at(0), at(0)})});
        CHECK(changes(casters, {batch("house", {at(0)})}) == Boxes{house(0)});
        CHECK(changes(casters, {batch("house", {at(0), at(0)})}) == Boxes{house(0)});
    }

    TEST_CASE("VK-1981: moving things that are not static, and foliage, change nothing")
    {
        StaticCasters casters;
        MeshRenderData foliage = batch("rock", {at(100)});
        foliage.entity = entt::null;
        changes(casters, {batch("house", {at(0)}), batch("house", {at(5)}, false), foliage});
        CHECK(changes(casters, {batch("house", {at(0)}), batch("house", {at(6)}, false)}).empty());

        // The flag itself is a change: the pages must lose what they cached.
        CHECK(changes(casters, {batch("house", {at(0)}, false)}) == Boxes{house(0)});
        CHECK(changes(casters, {batch("house", {at(0)})}) == Boxes{house(0)});
    }

    TEST_CASE("VK-1981: a mesh that finished streaming in, or got a larger box, is a change once")
    {
        StaticCasters casters;
        const std::vector<MeshRenderData> drawList{batch("house", {at(0)}), batch("tower", {at(10)})};
        CHECK(changes(casters, drawList) == Boxes{house(0)});

        float height = 1.0f;
        std::uint64_t levels = 0b1000;
        const auto streamed = [&height, &levels](const std::string& meshPath) -> std::optional<DrawnMesh>
        {
            if (meshPath == "tower")
                return DrawnMesh{math::AABB(glm::vec3(-1.0f, 0.0f, -1.0f), glm::vec3(1.0f, height, 1.0f)), levels};
            return drawnMeshOf(meshPath);
        };
        const auto countChanges = [&]
        {
            int count = 0;
            casters.update(drawList, streamed, [&count](const math::AABB&) { ++count; });
            return count;
        };
        CHECK(countChanges() == 1);
        CHECK(countChanges() == 0);
        height = 8.0f; // its next submesh
        CHECK(countChanges() == 2);
        CHECK(countChanges() == 0);

        // It is drawn with its coarsest level first. The finer ones change neither its box nor the object count.
        for (const std::uint64_t ready : {0b1001ull, 0b1011ull, 0b1111ull})
        {
            levels = ready;
            CHECK(countChanges() == 2);
            CHECK(countChanges() == 0);
        }
    }

    TEST_CASE("VK-1981: a crowd that moves in every frame does not redraw every page")
    {
        // 33 were enough for that. A crate or a weapon in a hand has the static flag unless someone cleared it.
        std::vector<MeshRenderData> crowd;
        for (int i = 0; i < 128; ++i) crowd.push_back(batch("rock", {at(2.0f * static_cast<float>(i))}));
        StaticCasters casters;
        changes(casters, crowd);
        for (MeshRenderData& unit : crowd) unit.instanceTransforms[0].modelMatrix = at(0.0f, 0.0f, 1.0f) * unit.modelMatrix;
        const std::size_t places = changes(casters, crowd).size();
        CHECK(places == 256);
        CHECK(places <= render::shadow::ShadowConstants::MAX_PENDING_REGIONS);
    }

    TEST_CASE("VK-1981: a mesh outside a batch counts by its own matrix")
    {
        StaticCasters casters;
        MeshRenderData single = batch("house", {at(0)});
        single.instanceTransforms.clear();
        CHECK(changes(casters, {single}) == Boxes{house(0)});
        single.modelMatrix = at(4);
        CHECK(changes(casters, {single}) == Boxes{house(0), house(4)});
    }

    TEST_CASE("VK-1981: the changed places mark pages only in the lights that reach them, and the queue is bounded")
    {
        const std::string feedback = compactSource("render/shadow/ShadowSystemFeedback.cpp");
        CHECK(feedback.find("if(pendingRegionInvalidations.size()>=ShadowConstants::MAX_PENDING_REGIONS)"
                            "{pendingRegionInvalidations.clear();notifySceneChanged();return;}") != std::string::npos);
        // The sun has no range.
        CHECK(feedback.find("if(data.type!=ShadowMapType::Directional&&!ShadowPageOverlap::boxInRange(region.worldMin,"
                            "region.worldMax,glm::vec3(first.lightPosition),first.farPlane))return;") != std::string::npos);
    }

    TEST_CASE("VK-1981: the renderer redraws the pages of the changed places, and a batch is static or not")
    {
        const std::string scene = compactSource("render/gpudriven/GPUDrivenRendererScene.cpp");
        const std::size_t update = scene.find("staticCasters.update(opaqueObjects,");
        REQUIRE(update != std::string::npos);
        CHECK(scene.find("mergedBuffer->updateObjects(opaqueObjects,resolvers);") < update);
        CHECK(scene.find("constboolredrawAll=currentObjectCount!=stats.totalObjects;") < update);
        CHECK(scene.find("{if(!redrawAll)shadowSystem->invalidateWorldRegion(place.min,place.max);});"
                         "if(redrawAll)shadowSystem->notifySceneChanged();",
                         update) != std::string::npos);

        // Every ready level of every submesh counts, not only the first or the finest.
        CHECK(scene.find("{returnmergedBuffer->getDrawnMesh(meshPath);}", update) != std::string::npos);
        CHECK(compactSource("render/gpudriven/scene/MergedMeshBuffer.cpp")
                  .find("constuint32_treadyLevels=submesh.getAvailableLODMask();levels=levels*31+readyLevels;") !=
              std::string::npos);

        const std::string prepare = compactSource("controllers/offscreen/FramePreparationSystem.cpp");
        CHECK(prepare.find("&&isStatic==o.isStatic;") != std::string::npos);
        CHECK(prepare.find("renderData.albedoRenderTexture,renderData.isStatic};") != std::string::npos);
    }
}
