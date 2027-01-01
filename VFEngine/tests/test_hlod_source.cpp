#include <doctest.h>

#include "test_hlod_mesh_helper.hpp"

#include "adapters/render/HLODMeshView.hpp"
#include "components/Components.hpp"
#include "render/mesh/InMemoryMeshHeader.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/HierarchyMatrix.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "serialization/SceneSerialization.hpp"
#include "world/HLODGenerator.hpp"
#include "world/HLODProxyManager.hpp"
#include "world/HLODSerialization.hpp"
#include "world/HLODSource.hpp"
#include "world/WorldSectorSerialization.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

// VK-1955: the bake looked for keys that no saved entity has, so it never found a mesh. Everything here is read from
// what the real serializer writes.

namespace
{
    namespace fs = std::filesystem;
    using json = nlohmann::json;
    using scene::Entity;
    using scene::EntityRegistry;

    const asset::AssetRef kRock(asset::AssetGUID::fromValue(0x1955000000000001));
    const asset::AssetRef kTree(asset::AssetGUID::fromValue(0x1955000000000002));
    const asset::AssetRef kStone(asset::AssetGUID::fromValue(0x1955000000000003));
    const asset::AssetRef kMoss(asset::AssetGUID::fromValue(0x1955000000000004));

    struct TestScene
    {
        struct Init
        {
            Init() { EntityRegistry::init(); }
        } init;
        scene::SceneGraphSystem graph;

        TestScene() = default;
        ~TestScene()
        {
            graph.clearScene();
            EntityRegistry::getRegistry().destroy(graph.GetRoot().getHandle());
        }
        TestScene(const TestScene&) = delete;
        TestScene& operator=(const TestScene&) = delete;

        Entity add(const std::string& name, std::optional<Entity> parent = std::nullopt)
        {
            Entity entity(name);
            graph.addChild(parent ? *parent : graph.GetRoot(), entity);
            return entity;
        }

        Entity addMesh(const std::string& name, const asset::AssetRef& mesh, std::optional<Entity> parent = std::nullopt)
        {
            Entity entity = add(name, parent);
            entity.addComponent<components::MeshComponent>().meshRef = mesh;
            return entity;
        }
    };

    components::TransformComponent& transformOf(Entity entity)
    {
        return entity.getComponent<components::TransformComponent>();
    }

    json saved(Entity entity) { return serialization::SceneSerialization::serializeEntity(entity); }

    void checkSameMatrix(const glm::mat4& actual, const glm::mat4& expected)
    {
        for (int column = 0; column < 4; ++column)
        {
            for (int row = 0; row < 4; ++row)
            {
                CAPTURE(column);
                CAPTURE(row);
                CHECK(actual[column][row] == doctest::Approx(expected[column][row]).epsilon(0.0001));
            }
        }
    }

    struct Folder
    {
        fs::path dir;

        explicit Folder(const char* name)
        {
            std::error_code ec;
            fs::remove_all(fs::temp_directory_path() / name, ec);
            fs::create_directories(fs::temp_directory_path() / name);
            dir = fs::weakly_canonical(fs::temp_directory_path() / name);
        }
        ~Folder()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        Folder(const Folder&) = delete;
        Folder& operator=(const Folder&) = delete;

        std::string path(const char* file) const { return (dir / file).generic_string(); }

        std::string writeSector(const char* file, const std::vector<json>& entities) const
        {
            REQUIRE(world::WorldSectorSerialization::saveSectorFromEntityData(world::SectorCoord(0, 0), entities, {},
                                                                              path(file)));
            return path(file);
        }
    };

    // Keeps every triangle.
    const world::HLODTierConfig kExact{0, 1, 10.0f, 1.0f};
}

TEST_SUITE("HLODSource")
{
    TEST_CASE("VK-1955: a saved entity gives its mesh, its materials and its place")
    {
        TestScene s;
        Entity rock = s.addMesh("Rock", kRock);
        rock.getComponent<components::MeshComponent>().submeshIndex = 2;
        auto& material = rock.addComponent<components::MaterialComponent>();
        material.defaultMaterialRef = kStone;
        material.subMeshMaterials["moss"] = kMoss;
        material.subMeshMaterials["bare"] = asset::AssetRef::invalid();
        transformOf(rock).position = {10.0f, 2.0f, -30.0f};
        transformOf(rock).rotation = {20.0f, 110.0f, 5.0f};
        transformOf(rock).scale = {2.0f, 1.0f, 0.5f};

        const auto sources = world::collectHLODSources({saved(rock)});
        REQUIRE(sources.size() == 1);
        CHECK(sources[0].mesh == kRock);
        CHECK(sources[0].submeshIndex == 2);
        CHECK(sources[0].defaultMaterial == kStone);
        REQUIRE(sources[0].submeshMaterials.size() == 2);
        CHECK(sources[0].submeshMaterials.at("moss") == kMoss);
        CHECK_FALSE(sources[0].submeshMaterials.at("bare").isValid()); // an own material that is empty, as the renderer has it
        checkSameMatrix(sources[0].transform, transformOf(rock).getMatrix());

        CHECK(world::collectHLODSources({saved(s.addMesh("Whole", kRock))}).at(0).submeshIndex == -1);
    }

    TEST_CASE("VK-1955: a child stands where the scene draws it")
    {
        TestScene s;
        Entity house = s.add("House");
        transformOf(house).position = {100.0f, 0.0f, 50.0f};
        transformOf(house).rotation = {15.0f, 90.0f, 30.0f};
        transformOf(house).scale = {2.0f, 3.0f, 1.0f};
        Entity roof = s.addMesh("Roof", kRock, house);
        transformOf(roof).position = {1.0f, 4.0f, -2.0f};
        transformOf(roof).rotation = {0.0f, 45.0f, 10.0f};
        Entity chimney = s.addMesh("Chimney", kTree, roof);
        transformOf(chimney).position = {0.5f, 1.0f, 0.0f};

        const auto sources = world::collectHLODSources({saved(house)});
        REQUIRE(sources.size() == 2);
        const auto& registry = EntityRegistry::getRegistry();
        CHECK(sources[0].mesh == kRock);
        checkSameMatrix(sources[0].transform, scene::composeWorldMatrix(registry, roof.getHandle()));
        CHECK(sources[1].mesh == kTree);
        checkSameMatrix(sources[1].transform, scene::composeWorldMatrix(registry, chimney.getHandle()));
    }

    TEST_CASE("VK-1955: what the scene does not draw, or draws beside the proxy, is left out")
    {
        TestScene s;
        Entity root = s.addMesh("Root", kRock);
        Entity child = s.addMesh("Child", kTree, root);
        s.addMesh("Grandchild", kTree, child);
        REQUIRE(world::collectHLODSources({saved(root)}).size() == 3);

        SUBCASE("a child that is not active takes its own children with it")
        {
            child.getComponent<components::NameComponent>().isActive = false;
            CHECK(world::collectHLODSources({saved(root)}).size() == 1);
        }
        SUBCASE("a root that is not active")
        {
            root.getComponent<components::NameComponent>().isActive = false;
            CHECK(world::collectHLODSources({saved(root)}).empty());
        }
        SUBCASE("a root that is not static")
        {
            transformOf(root).isStatic = false;
            CHECK(world::collectHLODSources({saved(root)}).empty());
        }
        SUBCASE("a child follows its root, whatever its own flag says")
        {
            transformOf(child).isStatic = false;
            CHECK(world::collectHLODSources({saved(root)}).size() == 3);
        }
        SUBCASE("a root that never streams")
        {
            root.addComponent<components::StreamingPolicyComponent>().spatiallyLoaded = false;
            CHECK(world::collectHLODSources({saved(root)}).empty());
        }
        SUBCASE("a mesh component without a mesh")
        {
            child.getComponent<components::MeshComponent>().meshRef = asset::AssetRef::invalid();
            CHECK(world::collectHLODSources({saved(root)}).size() == 2);
        }
    }

    TEST_CASE("VK-1955: a damaged entity is left out, and the others are read")
    {
        TestScene s;
        const json good = saved(s.addMesh("Good", kRock));
        json bad = saved(s.addMesh("Bad", kTree));

        SUBCASE("a position that is text") { bad["transform"]["position"] = {"a", "b", "c"}; }
        SUBCASE("a place that is no number")
        {
            bad["transform"]["position"] = {std::numeric_limits<float>::infinity(), 0.0f, 0.0f};
        }
        SUBCASE("a mesh that is text") { bad["components"]["mesh"] = "tree"; }
        SUBCASE("not an object") { bad = json::array({1, 2}); }

        const auto sources = world::collectHLODSources({bad, good});
        REQUIRE(sources.size() == 1);
        CHECK(sources[0].mesh == kRock);
        CHECK(world::hlodSourceKeys({bad, good}) == world::hlodSourceKeys({good}));
    }

    TEST_CASE("VK-1955: the keys change with what a bake shows, and with nothing else")
    {
        TestScene s;
        Entity rock = s.addMesh("Rock", kRock);
        rock.addComponent<components::MaterialComponent>().defaultMaterialRef = kStone;
        Entity tree = s.addMesh("Tree", kTree);
        Entity leaf = s.addMesh("Leaf", kTree, tree);
        transformOf(tree).position = {5.0f, 0.0f, 0.0f};
        Entity lamp = s.add("Lamp");
        lamp.addComponent<components::PointLightComponent>();

        const auto keys = [&] { return world::hlodSourceKeys({saved(rock), saved(tree), saved(lamp)}); };
        const auto before = keys();
        REQUIRE(before.size() == 3);

        SUBCASE("a light, a name and the order do not matter")
        {
            lamp.getComponent<components::PointLightComponent>().color = {1.0f, 0.0f, 0.0f};
            transformOf(lamp).position = {9.0f, 9.0f, 9.0f};
            rock.getComponent<components::NameComponent>().name = "Boulder";
            CHECK(world::hlodSourceKeys({saved(lamp), saved(tree), saved(rock)}) == before);
        }
        SUBCASE("the path that is saved beside a GUID does not matter")
        {
            json moved = saved(rock);
            moved["components"]["mesh"]["meshRefPath"] = "C:/elsewhere/rock.vfMesh";
            CHECK(world::hlodSourceKeys({moved, saved(tree)}) == before);
        }
        SUBCASE("a place")
        {
            transformOf(rock).position.x = 0.25f;
            CHECK(keys() != before);
        }
        SUBCASE("the place of a parent")
        {
            transformOf(tree).rotation.y = 1.0f;
            CHECK(keys() != before);
        }
        SUBCASE("a mesh")
        {
            rock.getComponent<components::MeshComponent>().meshRef = kTree;
            CHECK(keys() != before);
        }
        SUBCASE("a submesh")
        {
            rock.getComponent<components::MeshComponent>().submeshIndex = 0;
            CHECK(keys() != before);
        }
        SUBCASE("a material")
        {
            rock.getComponent<components::MaterialComponent>().defaultMaterialRef = kMoss;
            CHECK(keys() != before);
        }
        SUBCASE("the material of a submesh")
        {
            rock.getComponent<components::MaterialComponent>().subMeshMaterials["moss"] = kMoss;
            CHECK(keys() != before);
        }
        SUBCASE("a switch")
        {
            leaf.getComponent<components::NameComponent>().isActive = false;
            CHECK(keys() != before);
        }
        SUBCASE("another parent")
        {
            json orphan = saved(tree);
            json child = orphan.at("children").at(0);
            orphan["children"] = json::array();
            CHECK(world::hlodSourceKeys({saved(rock), orphan, child}) != before);
        }
    }
}

TEST_SUITE("HLODGenerator")
{
    TEST_CASE("VK-1955: a bake holds the meshes of its sectors, where they stand")
    {
        const Folder folder("VertexForge_VK1955_Bake");
        TestScene s;
        hlod_test::writeBoxes(folder.path("crate.vfMesh"), {1.0f, 3.0f});
        const hlod_test::Asset crate(folder.path("crate.vfMesh"), resource::AssetType::Mesh);
        const hlod_test::Asset stone(folder.path("materials/stone.vfMat"), resource::AssetType::Material);

        Entity first = s.addMesh("Near", crate.ref);
        first.getComponent<components::MeshComponent>().submeshIndex = 0;
        first.addComponent<components::MaterialComponent>().defaultMaterialRef = stone.ref;
        transformOf(first).position = {150.0f, 5.0f, 50.0f};
        transformOf(first).rotation = {0.0f, 90.0f, 0.0f};
        transformOf(first).scale = {2.0f, 1.0f, 1.0f}; // two units long, along z after the turn

        const std::string output = folder.path("cell.vfHLOD");
        world::HLODFileData bake;

        SUBCASE("one entity")
        {
            REQUIRE(world::HLODGenerator{}.generateForCell({1, 0, 0}, {folder.writeSector("a.vfsector", {saved(first)})},
                                                           folder.dir.string(), kExact, output) ==
                    world::HLODBakeResult::Baked);
            REQUIRE(world::HLODSerialization::load(output, bake));
            CHECK(bake.header.cellX == 1);
            CHECK(bake.header.aabbMinX == doctest::Approx(149.0f));
            CHECK(bake.header.aabbMaxX == doctest::Approx(151.0f));
            CHECK(bake.header.aabbMinY == doctest::Approx(4.0f));
            CHECK(bake.header.aabbMaxY == doctest::Approx(6.0f));
            CHECK(bake.header.aabbMinZ == doctest::Approx(48.0f));
            CHECK(bake.header.aabbMaxZ == doctest::Approx(52.0f));
            REQUIRE(bake.submeshes.size() == 1);
            CHECK(bake.submeshes[0].lods[0].indexCount == 36);
            CHECK(bake.submeshes[0].materialPath == "materials/stone.vfMat");
        }
        SUBCASE("two sectors, one submesh per material")
        {
            Entity second = s.addMesh("Far", crate.ref); // both boxes, without a material
            transformOf(second).position = {250.0f, 0.0f, 50.0f};
            REQUIRE(world::HLODGenerator{}.generateForCell({0, 0, 1},
                                                           {folder.writeSector("a.vfsector", {saved(first)}),
                                                            folder.writeSector("b.vfsector", {saved(second)})},
                                                           folder.dir.string(), kExact, output) ==
                    world::HLODBakeResult::Baked);
            REQUIRE(world::HLODSerialization::load(output, bake));
            CHECK(bake.header.aabbMinX == doctest::Approx(149.0f));
            CHECK(bake.header.aabbMaxX == doctest::Approx(253.0f)); // the box of half size 3
            REQUIRE(bake.submeshes.size() == 2);
            const bool stoneFirst = !bake.submeshes[0].materialPath.empty();
            CHECK(bake.submeshes[stoneFirst ? 0 : 1].materialPath == "materials/stone.vfMat");
            CHECK(bake.submeshes[stoneFirst ? 1 : 0].materialPath.empty());
            CHECK(bake.submeshes[stoneFirst ? 1 : 0].lods[0].indexCount == 72);
        }
        SUBCASE("a sector with one box in it still has a shape")
        {
            const world::HLODTierConfig coarse{2, 4, 40.0f, 0.01f};
            REQUIRE(world::HLODGenerator{}.generateForCell({0, 0, 2}, {folder.writeSector("a.vfsector", {saved(first)})},
                                                           folder.dir.string(), coarse, output) ==
                    world::HLODBakeResult::Baked);
            REQUIRE(world::HLODSerialization::load(output, bake));
            REQUIRE(bake.submeshes.size() == 1);
            for (const auto& lod : bake.submeshes[0].lods)
                CHECK(lod.indexCount > 0);
        }
    }

    TEST_CASE("VK-1955: the meshlets that the renderer gets of a bake draw all of its geometry")
    {
        const Folder folder("VertexForge_VK1955_Meshlets");
        TestScene s;
        hlod_test::writeHills(folder.path("hills.vfMesh"), 32); // 2048 triangles, more than one meshlet holds
        const hlod_test::Asset hills(folder.path("hills.vfMesh"), resource::AssetType::Mesh);
        hlod_test::writeBoxes(folder.path("crate.vfMesh"), {1.0f});
        const hlod_test::Asset crate(folder.path("crate.vfMesh"), resource::AssetType::Mesh);
        const hlod_test::Asset stone(folder.path("stone.vfMat"), resource::AssetType::Material);

        Entity many = s.addMesh("Many", hills.ref);
        Entity one = s.addMesh("One", crate.ref);
        one.addComponent<components::MaterialComponent>().defaultMaterialRef = stone.ref;
        transformOf(one).position = {500.0f, 0.0f, 0.0f};
        const std::string output = folder.path("cell.vfHLOD");
        REQUIRE(world::HLODGenerator{}.generateForCell({0, 0, 0},
                                                       {folder.writeSector("a.vfsector", {saved(many), saved(one)})},
                                                       folder.dir.string(), kExact, output) ==
                world::HLODBakeResult::Baked);

        world::HLODFileData bake;
        REQUIRE(world::HLODSerialization::load(output, bake));
        const auto proxy = core::adapters::viewHLODMesh(output, bake); // what the renderer uploads
        REQUIRE(proxy.has_value());
        CHECK(proxy->meshKey == output);
        REQUIRE(proxy->submeshes.size() == 2);
        CHECK(proxy->submeshes[0].name != proxy->submeshes[1].name);
        const resource::MeshStreamHeader reserved = render::mesh::streamHeaderOf(*proxy);
        REQUIRE(reserved.numSubmeshes == 2);
        REQUIRE(reserved.submeshes.size() == 2);

        using Triangle = std::array<uint32_t, 3>;
        const auto fromSmallest = [](Triangle triangle) // the same triangle with the same winding
        {
            std::ranges::rotate(triangle, std::ranges::min_element(triangle));
            return triangle;
        };
        size_t mostMeshlets = 0;
        size_t smallerLevels = 0; // each LOD of its own size, or a wrong one would not be noticed here
        for (size_t part = 0; part < 2; ++part)
        {
            const render::mesh::InMemorySubmeshData& submesh = proxy->submeshes[part];
            const resource::SubmeshStreamInfo& room = reserved.submeshes[part];
            REQUIRE(submesh.meshlets);
            CHECK(room.name == submesh.name);
            CHECK(room.hasMeshletData);
            const resource::SubmeshMeshletData& data = *submesh.meshlets;
            for (uint32_t level = 0; level < world::HLOD_LOD_LEVELS; ++level)
            {
                CAPTURE(level);
                const render::mesh::InMemoryLODData& lod = submesh.lods[level];
                const resource::LODMeshletInfo& range = data.lodLevels[level];
                REQUIRE(lod.vertexCount > 0);
                REQUIRE(lod.indexCount > 0);
                REQUIRE(range.meshletCount > 0);
                CHECK(room.lods[level].vertexCount == lod.vertexCount);
                CHECK(room.lods[level].indexCount == lod.indexCount);
                CHECK(room.meshletLods[level].meshletCount == range.meshletCount);
                CHECK(room.meshletLods[level].vertexIndexCount == range.vertexDataCount);
                CHECK(room.meshletLods[level].primitiveCount == range.primitiveDataCount);
                mostMeshlets = std::max<size_t>(mostMeshlets, range.meshletCount);
                smallerLevels += level > 0 && lod.vertexCount < submesh.lods[level - 1].vertexCount;

                std::vector<Triangle> expected;
                for (uint32_t i = 0; i < lod.indexCount; i += 3)
                {
                    const uint32_t* index = lod.indices + i;
                    REQUIRE(std::max({index[0], index[1], index[2]}) < lod.vertexCount);
                    expected.push_back(fromSmallest({index[0], index[1], index[2]}));
                }

                std::vector<Triangle> drawn;
                for (uint32_t m = 0; m < range.meshletCount; ++m)
                {
                    const resource::Meshlet& meshlet = data.meshlets[range.meshletOffset + m];
                    const auto& piece = meshlet.descriptor;
                    CHECK(piece.primitiveCount > 0);
                    CHECK(piece.vertexCount <= resource::MAX_MESHLET_VERTICES);
                    CHECK(piece.primitiveCount <= resource::MAX_MESHLET_PRIMITIVES);
                    REQUIRE(piece.vertexOffset + piece.vertexCount <= range.vertexDataCount);
                    REQUIRE(piece.primitiveOffset + piece.primitiveCount <= range.primitiveDataCount);

                    const uint32_t* meshletVertices = &data.meshletVertices[range.vertexDataOffset + piece.vertexOffset];
                    const glm::vec4& sphere = meshlet.bounds.boundingSphere;
                    for (uint32_t v = 0; v < piece.vertexCount; ++v)
                    {
                        REQUIRE(meshletVertices[v] < lod.vertexCount);
                        const glm::vec3 position = lod.vertices[meshletVertices[v]].position;
                        CHECK(glm::distance(position, glm::vec3(sphere)) <= sphere.w * 1.001f);
                    }
                    for (uint32_t p = 0; p < piece.primitiveCount; ++p)
                    {
                        const uint32_t packed =
                            data.meshletPrimitives[range.primitiveDataOffset + piece.primitiveOffset + p];
                        REQUIRE(std::max({packed & 0xFF, packed >> 8 & 0xFF, packed >> 16 & 0xFF}) < piece.vertexCount);
                        drawn.push_back(fromSmallest({meshletVertices[packed & 0xFF], meshletVertices[packed >> 8 & 0xFF],
                                                      meshletVertices[packed >> 16 & 0xFF]}));
                    }
                }
                std::ranges::sort(expected);
                std::ranges::sort(drawn);
                CHECK(drawn == expected);
            }
        }
        CHECK(mostMeshlets > 1);
        CHECK(smallerLevels == 3); // of the hills
    }

    TEST_CASE("VK-1955: a bake that is empty or fails leaves the old file alone")
    {
        const Folder folder("VertexForge_VK1955_NoBake");
        TestScene s;
        const std::string output = folder.path("cell.vfHLOD");
        world::HLODFileData old;
        old.header.cellX = 77;
        REQUIRE(world::HLODSerialization::save(output, old));

        Entity lamp = s.add("Lamp");
        lamp.addComponent<components::PointLightComponent>();
        const std::string lampSector = folder.writeSector("lamp.vfsector", {saved(lamp)});
        const auto generate = [&](const std::vector<std::string>& sectors)
        {
            return world::HLODGenerator{}.generateForCell({0, 0, 1}, sectors, folder.dir.string(), kExact, output);
        };

        CHECK(generate({lampSector}) == world::HLODBakeResult::Empty);
        CHECK(generate({lampSector, folder.path("missing.vfsector")}) == world::HLODBakeResult::Failed);

        const hlod_test::Asset lost(folder.path("lost.vfMesh"), resource::AssetType::Mesh); // has no file
        CHECK(generate({folder.writeSector("lost.vfsector", {saved(s.addMesh("Lost", lost.ref))})}) ==
              world::HLODBakeResult::Failed);

        world::HLODFileHeader header;
        REQUIRE(world::HLODSerialization::readHeader(output, header));
        CHECK(header.cellX == 77);
    }
}

TEST_SUITE("HLODProxy")
{
    TEST_CASE("VK-1955: a proxy with fewer levels of detail offers only the levels that it has")
    {
        world::HLODFileData bake = hlod_test::triangleBake(); // only the finest level
        const auto proxy = core::adapters::viewHLODMesh("proxy", bake);
        REQUIRE(proxy.has_value());
        const resource::SubmeshStreamInfo room = render::mesh::streamHeaderOf(*proxy).submeshes.at(0);

        // The renderer makes a level available when it has uploaded geometry for it.
        CHECK(proxy->submeshes[0].lods[0].vertexCount == 3);
        CHECK(room.meshletLods[0].meshletCount == 1);
        for (uint32_t level = 1; level < world::HLOD_LOD_LEVELS; ++level)
        {
            CAPTURE(level);
            CHECK(proxy->submeshes[0].lods[level].vertexCount == 0);
            CHECK(room.lods[level].vertexCount == 0);
            CHECK(room.meshletLods[level].meshletCount == 0);
        }

        bake.submeshes[0].lods[0].vertexOffset = 1; // reaches past the vertices
        CHECK_FALSE(core::adapters::viewHLODMesh("proxy", bake).has_value());
        CHECK_FALSE(core::adapters::viewHLODMesh("proxy", world::HLODFileData{}).has_value());
    }

    TEST_CASE("VK-1955: a proxy entity names the geometry that was uploaded for it")
    {
        TestScene s;
        const std::string key = "C:/project/cell_0_0_hlod1.vfHLOD";
        const world::HLODCellCoord cell(0, 0, 1);
        world::HLODFileData bake;
        bake.header.submeshCount = 1;
        bake.submeshes.resize(1);

        world::HLODProxyManager proxies;
        proxies.loadProxyFromData(cell, key, bake);
        SUBCASE("") {}
        SUBCASE("released and loaded again before the next frame")
        {
            proxies.unloadProxy(cell, s.graph);
            proxies.loadProxyFromData(cell, key, bake);
        }
        proxies.update(s.graph, 0.0f);

        const auto* proxy = proxies.getProxy(cell);
        REQUIRE(proxy != nullptr);
        REQUIRE(proxy->entities.size() == 1);
        Entity entity = proxy->entities[0];
        CHECK(entity.getComponent<components::MeshComponent>().meshRef.isValid());
        CHECK(entity.getComponent<components::MeshComponent>().meshRef.resolve() == key);
        proxies.unloadAll(s.graph);
    }

    TEST_CASE("VK-1955: a proxy is not hidden by the draw distance of meshes, and no part of it borrows a material")
    {
        TestScene s;
        const hlod_test::Asset stone("C:/project/stone.vfMat", resource::AssetType::Material);
        world::HLODFileData bake;
        bake.header.submeshCount = 2;
        bake.submeshes.resize(2);
        bake.submeshes[0].materialPath = "C:/project/stone.vfMat";

        world::HLODProxyManager proxies;
        const world::HLODCellCoord cell(0, 0, 0);
        proxies.loadProxyFromData(cell, "C:/project/cell.vfHLOD", bake);
        proxies.update(s.graph, 0.0f);

        Entity entity = proxies.getProxy(cell)->entities.at(0);
        const auto& material = entity.getComponent<components::MaterialComponent>();
        CHECK(material.getMaterialForSubmesh("hlod_0") == stone.ref);
        CHECK_FALSE(material.getMaterialForSubmesh("hlod_1").isValid());
        // 0 is the limit of the category, 500 m in the preset Low. The square has to fit a float.
        const float distance = entity.getComponent<components::MeshComponent>().maxDrawDistance;
        CHECK(distance > 1.0e6f);
        CHECK(std::isfinite(distance * distance));
        proxies.unloadAll(s.graph);
    }
}
