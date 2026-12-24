#include <doctest.h>
#include <controllers/Import.hpp>
#include <registry/builtin/BuiltinImporters.hpp>
#include <config/Config.hpp>
#include <asset/AssetMetadataSerializer.hpp>
#include <resource/AnimationResource.hpp>
#include <resource/AssetTypes.hpp>
#include <resource/MeshStreamHandle.hpp>
#include <types/AnimationEventWriter.hpp>

#include <cstdint>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

// ============================================================
// Multi-mesh import layouts (Import.dll)
//
// Driven end-to-end through the public controllers::Import facade. Split mode
// preserves the existing one-asset-per-mesh behavior. Opt-in combined mode
// emits one multi-submesh asset that one MeshComponent can render in full.
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    // Two distinct objects -> Assimp's OBJ importer yields two aiMeshes.
    // OBJ vertex/uv/normal indices are global and 1-based across the file.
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

    constexpr const char* oneMeshObj =
        "o Solo\n"
        "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n"
        "vn 0 0 1\n"
        "f 1/1/1 2/2/1 3/3/1\n";

    // One geometry instanced by two nodes. The second instance is mirrored,
    // exercising accumulated transforms, duplicate-name disambiguation, and
    // winding correction in combined mode.
    constexpr const char* transformedInstancesDae = R"dae(<?xml version="1.0"?><COLLADA xmlns="http://www.collada.org/2005/11/COLLADASchema" version="1.4.1">
  <asset><unit name="meter" meter="1"/><up_axis>Y_UP</up_axis></asset>
  <library_geometries>
    <geometry id="SharedTri" name="SharedTri"><mesh>
      <source id="SharedTri-positions">
        <float_array id="SharedTri-positions-array" count="9">0 0 0  1 0 0  0 1 0</float_array>
        <technique_common><accessor source="#SharedTri-positions-array" count="3" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <source id="SharedTri-normals">
        <float_array id="SharedTri-normals-array" count="9">0 0 1  0 0 1  0 0 1</float_array>
        <technique_common><accessor source="#SharedTri-normals-array" count="3" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <vertices id="SharedTri-vertices"><input semantic="POSITION" source="#SharedTri-positions"/></vertices>
      <triangles count="1">
        <input semantic="VERTEX" source="#SharedTri-vertices" offset="0"/>
        <input semantic="NORMAL" source="#SharedTri-normals" offset="1"/>
        <p>0 0 1 1 2 2</p>
      </triangles>
    </mesh></geometry>
  </library_geometries>
  <library_visual_scenes><visual_scene id="Scene" name="Scene">
    <node id="InstanceA" name="InstanceA"><translate sid="location">10 0 0</translate><instance_geometry url="#SharedTri"/></node>
    <node id="InstanceB" name="InstanceB"><matrix>-1 0 0 20  0 1 0 0  0 0 1 0  0 0 0 1</matrix><instance_geometry url="#SharedTri"/></node>
  </visual_scene></library_visual_scenes>
  <scene><instance_visual_scene url="#Scene"/></scene>
</COLLADA>)dae";

    // Two objects with two distinct named materials (via a companion .mtl). Combined
    // mode buckets by material => exactly two sections named "Red" and "Blue".
    constexpr const char* twoMaterialMtl =
        "newmtl Red\nKd 1 0 0\n"
        "newmtl Blue\nKd 0 0 1\n";

    constexpr const char* twoMaterialObj =
        "mtllib twomat.mtl\n"
        "o TriA\n"
        "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n"
        "vn 0 0 1\n"
        "usemtl Red\n"
        "f 1/1/1 2/2/1 3/3/1\n"
        "o TriB\n"
        "v 2 0 0\nv 3 0 0\nv 2 1 0\n"
        "vt 0 0\nvt 1 0\nvt 0 1\n"
        "vn 0 0 1\n"
        "usemtl Blue\n"
        "f 4/4/2 5/5/2 6/6/2\n";

    // SharedTri weighted 100% to a single joint "Bone" via a skin controller. HasBones()
    // is true, so the static-combine gate rejects it and the importer falls back to
    // split output (the only path that writes a real skeleton).
    constexpr const char* skinnedTriDae = R"dae(<?xml version="1.0"?><COLLADA xmlns="http://www.collada.org/2005/11/COLLADASchema" version="1.4.1">
  <asset><unit name="meter" meter="1"/><up_axis>Y_UP</up_axis></asset>
  <library_geometries>
    <geometry id="SharedTri" name="SharedTri"><mesh>
      <source id="SharedTri-positions">
        <float_array id="SharedTri-positions-array" count="9">0 0 0  1 0 0  0 1 0</float_array>
        <technique_common><accessor source="#SharedTri-positions-array" count="3" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <source id="SharedTri-normals">
        <float_array id="SharedTri-normals-array" count="9">0 0 1  0 0 1  0 0 1</float_array>
        <technique_common><accessor source="#SharedTri-normals-array" count="3" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <vertices id="SharedTri-vertices"><input semantic="POSITION" source="#SharedTri-positions"/></vertices>
      <triangles count="1">
        <input semantic="VERTEX" source="#SharedTri-vertices" offset="0"/>
        <input semantic="NORMAL" source="#SharedTri-normals" offset="1"/>
        <p>0 0 1 1 2 2</p>
      </triangles>
    </mesh></geometry>
  </library_geometries>
  <library_controllers>
    <controller id="SharedTri-skin">
      <skin source="#SharedTri">
        <bind_shape_matrix>1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1</bind_shape_matrix>
        <source id="skin-joints">
          <Name_array id="skin-joints-array" count="1">Bone</Name_array>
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
    <node id="Bone" name="Bone" sid="Bone" type="JOINT"><matrix sid="transform">1 0 0 0 0 1 0 0 0 0 1 0 0 0 0 1</matrix></node>
    <node id="SkinnedNode" name="SkinnedNode">
      <instance_controller url="#SharedTri-skin"><skeleton>#Bone</skeleton></instance_controller>
    </node>
  </visual_scene></library_visual_scenes>
  <scene><instance_visual_scene url="#Scene"/></scene>
</COLLADA>)dae";

    fs::path makeScratchDir(const char* name)
    {
        fs::path dir = fs::temp_directory_path() / name;
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        return dir;
    }

    std::string makeAnimatedInstancesDae()
    {
        constexpr std::string_view animationLibrary = R"dae(
  <library_animations>
    <animation id="InstanceA-location-animation">
      <source id="InstanceA-location-input">
        <float_array id="InstanceA-location-input-array" count="2">0 1</float_array>
        <technique_common><accessor source="#InstanceA-location-input-array" count="2">
          <param name="TIME" type="float"/>
        </accessor></technique_common>
      </source>
      <source id="InstanceA-location-output">
        <float_array id="InstanceA-location-output-array" count="6">10 0 0  11 0 0</float_array>
        <technique_common><accessor source="#InstanceA-location-output-array" count="2" stride="3">
          <param name="X" type="float"/><param name="Y" type="float"/><param name="Z" type="float"/>
        </accessor></technique_common>
      </source>
      <source id="InstanceA-location-interpolation">
        <Name_array id="InstanceA-location-interpolation-array" count="2">LINEAR LINEAR</Name_array>
        <technique_common><accessor source="#InstanceA-location-interpolation-array" count="2">
          <param name="INTERPOLATION" type="Name"/>
        </accessor></technique_common>
      </source>
      <sampler id="InstanceA-location-sampler">
        <input semantic="INPUT" source="#InstanceA-location-input"/>
        <input semantic="OUTPUT" source="#InstanceA-location-output"/>
        <input semantic="INTERPOLATION" source="#InstanceA-location-interpolation"/>
      </sampler>
      <channel source="#InstanceA-location-sampler" target="InstanceA/location"/>
    </animation>
  </library_animations>
)dae";

        std::string document = transformedInstancesDae;
        const size_t insertionPoint = document.find("<library_visual_scenes>");
        REQUIRE(insertionPoint != std::string::npos);
        document.insert(insertionPoint, animationLibrary);
        return document;
    }

    void writeText(const fs::path& path, std::string_view text)
    {
        std::ofstream out(path, std::ios::binary);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    // Reads the uint32 numMeshes field of the .vfMesh header. Layout
    // (see writeFileHeader in Mesh.cpp): uint8 fileType, uint32 major,
    // uint32 minor, uint32 patch, uint32 numMeshes, ... => offset 13.
    uint32_t readHeaderNumMeshes(const fs::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        REQUIRE(in.good());
        in.seekg(13, std::ios::beg);
        unsigned char b[4] = {};
        in.read(reinterpret_cast<char*>(b), 4);
        REQUIRE(in.gcount() == 4);
        return static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
               (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
    }

    controllers::ImportResult importModel(const fs::path& dir, const fs::path& src, bool combineMeshes = false)
    {
        import::builtin::ensureRegistered();
        controllers::Import::setLocation(dir.string());
        importConfig::ImportConfig config;
        config.customOptions["combineMeshes"] = combineMeshes;
        return controllers::Import::importFiles({importConfig::ImportFiles(src.string(), config)});
    }

    controllers::ImportResult importAnimationOnly(const fs::path& dir, const fs::path& src)
    {
        import::builtin::ensureRegistered();
        controllers::Import::setLocation(dir.string());
        importConfig::ImportConfig config;
        config.customOptions["animationOnly"] = true;
        return controllers::Import::importFiles({importConfig::ImportFiles(src.string(), config)});
    }

    std::vector<const controllers::ImportFileResult*> resultsOfType(const controllers::ImportResult& result,
                                                                    resource::AssetType type)
    {
        std::vector<const controllers::ImportFileResult*> matches;
        for (const auto& fileResult : result.fileResults)
        {
            if (fileResult.assetType == type)
                matches.push_back(&fileResult);
        }
        return matches;
    }

    // A clip extracted from `<stem>.<ext>` is <stem>_<take>.vfAnim, typed Animation in both
    // the result and its .vfmeta sidecar, and readable by the clip-summary reader.
    void checkClipResult(const controllers::ImportFileResult& clip, std::string_view sourceStem)
    {
        CAPTURE(clip.outputPath);
        CHECK(clip.success);
        CHECK(clip.assetType == resource::AssetType::Animation);
        CHECK(fs::path(clip.outputPath).extension() == "." + FileExtension::animation);
        REQUIRE(fs::exists(clip.outputPath));
        CHECK(fs::path(clip.outputPath).stem().string().rfind(std::string(sourceStem) + "_", 0) == 0);

        fs::path meta = clip.outputPath;
        meta += "." + FileExtension::assetMeta;
        const auto metadata = asset::AssetMetadataSerializer::load(meta);
        REQUIRE(metadata.has_value());
        CHECK(metadata->type == resource::AssetType::Animation);

        const auto summary = resource::AnimationResource::readClipSummary(clip.outputPath);
        REQUIRE(summary.success);
        CHECK(summary.durationSeconds > 0.0f);
        // The DAE fixtures animate the InstanceA node.
        CHECK(std::ranges::find(summary.channelNames, std::string("InstanceA")) != summary.channelNames.end());
    }
}

TEST_SUITE("MeshImport")
{
    TEST_CASE("multi-mesh model exports one .vfMesh per mesh")
    {
        fs::path dir = makeScratchDir("vf_vk194_multi");
        fs::path src = dir / "twomesh.obj";
        writeText(src, twoMeshObj);

        auto result = importModel(dir, src);

        // Two meshes => two separate results, each a standalone .vfMesh asset.
        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == 2);
        CHECK(result.successCount == 2);

        const auto& a = result.fileResults[0];
        const auto& b = result.fileResults[1];
        CHECK(a.outputPath != b.outputPath);

        for (const auto& r : {a, b})
        {
            CAPTURE(r.outputPath);
            CHECK(r.success);
            CHECK(r.assetType == resource::AssetType::Mesh);
            CHECK(fs::path(r.outputPath).extension() == "." + FileExtension::mesh);
            CHECK(fs::exists(r.outputPath));
            // Distinct, base-prefixed names: twomesh_<meshName>.vfMesh.
            CHECK(fs::path(r.outputPath).stem().string().rfind("twomesh_", 0) == 0);
            // Each per-mesh file holds exactly one mesh.
            CHECK(readHeaderNumMeshes(r.outputPath) == 1u);
            // Each asset gets its own .vfmeta sidecar.
            fs::path meta = r.outputPath;
            meta += "." + FileExtension::assetMeta;
            CHECK(fs::exists(meta));
        }

        // The split uses the Assimp mesh names when available.
        const std::string both = a.outputPath + "|" + b.outputPath;
        CHECK(both.find("TriA") != std::string::npos);
        CHECK(both.find("TriB") != std::string::npos);

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("single-mesh model keeps the bare file name")
    {
        fs::path dir = makeScratchDir("vf_vk194_single");
        fs::path src = dir / "single.obj";
        writeText(src, oneMeshObj);

        auto result = importModel(dir, src);

        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == 1);
        CHECK(result.successCount == 1);

        const fs::path expected = dir / ("single." + FileExtension::mesh);
        REQUIRE(fs::exists(result.fileResults[0].outputPath));
        CHECK(fs::equivalent(fs::path(result.fileResults[0].outputPath), expected));
        CHECK(readHeaderNumMeshes(result.fileResults[0].outputPath) == 1u);

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("combined mode merges same-material meshes into one section")
    {
        fs::path dir = makeScratchDir("vf_combined_multi");
        fs::path src = dir / "twomesh.obj";
        writeText(src, twoMeshObj);

        auto result = importModel(dir, src, true);

        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == 1);
        CHECK(result.successCount == 1);

        const fs::path expected = dir / ("twomesh." + FileExtension::mesh);
        REQUIRE(fs::exists(result.fileResults[0].outputPath));
        CHECK(fs::equivalent(fs::path(result.fileResults[0].outputPath), expected));

        // Both objects share the OBJ default material, so per-material sectioning
        // collapses them into ONE merged section (3 + 3 = 6 vertices), not the old
        // one-section-per-instance output.
        CHECK(readHeaderNumMeshes(result.fileResults[0].outputPath) == 1u);

        resource::MeshStreamHandle stream;
        REQUIRE(stream.openStream(result.fileResults[0].outputPath));
        const auto& header = stream.getHeader();
        REQUIRE(header.submeshes.size() == 1);

        std::vector<resource::Vertex> vertices;
        std::vector<uint32_t> indices;
        REQUIRE(stream.readLODLevel(0, 0, vertices, indices));
        CHECK(vertices.size() == 6);
        CHECK(indices.size() == 6);

        fs::path meta = result.fileResults[0].outputPath;
        meta += "." + FileExtension::assetMeta;
        CHECK(fs::exists(meta));

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("combined mode bakes node transforms and preserves mirrored winding")
    {
        fs::path dir = makeScratchDir("vf_combined_transforms");
        fs::path src = dir / "instances.dae";
        writeText(src, transformedInstancesDae);

        auto result = importModel(dir, src, true);

        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == 1);

        resource::MeshStreamHandle stream;
        REQUIRE(stream.openStream(result.fileResults[0].outputPath));
        const auto& header = stream.getHeader();
        // Both instances share one material, so they merge into a single section of two
        // baked triangles (6 vertices) rather than two separate submeshes.
        REQUIRE(header.submeshes.size() == 1);
        CHECK(header.submeshes[0].name == "DefaultMaterial");

        std::vector<resource::Vertex> vertices;
        std::vector<uint32_t> indices;
        REQUIRE(stream.readLODLevel(0, 0, vertices, indices));
        REQUIRE(vertices.size() == 6);
        REQUIRE(indices.size() == 6);

        // Per-triangle centroid + winding: triangle t uses indices[3t..3t+2]. Both the
        // baked translation and the mirrored instance's corrected winding are verified.
        std::vector<float> centroidX;
        for (uint32_t tri = 0; tri < 2; ++tri)
        {
            const uint32_t base = tri * 3;
            const auto& p0 = vertices[indices[base + 0]].position;
            const auto& p1 = vertices[indices[base + 1]].position;
            const auto& p2 = vertices[indices[base + 2]].position;

            centroidX.push_back((p0.x + p1.x + p2.x) / 3.0f);

            const glm::vec3 geometricNormal = glm::cross(p1 - p0, p2 - p0);
            CHECK(glm::dot(geometricNormal, vertices[indices[base + 0]].normal) > 0.0f);
        }

        std::ranges::sort(centroidX);
        CHECK(centroidX[0] == doctest::Approx(10.3333f).epsilon(0.01));
        CHECK(centroidX[1] == doctest::Approx(19.6667f).epsilon(0.01));

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("combined mode combines animated (non-skinned) models")
    {
        fs::path dir = makeScratchDir("vf_combined_animated");
        fs::path src = dir / "animated_instances.dae";
        writeText(src, makeAnimatedInstancesDae());

        auto result = importModel(dir, src, true);

        // A scene-level animation with no skinning is a static combine (UE5 parity): the
        // node default poses bake, so the two instances merge into one section
        // (6 vertices) instead of falling back to split output (a single 3-vertex mesh).
        // The animation itself is written as a clip and reported as its own Animation
        // result (VK-1656), so find the mesh by type.
        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == 2);
        const auto meshes = resultsOfType(result, resource::AssetType::Mesh);
        const auto clips = resultsOfType(result, resource::AssetType::Animation);
        REQUIRE(meshes.size() == 1);
        REQUIRE(clips.size() == 1);
        checkClipResult(*clips[0], "animated_instances");

        const std::string& meshPath = meshes[0]->outputPath;
        CHECK(fs::path(meshPath).extension() == "." + FileExtension::mesh);
        CHECK(readHeaderNumMeshes(meshPath) == 1u);

        resource::MeshStreamHandle stream;
        REQUIRE(stream.openStream(meshPath));
        REQUIRE(stream.getHeader().submeshes.size() == 1);

        std::vector<resource::Vertex> vertices;
        std::vector<uint32_t> indices;
        REQUIRE(stream.readLODLevel(0, 0, vertices, indices));
        CHECK(vertices.size() == 6);
        CHECK(indices.size() == 6);

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("animation-only import reports each written clip and no mesh")
    {
        fs::path dir = makeScratchDir("vf_animation_only_clips");
        fs::path src = dir / "animated_instances.dae";
        writeText(src, makeAnimatedInstancesDae());

        auto result = importAnimationOnly(dir, src);

        CHECK(result.failureCount == 0);
        // Only the real <file>_<take>.vfAnim is reported, never a predicted <file>.vfAnim.
        REQUIRE(result.fileResults.size() == 1);
        checkClipResult(result.fileResults[0], "animated_instances");
        CHECK_FALSE(fs::exists(dir / ("animated_instances." + FileExtension::animation)));

        // The mesh pass is skipped entirely.
        for (const auto& entry : fs::directory_iterator(dir))
            CHECK(entry.path().extension() != "." + FileExtension::mesh);

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("a reimported clip keeps the events authored in the editor")
    {
        fs::path dir = makeScratchDir("vf_reimport_clip_events");
        fs::path src = dir / "animated_instances.dae";
        writeText(src, makeAnimatedInstancesDae());

        const auto first = importAnimationOnly(dir, src);
        REQUIRE(first.fileResults.size() == 1);
        const std::string clip = first.fileResults[0].outputPath;
        CHECK(resource::AnimationResource::loadAnimation(clip).events.empty());
        REQUIRE(types::AnimationEventWriter::saveEventsToAnimation(
            clip, {{"Footstep", 0.25f, "left"}, {"Footstep", 0.75f, ""}}));

        CHECK(importAnimationOnly(dir, src).failureCount == 0);
        {
            const auto reimported = resource::AnimationResource::loadAnimation(clip);
            CHECK(reimported.channels.size() == 1);
            REQUIRE(reimported.events.size() == 2);
            CHECK(reimported.events[0].name == "Footstep");
            CHECK(reimported.events[0].normalizedTime == doctest::Approx(0.25f));
            CHECK(reimported.events[0].payload == "left");
            CHECK(reimported.events[1].normalizedTime == doctest::Approx(0.75f));
            CHECK(reimported.events[1].payload.empty());
        }

        // An old file that cannot be read does not stop the reimport.
        writeText(clip, "not a clip");
        CHECK(importAnimationOnly(dir, src).failureCount == 0);
        {
            const auto summary = resource::AnimationResource::readClipSummary(clip);
            CHECK(summary.success);
            CHECK(summary.eventCount == 0);
        }

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("animation-only import of a model without animations fails")
    {
        fs::path dir = makeScratchDir("vf_animation_only_none");
        fs::path src = dir / "single.obj";
        writeText(src, oneMeshObj);

        auto result = importAnimationOnly(dir, src);

        CHECK(result.successCount == 0);
        CHECK(result.failureCount == 1);
        REQUIRE(result.fileResults.size() == 1);
        CHECK_FALSE(result.fileResults[0].success);
        CHECK(result.fileResults[0].assetType == resource::AssetType::COUNT);
        CHECK_FALSE(fs::exists(dir / ("single." + FileExtension::animation)));

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("combined mode emits one section per material")
    {
        fs::path dir = makeScratchDir("vf_combined_two_materials");
        writeText(dir / "twomat.mtl", twoMaterialMtl);
        fs::path src = dir / "twomat.obj";
        writeText(src, twoMaterialObj);

        auto result = importModel(dir, src, true);

        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == 1);

        resource::MeshStreamHandle stream;
        REQUIRE(stream.openStream(result.fileResults[0].outputPath));
        const auto& header = stream.getHeader();
        // Two distinct materials => exactly two sections named after them.
        REQUIRE(header.submeshes.size() == 2);

        std::vector<std::string> names{header.submeshes[0].name, header.submeshes[1].name};
        std::ranges::sort(names);
        CHECK(names[0] == "Blue");
        CHECK(names[1] == "Red");

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    TEST_CASE("combined mode falls back to split output for skinned models")
    {
        fs::path dir = makeScratchDir("vf_combined_skinned_fallback");
        fs::path src = dir / "skinned.dae";
        writeText(src, skinnedTriDae);

        auto result = importModel(dir, src, true);

        CHECK(result.failureCount == 0);
        REQUIRE(result.fileResults.size() == 1);

        resource::MeshStreamHandle stream;
        REQUIRE(stream.openStream(result.fileResults[0].outputPath));
        // Skinned meshes are rejected by the static-combine gate, so this took the split
        // path — the only path that extracts and writes a real skeleton.
        CHECK(stream.hasSkeletonData());

        std::error_code ec;
        fs::remove_all(dir, ec);
    }
}
