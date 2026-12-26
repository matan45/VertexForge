#include <doctest.h>

#include <animator/SocketTypes.hpp>
#include <config/Config.hpp>
#include <controllers/Import.hpp>
#include <print/Log.hpp>
#include <registry/builtin/BuiltinImporters.hpp>
#include <resource/ConvexDecompositionSidecar.hpp>
#include <resource/ConvexHullSource.hpp>
#include <resource/MeshStreamHandle.hpp>
#include <resource/Types.hpp>
#include <types/ConvexDecompositionRegenerator.hpp>
#include <types/MeshSocketWriter.hpp>
#include <types/ProceduralMeshWriter.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1902: the hulls of a .vfCollider sidecar were used by submesh index alone, so after a reimport a mesh collided as
// its old self. Each entry now carries a hash of the LOD0 it was made from, and ConvexHullSource is the one rule that
// decides which hulls a mesh uses, for physics, the collider wireframe and the Mesh Preview.

namespace
{
    namespace fs = std::filesystem;
    using resource::ConvexHullSource;
    using resource::ConvexSidecarState;
    using Sidecar = resource::ConvexDecompositionSidecar;

    struct MeshFolder
    {
        fs::path dir;

        explicit MeshFolder(const char* name) : dir(fs::temp_directory_path() / name)
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir);
        }
        ~MeshFolder()
        {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
        MeshFolder(const MeshFolder&) = delete;
        MeshFolder& operator=(const MeshFolder&) = delete;

        std::string path(const char* file) const { return (dir / file).generic_string(); }
    };

    types::LODMeshData box(float halfSize)
    {
        types::LODMeshData lod;
        lod.vertices.resize(8);
        for (int i = 0; i < 8; ++i)
        {
            resource::Vertex& vertex = lod.vertices[static_cast<size_t>(i)];
            const glm::vec3 corner((i & 1) ? 1.0f : -1.0f, (i & 2) ? 1.0f : -1.0f, (i & 4) ? 1.0f : -1.0f);
            vertex.position = halfSize * corner;
            vertex.normal = glm::vec3(0.0f, 1.0f, 0.0f);
            vertex.texCoords = glm::vec2(0.0f);
        }
        lod.indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4,
                       2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5};
        return lod;
    }

    // One box per submesh: LOD0 with the given half size, the coarser LODs with their own.
    void writeBoxes(const std::string& path, std::initializer_list<float> halfSizes, float coarseHalfSize = 0.25f)
    {
        std::vector<types::ProceduralSubmesh> submeshes;
        for (const float halfSize : halfSizes)
        {
            types::ProceduralSubmesh& submesh = submeshes.emplace_back();
            submesh.name = "box_" + std::to_string(submeshes.size());
            submesh.lods[0] = box(halfSize);
            for (size_t lod = 1; lod < submesh.lods.size(); ++lod)
                submesh.lods[lod] = box(coarseHalfSize);
        }
        REQUIRE(types::ProceduralMeshWriter::write(path, submeshes).success);
    }

    uint64_t hashOf(const std::string& path, uint32_t submeshIndex)
    {
        const auto stream = resource::MeshStreamResource::openStream(path);
        REQUIRE(stream != nullptr);
        std::vector<resource::Vertex> vertices;
        std::vector<uint32_t> indices;
        REQUIRE(stream->readLODLevel(submeshIndex, 0, vertices, indices));
        return Sidecar::geometryHash(vertices, indices);
    }

    // One hull, recognised by its first vertex.
    resource::ConvexDecompositionSidecarEntry entry(uint32_t submeshIndex, float x, uint64_t geometryHash)
    {
        resource::ConvexDecompositionSidecarEntry result;
        result.submeshIndex = submeshIndex;
        result.geometryHash = geometryHash;
        result.data.hasDecomposition = true;
        result.data.params.resolution = 777;
        resource::ConvexHull& hull = result.data.hulls.emplace_back();
        hull.vertices = {{x, 0.0f, 0.0f}, {x + 1.0f, 0.0f, 0.0f}, {x, 1.0f, 0.0f}, {x, 0.0f, 1.0f}};
        hull.indices = {0, 1, 2, 0, 2, 3, 0, 3, 1, 1, 3, 2};
        return result;
    }

    // Hulls made from the mesh as it is now, at x = 100 + the submesh index.
    void generateHulls(const std::string& path, uint32_t submeshCount)
    {
        std::vector<resource::ConvexDecompositionSidecarEntry> entries;
        for (uint32_t i = 0; i < submeshCount; ++i)
            entries.push_back(entry(i, 100.0f + static_cast<float>(i), hashOf(path, i)));
        REQUIRE(Sidecar::save(path, entries));
    }

    // One load, as physics does it. The stream goes with it: an open file could not be written again.
    struct HullReader
    {
        std::unique_ptr<resource::MeshStreamHandle> stream;
        ConvexHullSource source;

        explicit HullReader(const std::string& path) : stream(open(path)), source(*stream, path) {}

        static std::unique_ptr<resource::MeshStreamHandle> open(const std::string& path)
        {
            auto stream = resource::MeshStreamResource::openStream(path);
            REQUIRE(stream != nullptr);
            return stream;
        }
    };

    ConvexSidecarState stateOf(const std::string& path, uint32_t submeshIndex)
    {
        return HullReader(path).source.sidecarState(submeshIndex);
    }

    size_t logSequence()
    {
        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        return static_cast<size_t>(util::logSequenceCounter.load());
    }

    // The "made for older geometry" lines about one file, logged from `since` on.
    size_t outdatedReports(size_t since, std::string_view fileName)
    {
        std::lock_guard<std::mutex> lock(util::imguiConsoleBufferMutex);
        return static_cast<size_t>(std::ranges::count_if(util::imguiConsoleBuffer, [&](const auto& line)
        {
            return line.sequenceNumber >= since
                && line.message.find("were made for older geometry") != std::string::npos
                && line.message.find(fileName) != std::string::npos;
        }));
    }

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

    // The cube with its +X side at x = 4.
    std::string longCubeObj()
    {
        std::string text = cubeObj;
        for (const std::string_view vertex : {"v 1 -1 -1", "v 1 1 -1", "v 1 -1 1", "v 1 1 1"})
        {
            const size_t at = text.find(vertex);
            REQUIRE(at != std::string::npos);
            text.replace(at + 2, 1, "4");
        }
        return text;
    }

    void importCube(const fs::path& folder, std::string_view source, bool convex)
    {
        const fs::path file = folder / "cube.obj";
        std::ofstream(file, std::ios::binary) << source;

        import::builtin::ensureRegistered();
        controllers::Import::setLocation(folder.string());
        importConfig::ImportConfig config;
        config.customOptions["generateConvexDecomposition"] = convex;
        config.customOptions["vhacdPreset"] = static_cast<int32_t>(importConfig::VHACDPreset::Custom);
        config.customOptions["vhacdResolution"] = int32_t{10000};
        const auto result = controllers::Import::importFiles({importConfig::ImportFiles(file.string(), config)});
        REQUIRE(result.failureCount == 0);
        REQUIRE(result.successCount > 0);
    }

    importConfig::MeshImportConfig fastHulls()
    {
        importConfig::MeshImportConfig config;
        config.vhacdPreset = importConfig::VHACDPreset::Custom;
        config.vhacdResolution = 10000;
        config.maxConvexHulls = 4;
        return config;
    }

    float maxX(const resource::ConvexDecompositionData& data)
    {
        float result = -1000.0f;
        for (const auto& hull : data.hulls)
        {
            for (const auto& vertex : hull.vertices)
                result = std::max(result, vertex.x);
        }
        return result;
    }

    // A source file without comments and whitespace.
    std::string sourceOf(std::initializer_list<const char*> parts)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        fs::path path = *root / "VFEngine";
        for (const char* part : parts)
            path /= part;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }
}

TEST_SUITE("ConvexHullSource")
{
    TEST_CASE("VK-1902: hulls made from the mesh's geometry are used")
    {
        const MeshFolder folder("VertexForge_VK1902_Current");
        const std::string path = folder.path("crate.vfMesh");
        writeBoxes(path, {1.0f});
        generateHulls(path, 1);

        HullReader reader(path);
        CHECK(reader.source.sidecarState(0) == ConvexSidecarState::Current);
        CHECK(reader.source.sidecarState(1) == ConvexSidecarState::None);
        resource::ConvexDecompositionData hulls;
        REQUIRE(reader.source.read(0, hulls));
        REQUIRE(hulls.hulls.size() == 1);
        CHECK(hulls.hulls[0].vertices[0].x == doctest::Approx(100.0f));
    }

    TEST_CASE("VK-1902: hulls of older geometry are not used")
    {
        const MeshFolder folder("VertexForge_VK1902_Outdated");
        const std::string path = folder.path("crate.vfMesh");
        writeBoxes(path, {1.0f});
        generateHulls(path, 1);
        writeBoxes(path, {2.0f});

        HullReader reader(path);
        CHECK(reader.source.sidecarState(0) == ConvexSidecarState::Outdated);
        resource::ConvexDecompositionData hulls;
        CHECK_FALSE(reader.source.read(0, hulls)); // and this .vfMesh has none of its own
        CHECK_FALSE(hulls.isValid());
    }

    TEST_CASE("VK-1902: what does not change LOD0 keeps the hulls")
    {
        const MeshFolder folder("VertexForge_VK1902_Same");
        const std::string path = folder.path("crate.vfMesh");
        writeBoxes(path, {1.0f});
        generateHulls(path, 1);

        SUBCASE("a socket saved in the mesh")
        {
            animator::SocketDefinition socket;
            socket.name = "Lid";
            REQUIRE(types::MeshSocketWriter::saveSocketsToMesh(path, {socket}));
        }
        SUBCASE("other coarse LODs") { writeBoxes(path, {1.0f}, 0.5f); }
        SUBCASE("the same mesh written again") { writeBoxes(path, {1.0f}); }

        CHECK(stateOf(path, 0) == ConvexSidecarState::Current);
    }

    TEST_CASE("VK-1902: a sidecar without a hash is used as before")
    {
        const MeshFolder folder("VertexForge_VK1902_Unverified");
        const std::string path = folder.path("crate.vfMesh");
        writeBoxes(path, {1.0f});
        REQUIRE(Sidecar::save(path, {entry(0, 5.0f, 0)}));
        writeBoxes(path, {2.0f});

        HullReader reader(path);
        CHECK(reader.source.sidecarState(0) == ConvexSidecarState::Unverified);
        resource::ConvexDecompositionData hulls;
        REQUIRE(reader.source.read(0, hulls));
        CHECK(hulls.hulls[0].vertices[0].x == doctest::Approx(5.0f));
    }

    TEST_CASE("VK-1902: an outdated submesh keeps a collision when the whole mesh is asked for")
    {
        const MeshFolder folder("VertexForge_VK1902_All");
        const std::string path = folder.path("crate.vfMesh");
        writeBoxes(path, {1.0f, 1.0f});
        generateHulls(path, 2);
        writeBoxes(path, {1.0f, 2.0f}, 0.5f); // submesh 1 changed

        HullReader reader(path);
        resource::ConvexDecompositionData hulls;
        REQUIRE(reader.source.readAll(hulls));
        CHECK(hulls.params.resolution == 777);
        REQUIRE(hulls.hulls.size() == 2);
        CHECK(hulls.hulls[0].vertices[0].x == doctest::Approx(100.0f));

        // One hull around LOD2, the box of half size 0.5.
        CHECK(hulls.hulls[1].vertices.size() == 8);
        CHECK(hulls.hulls[1].indices.empty());
        for (const auto& vertex : hulls.hulls[1].vertices)
            CHECK(std::abs(vertex.x) == doctest::Approx(0.5f).epsilon(0.001));
    }

    TEST_CASE("VK-1902: a mesh without any hulls has none")
    {
        const MeshFolder folder("VertexForge_VK1902_None");
        const std::string path = folder.path("crate.vfMesh");
        writeBoxes(path, {1.0f, 1.0f});

        resource::ConvexDecompositionData hulls;
        CHECK_FALSE(HullReader(path).source.readAll(hulls)); // physics then makes one hull around everything
        CHECK(resource::inspectConvexSidecar(path).empty());
    }

    TEST_CASE("VK-1902: hulls of a submesh that is gone are out of date")
    {
        const MeshFolder folder("VertexForge_VK1902_Fewer");
        const std::string path = folder.path("crate.vfMesh");
        writeBoxes(path, {1.0f, 1.0f});
        generateHulls(path, 2);
        writeBoxes(path, {1.0f});

        const auto submeshes = resource::inspectConvexSidecar(path);
        REQUIRE(submeshes.size() == 2);
        CHECK(submeshes[0].submeshIndex == 0);
        CHECK(submeshes[0].hullCount == 1);
        CHECK(submeshes[0].state == ConvexSidecarState::Current);
        CHECK(submeshes[1].submeshIndex == 1);
        CHECK(submeshes[1].state == ConvexSidecarState::Outdated);

        HullReader reader(path);
        resource::ConvexDecompositionData hulls;
        CHECK_FALSE(reader.source.read(1, hulls));
        REQUIRE(reader.source.readAll(hulls));
        CHECK(hulls.hulls.size() == 1);
    }

    TEST_CASE("VK-1902: a hash is not needed to see that a submesh is gone")
    {
        const MeshFolder folder("VertexForge_VK1902_Past");
        const std::string path = folder.path("crate.vfMesh");
        writeBoxes(path, {1.0f});
        REQUIRE(Sidecar::save(path, {entry(0, 5.0f, 0), entry(1, 6.0f, 0)}));

        HullReader reader(path);
        CHECK(reader.source.sidecarState(0) == ConvexSidecarState::Unverified);
        CHECK(reader.source.sidecarState(1) == ConvexSidecarState::Outdated);
        resource::ConvexDecompositionData hulls;
        CHECK_FALSE(reader.source.read(1, hulls)); // the wireframe drew these, while physics used a box
        CHECK_FALSE(hulls.isValid());
    }

    TEST_CASE("VK-1902: an outdated sidecar is reported once, until it is made again")
    {
        const MeshFolder folder("VertexForge_VK1902_Report");
        const std::string path = folder.path("report_once.vfMesh");
        const std::string backslashes = fs::path(path).make_preferred().string();
        REQUIRE(backslashes != path);
        const size_t start = logSequence();

        writeBoxes(path, {1.0f});
        generateHulls(path, 1);
        CHECK(stateOf(path, 0) == ConvexSidecarState::Current);
        CHECK(outdatedReports(start, "report_once.vfMesh.vfCollider") == 0);

        writeBoxes(path, {2.0f});
        CHECK(stateOf(path, 0) == ConvexSidecarState::Outdated);
        CHECK(stateOf(path, 0) == ConvexSidecarState::Outdated);
        CHECK(stateOf(backslashes, 0) == ConvexSidecarState::Outdated);
        CHECK(outdatedReports(start, "report_once.vfMesh.vfCollider") == 1);

        generateHulls(path, 1);
        CHECK(stateOf(path, 0) == ConvexSidecarState::Current);
        writeBoxes(path, {3.0f});
        CHECK(stateOf(path, 0) == ConvexSidecarState::Outdated);
        CHECK(outdatedReports(start, "report_once.vfMesh.vfCollider") == 2);
    }

    TEST_CASE("VK-1902: a reimport keeps generated hulls only while the model is the same")
    {
        const MeshFolder folder("VertexForge_VK1902_Reimport");
        const std::string path = folder.path("cube.vfMesh");
        bool convex = false;
        SUBCASE("without hulls in the mesh") {}
        SUBCASE("with hulls in the mesh") { convex = true; }

        importCube(folder.dir, cubeObj, convex);
        const auto generated = types::ConvexDecompositionRegenerator::regenerate(path, -1, fastHulls());
        REQUIRE_MESSAGE(generated.success, generated.message);
        CHECK(generated.submeshCount == 1);
        CHECK(stateOf(path, 0) == ConvexSidecarState::Current);

        importCube(folder.dir, cubeObj, convex);
        CHECK(stateOf(path, 0) == ConvexSidecarState::Current);

        importCube(folder.dir, longCubeObj(), convex);
        {
            HullReader reader(path);
            CHECK(reader.source.sidecarState(0) == ConvexSidecarState::Outdated);
            resource::ConvexDecompositionData hulls;
            CHECK(reader.source.read(0, hulls) == convex); // else the ones the import made
            if (convex)
                CHECK(maxX(hulls) > 3.0f);
        }

        REQUIRE(types::ConvexDecompositionRegenerator::regenerate(path, 0, fastHulls()).success);
        HullReader reader(path);
        CHECK(reader.source.sidecarState(0) == ConvexSidecarState::Current);
        resource::ConvexDecompositionData hulls;
        REQUIRE(reader.source.read(0, hulls));
        CHECK(maxX(hulls) > 3.0f);
    }

    // Tests does not link the Physics project, and the other two need a device or ImGui: pinned as source.
    TEST_CASE("VK-1902: everything that reads a mesh's hulls follows the one rule")
    {
        const std::string loader = sourceOf({"core", "physics", "PhysicsMeshLoader.cpp"});
        CHECK(loader.find("resource::ConvexHullSourcehullSource(") != std::string::npos);
        CHECK(loader.find("ConvexDecompositionSidecar::") == std::string::npos);
        CHECK(loader.find("readConvexDecomposition(") == std::string::npos);

        const std::string wireframe = sourceOf({"graphics", "render", "tools", "PhysicsDebugRendererRender.cpp"});
        CHECK(wireframe.find("resource::ConvexHullSourcehullSource(") != std::string::npos);
        CHECK(wireframe.find("ConvexDecompositionSidecar::load(") == std::string::npos);
        CHECK(wireframe.find("readConvexDecomposition(") == std::string::npos);

        const std::string reload = sourceOf({"services", "impl", "lifecycle", "AssetLifecycleServiceImpl.cpp"});
        // In a try of its own: a damaged mesh must not keep the bodies from being rebuilt.
        CHECK(reload.find("try{resource::inspectConvexSidecar(path);}catch(") != std::string::npos);
    }

    TEST_CASE("VK-1902: the collider wireframe frees replaced buffers only after the frames in flight")
    {
        const std::string wireframe = sourceOf({"graphics", "render", "tools", "PhysicsDebugRendererRender.cpp"});
        const std::string retire = bodyOf(wireframe, "PhysicsDebugRenderer::retireBuffers(",
                                          "PhysicsDebugRenderer::getOrCreateHeightFieldBuffers(");
        CHECK(retire.find("deletionQueue->queueBuffer(") != std::string::npos);
        CHECK(wireframe.find("retireBuffers(it->second.buffers);") != std::string::npos);
        CHECK(wireframe.find("retireBuffers(stale->second);") != std::string::npos);
    }

    TEST_CASE("VK-1902: the Mesh Preview reads the sidecar again when either file changed")
    {
        const std::string preview = sourceOf({"editor", "windows", "preview", "MeshPreviewWindow.cpp"});
        CHECK(bodyOf(preview, "voidMeshPreviewWindow::startMeshLoad()", "voidMeshPreviewWindow::updateAsyncLoading()")
                  .find("colliderSidecar.reset();") != std::string::npos);

        // Regenerated hulls reach the live bodies: the shape cache compares paths as text, and type Mesh would also
        // free the mesh on the GPU.
        const std::string poll = bodyOf(preview, "voidMeshPreviewWindow::pollConvexRegenerationResult()",
                                        "voidMeshPreviewWindow::drawSocketPanel()");
        CHECK(poll.find("colliderSidecar.reset();") != std::string::npos);
        CHECK(poll.find("resolvedPath=asset::AssetDatabase::instance().resolveAssetPath(meshPath);")
              != std::string::npos);
        CHECK(poll.find("releaseNotification.path=resolvedPath;") != std::string::npos);
        CHECK(poll.find("releaseNotification.type=resource::AssetType::PhysicsShape;") != std::string::npos);
    }
}
