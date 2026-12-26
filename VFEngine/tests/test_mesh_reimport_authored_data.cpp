#include <doctest.h>

#include <animator/IKTypes.hpp>
#include <animator/SocketTypes.hpp>
#include <config/Config.hpp>
#include <controllers/Import.hpp>
#include <registry/builtin/BuiltinImporters.hpp>
#include <resource/MeshStreamHandle.hpp>
#include <resource/Types.hpp>
#include <types/MeshAuthoredData.hpp>
#include <types/MeshIKChainWriter.hpp>
#include <types/MeshSocketWriter.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// Sockets and IK chains are authored in the editor and stored in the .vfMesh. A reimport rewrote the file from
// the source model alone, so it dropped them.

namespace
{
    namespace fs = std::filesystem;
    using animator::SocketDefinition;
    using animator::ik::IKChainConfig;

    constexpr const char* cubeObj =
        "o Cube\n"
        "v -1 -1 -1\nv 1 -1 -1\nv 1 1 -1\nv -1 1 -1\n"
        "v -1 -1 1\nv 1 -1 1\nv 1 1 1\nv -1 1 1\n"
        "vt 0 0\n"
        "vn 0 0 -1\nvn 0 0 1\nvn 0 -1 0\nvn 0 1 0\nvn -1 0 0\nvn 1 0 0\n"
        "f 1/1/1 4/1/1 3/1/1 2/1/1\n"
        "f 5/1/2 6/1/2 7/1/2 8/1/2\n"
        "f 1/1/3 2/1/3 6/1/3 5/1/3\n"
        "f 4/1/4 8/1/4 7/1/4 3/1/4\n"
        "f 1/1/5 5/1/5 8/1/5 4/1/5\n"
        "f 2/1/6 3/1/6 7/1/6 6/1/6\n";

    constexpr const char* twoMeshObj =
        "o TriA\n"
        "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n"
        "vn 0 0 1\n"
        "f 1/1/1 2/2/1 3/3/1\n"
        "o TriB\n"
        "v 2 0 0\nv 3 0 0\nv 2 1 0\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n"
        "vn 0 0 1\n"
        "f 4/4/2 5/5/2 6/6/2\n";

    // One triangle skinned to one joint, called @BONE@ here (test_mesh_import.cpp's skinned fixture).
    constexpr const char* skinnedDae = R"dae(<?xml version="1.0"?><COLLADA xmlns="http://www.collada.org/2005/11/COLLADASchema" version="1.4.1">
  <asset><unit name="meter" meter="1"/><up_axis>Y_UP</up_axis></asset>
  <library_geometries>
    <geometry id="Tri" name="Tri"><mesh>
      <source id="Tri-positions">
        <float_array id="Tri-positions-array" count="9">0 0 0  1 0 0  0 1 0</float_array>
        <technique_common><accessor source="#Tri-positions-array" count="3" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <source id="Tri-normals">
        <float_array id="Tri-normals-array" count="9">0 0 1  0 0 1  0 0 1</float_array>
        <technique_common><accessor source="#Tri-normals-array" count="3" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <vertices id="Tri-vertices"><input semantic="POSITION" source="#Tri-positions"/></vertices>
      <triangles count="1">
        <input semantic="VERTEX" source="#Tri-vertices" offset="0"/>
        <input semantic="NORMAL" source="#Tri-normals" offset="1"/>
        <p>0 0 1 1 2 2</p>
      </triangles>
    </mesh></geometry>
  </library_geometries>
  <library_controllers>
    <controller id="Tri-skin">
      <skin source="#Tri">
        <bind_shape_matrix>1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1</bind_shape_matrix>
        <source id="skin-joints">
          <Name_array id="skin-joints-array" count="1">@BONE@</Name_array>
          <technique_common><accessor source="#skin-joints-array" count="1" stride="1">
            <param name="JOINT" type="Name"/>
          </accessor></technique_common>
        </source>
        <source id="skin-poses">
          <float_array id="skin-poses-array" count="16">1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1</float_array>
          <technique_common><accessor source="#skin-poses-array" count="1" stride="16">
            <param name="TRANSFORM" type="float4x4"/>
          </accessor></technique_common>
        </source>
        <source id="skin-weights">
          <float_array id="skin-weights-array" count="1">1</float_array>
          <technique_common><accessor source="#skin-weights-array" count="1" stride="1">
            <param name="WEIGHT" type="float"/>
          </accessor></technique_common>
        </source>
        <joints>
          <input semantic="JOINT" source="#skin-joints"/>
          <input semantic="INV_BIND_MATRIX" source="#skin-poses"/>
        </joints>
        <vertex_weights count="3">
          <input semantic="JOINT" source="#skin-joints" offset="0"/>
          <input semantic="WEIGHT" source="#skin-weights" offset="1"/>
          <vcount>1 1 1</vcount>
          <v>0 0 0 0 0 0</v>
        </vertex_weights>
      </skin>
    </controller>
  </library_controllers>
  <library_visual_scenes><visual_scene id="Scene" name="Scene">
    <node id="@BONE@" name="@BONE@" sid="@BONE@" type="JOINT"><matrix sid="transform">1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1</matrix></node>
    <node id="MeshNode" name="MeshNode">@INSTANCE@</node>
  </visual_scene></library_visual_scenes>
  <scene><instance_visual_scene url="#Scene"/></scene>
</COLLADA>)dae";

    void replaceAll(std::string& text, std::string_view from, std::string_view to)
    {
        for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
            text.replace(at, from.size(), to);
    }

    std::string skinnedModel(std::string_view bone)
    {
        std::string dae = skinnedDae;
        replaceAll(dae, "@INSTANCE@",
                   R"(<instance_controller url="#Tri-skin"><skeleton>#@BONE@</skeleton></instance_controller>)");
        replaceAll(dae, "@BONE@", bone);
        return dae;
    }

    // The same model with its mesh no longer bound to the skeleton.
    std::string unskinnedModel()
    {
        std::string dae = skinnedDae;
        replaceAll(dae, "@INSTANCE@", R"(<instance_geometry url="#Tri"/>)");
        replaceAll(dae, "@BONE@", "Hand");
        return dae;
    }

    struct ModelProject
    {
        fs::path dir;

        explicit ModelProject(const char* name) : dir(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
        }
        ~ModelProject()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        ModelProject(const ModelProject&) = delete;
        ModelProject& operator=(const ModelProject&) = delete;

        // The first call is an import, every later one of the same file a reimport.
        void import(const char* file, std::string_view source, bool combineMeshes = false, bool fracture = false) const
        {
            const fs::path path = dir / file;
            std::ofstream(path, std::ios::binary) << source;

            import::builtin::ensureRegistered();
            controllers::Import::setLocation(dir.string());
            importConfig::ImportConfig config;
            config.customOptions["combineMeshes"] = combineMeshes;
            if (fracture)
            {
                config.customOptions["generateFractureData"] = true;
                config.customOptions["fractureFragmentCount"] = int32_t{6};
                config.customOptions["fractureRandomSeed"] = int32_t{7};
            }
            const auto result = controllers::Import::importFiles({importConfig::ImportFiles(path.string(), config)});
            CHECK(result.failureCount == 0);
            CHECK(result.successCount > 0);
        }

        std::string mesh(const char* stem) const { return (dir / (std::string(stem) + ".vfMesh")).string(); }

        resource::SkeletonData load(const char* stem) const
        {
            REQUIRE(fs::exists(mesh(stem)));
            const auto stream = resource::MeshStreamResource::openStream(mesh(stem));
            REQUIRE(stream != nullptr);
            resource::SkeletonData skeleton;
            REQUIRE((stream->hasSkeletonData() ? stream->readSkeleton(skeleton) : stream->readSockets(skeleton)));
            return skeleton;
        }
    };

    SocketDefinition makeSocket(std::string name, std::string bone, float z)
    {
        SocketDefinition socket;
        socket.name = std::move(name);
        socket.targetBoneName = std::move(bone);
        socket.localPosition = {0.0f, 0.5f, z};
        socket.localRotation = {0.0f, 1.0f, 0.0f, 0.0f}; // w, x, y, z: half a turn about X
        return socket;
    }

    IKChainConfig makeChain(std::string name, std::string bone)
    {
        IKChainConfig chain;
        chain.chainName = std::move(name);
        chain.tipBoneName = bone;
        chain.chainBoneNames = {std::move(bone)};
        chain.constraints.resize(1);
        chain.constraints[0].type = animator::ik::JointConstraintType::Hinge;
        chain.constraints[0].hingeAxis = {1.0f, 0.0f, 0.0f};
        chain.weight = 0.25f;
        chain.enabled = false;
        return chain;
    }

    void checkSocket(const SocketDefinition& socket, const char* name, const char* bone, int32_t boneIndex, float z)
    {
        CAPTURE(name);
        CHECK(socket.name == name);
        CHECK(socket.targetBoneName == bone);
        CHECK(socket.boneIndex == boneIndex);
        CHECK(socket.localPosition.y == doctest::Approx(0.5f));
        CHECK(socket.localPosition.z == doctest::Approx(z));
        CHECK(socket.localRotation.x == doctest::Approx(1.0f));
    }

    void checkArmChain(const resource::SkeletonData& skeleton)
    {
        REQUIRE(skeleton.ikChains.size() == 1);
        const IKChainConfig& chain = skeleton.ikChains[0];
        CHECK(chain.chainName == "Arm");
        CHECK(chain.tipBoneName == "Hand");
        CHECK(chain.chainBoneNames == std::vector<std::string>{"Hand"});
        REQUIRE(chain.constraints.size() == 1);
        CHECK(chain.constraints[0].type == animator::ik::JointConstraintType::Hinge);
        CHECK(chain.constraints[0].hingeAxis.x == doctest::Approx(1.0f));
        CHECK(chain.weight == doctest::Approx(0.25f));
        CHECK_FALSE(chain.enabled);
    }
}

TEST_SUITE("MeshReimportAuthoredData")
{
    TEST_CASE("a reimport of a static mesh keeps its sockets, in every output layout")
    {
        const ModelProject project("VertexForge_ReimportSockets_Static");
        const char* stem = "cube";
        bool combine = false;
        bool fracture = false;
        SUBCASE("one file per mesh") {}
        SUBCASE("combined") { combine = true; }
        SUBCASE("fractured")
        {
            fracture = true;
            stem = "cube_fractured";
        }

        project.import("cube.obj", cubeObj, combine, fracture);
        CHECK(project.load(stem).sockets.empty()); // a first import has nothing to keep

        REQUIRE(types::MeshSocketWriter::saveSocketsToMesh(
            project.mesh(stem), {makeSocket("Muzzle", "", 2.0f), makeSocket("Eject", "", -1.0f)}));
        project.import("cube.obj", cubeObj, combine, fracture);

        const auto skeleton = project.load(stem);
        CHECK(skeleton.bones.empty());
        REQUIRE(skeleton.sockets.size() == 2);
        checkSocket(skeleton.sockets[0], "Muzzle", "", -1, 2.0f);
        checkSocket(skeleton.sockets[1], "Eject", "", -1, -1.0f);
    }

    TEST_CASE("every mesh of a split model keeps its own sockets")
    {
        const ModelProject project("VertexForge_ReimportSockets_Split");
        project.import("pair.obj", twoMeshObj);
        REQUIRE(types::MeshSocketWriter::saveSocketsToMesh(project.mesh("pair_TriA"), {makeSocket("OnA", "", 1.0f)}));

        project.import("pair.obj", twoMeshObj);

        const auto a = project.load("pair_TriA");
        REQUIRE(a.sockets.size() == 1);
        checkSocket(a.sockets[0], "OnA", "", -1, 1.0f);
        CHECK(project.load("pair_TriB").sockets.empty()); // not A's: the skeleton is shared by both files
    }

    TEST_CASE("a skinned mesh keeps its sockets and IK chains, matched by bone name")
    {
        const ModelProject project("VertexForge_ReimportSockets_Skinned");
        project.import("arm.dae", skinnedModel("Hand"));
        {
            const auto fresh = project.load("arm");
            REQUIRE(fresh.bones.size() == 1);
            CHECK(fresh.bones[0].name == "Hand");
            CHECK(fresh.sockets.empty());
            CHECK(fresh.ikChains.empty());
        }
        REQUIRE(types::MeshSocketWriter::saveSocketsToMesh(
            project.mesh("arm"), {makeSocket("Grip", "Hand", 2.0f), makeSocket("Label", "", 3.0f)}));
        REQUIRE(types::MeshIKChainWriter::saveIKChainsToMesh(project.mesh("arm"), {makeChain("Arm", "Hand")}));

        project.import("arm.dae", skinnedModel("Hand"));
        {
            const auto same = project.load("arm");
            REQUIRE(same.sockets.size() == 2);
            checkSocket(same.sockets[0], "Grip", "Hand", 0, 2.0f);
            checkSocket(same.sockets[1], "Label", "", -1, 3.0f);
            checkArmChain(same);
        }

        // The bone is gone: both stay in the file, attached to nothing.
        project.import("arm.dae", skinnedModel("Wrist"));
        {
            const auto renamed = project.load("arm");
            REQUIRE(renamed.bones.size() == 1);
            CHECK(renamed.bones[0].name == "Wrist");
            REQUIRE(renamed.sockets.size() == 2);
            checkSocket(renamed.sockets[0], "Grip", "Hand", -1, 2.0f);
            checkSocket(renamed.sockets[1], "Label", "", -1, 3.0f);
            checkArmChain(renamed);
        }

        // It is back, and so are they.
        project.import("arm.dae", skinnedModel("Hand"));
        {
            const auto back = project.load("arm");
            REQUIRE(back.sockets.size() == 2);
            checkSocket(back.sockets[0], "Grip", "Hand", 0, 2.0f);
            checkArmChain(back);
        }

        // A static .vfMesh holds sockets but no IK chains.
        project.import("arm.dae", unskinnedModel());
        {
            const auto unskinned = project.load("arm");
            CHECK(unskinned.bones.empty());
            REQUIRE(unskinned.sockets.size() == 2);
            checkSocket(unskinned.sockets[0], "Grip", "Hand", -1, 2.0f);
            checkSocket(unskinned.sockets[1], "Label", "", -1, 3.0f);
            CHECK(unskinned.ikChains.empty());
        }
    }

    TEST_CASE("an old file that cannot be read does not stop the reimport")
    {
        const ModelProject project("VertexForge_ReimportSockets_Unreadable");
        std::ofstream(project.mesh("cube"), std::ios::binary) << "not a mesh";

        project.import("cube.obj", cubeObj);

        CHECK(project.load("cube").sockets.empty());
    }

    TEST_CASE("everything a reimport cannot attach is named")
    {
        resource::SkeletonData old;
        old.sockets = {makeSocket("Grip", "Hand", 0.0f), makeSocket("Holster", "Hip", 0.0f), makeSocket("Label", "", 0.0f)};
        old.ikChains = {makeChain("Arm", "Hand"), makeChain("Leg", "Foot")};
        old.ikChains[0].chainBoneNames = {"Shoulder", "Elbow", "Hand"};

        types::ExtractedSkeleton skeleton;
        SUBCASE("bones that are gone")
        {
            skeleton.hasSkinning = true;
            skeleton.boneNameToIndex = {{"Hip", 0u}, {"Foot", 1u}, {"Shoulder", 2u}};
            const std::vector<std::string> problems = types::carryOverAuthoredData(old, skeleton);
            REQUIRE(problems.size() == 2);
            CHECK(problems[0] == "socket 'Grip' follows no bone any more: the new mesh has no bone 'Hand'");
            CHECK(problems[1] == "IK chain 'Arm' does nothing now: the new mesh has no bone 'Elbow', 'Hand'");
            CHECK(skeleton.sockets.size() == 3);
            CHECK(skeleton.ikChains.size() == 2);
        }
        SUBCASE("no skeleton at all")
        {
            const std::vector<std::string> problems = types::carryOverAuthoredData(old, skeleton);
            REQUIRE(problems.size() == 4);
            CHECK(problems[0] == "socket 'Grip' follows no bone any more: the new mesh has no bone 'Hand'");
            CHECK(problems[1] == "socket 'Holster' follows no bone any more: the new mesh has no bone 'Hip'");
            CHECK(problems[2] == "IK chain 'Arm' is lost: the new mesh has no skeleton");
            CHECK(problems[3] == "IK chain 'Leg' is lost: the new mesh has no skeleton");
            CHECK(skeleton.sockets.size() == 3);
            CHECK(skeleton.ikChains.empty());
        }
        SUBCASE("a first import")
        {
            // The split writer reuses one skeleton for all its files, so what the last file left must go.
            skeleton.sockets = old.sockets;
            skeleton.ikChains = old.ikChains;
            CHECK(types::carryOverAuthoredData({}, skeleton).empty());
            CHECK(skeleton.sockets.empty());
            CHECK(skeleton.ikChains.empty());
        }
    }
}
