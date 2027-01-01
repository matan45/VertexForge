#include <doctest.h>
#include <print/Log.hpp>
#include <world/HLODSerialization.hpp>
#include <serialization/SerializationFileAccess.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// ============================================================
// .vfHLOD persistence: VFHL round-trip, header-only reads, and
// the bounds checks that replaced the ifstream failbit (VK-1587)
// ============================================================

namespace
{
    namespace fs = std::filesystem;

    fs::path hlodTestRoot()
    {
        return fs::temp_directory_path() / "vf_hlod_serialization_tests";
    }

    void resetHlodTestRoot()
    {
        std::error_code ec;
        fs::remove_all(hlodTestRoot(), ec);
        fs::create_directories(hlodTestRoot(), ec);
    }

    resource::Vertex makeVertex(float seed)
    {
        resource::Vertex vertex;
        vertex.position = {seed, seed + 1.0f, seed + 2.0f};
        vertex.normal = {0.0f, 1.0f, 0.0f};
        vertex.texCoords = {seed * 0.5f, seed * 0.25f};
        return vertex;
    }

    world::HLODFileData makeHlodData()
    {
        world::HLODFileData data;
        data.header.tier = 1;
        data.header.cellSize = 2;
        data.header.cellX = -3;
        data.header.cellZ = 7;
        data.header.aabbMinX = -10.0f;
        data.header.aabbMaxX = 10.0f;
        data.header.submeshCount = 2;
        data.header.totalVertexCount = 3;
        data.header.totalIndexCount = 6;

        for (uint32_t i = 0; i < data.header.submeshCount; ++i)
        {
            world::HLODSubmeshInfo submesh;
            submesh.materialPath = "Assets/Materials/hlod_" + std::to_string(i) + ".vfMat";

            // The first submesh has only the finest LOD, the second one two. Each LOD is one triangle.
            resource::SubmeshMeshletData& meshlets = submesh.meshlets;
            for (uint32_t lod = 0; lod <= i; ++lod)
            {
                submesh.lods[lod] = {0, 3, lod * 3, 3};
                meshlets.lodLevels[lod] = {lod, 1, lod * 3, 3, lod, 1};

                resource::Meshlet& meshlet = meshlets.meshlets.emplace_back();
                meshlet.descriptor.vertexCount = 3;
                meshlet.descriptor.primitiveCount = 1;
                meshlet.bounds.boundingSphere = glm::vec4(1.0f, 2.0f, 3.0f, 4.0f + static_cast<float>(lod));
                meshlet.bounds.cone = glm::vec4(0.0f, 1.0f, 0.0f, 0.5f);
                meshlets.meshletVertices.insert(meshlets.meshletVertices.end(), {2, 1, lod});
                meshlets.meshletPrimitives.push_back(0x020100u);
            }
            data.submeshes.push_back(std::move(submesh));
        }

        for (uint32_t i = 0; i < data.header.totalVertexCount; ++i)
            data.vertices.push_back(makeVertex(static_cast<float>(i)));
        data.indices = {0, 1, 2, 2, 1, 0};
        return data;
    }

    std::vector<uint8_t> slurpHlod(const std::string& path)
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        REQUIRE(file.is_open());
        const auto size = static_cast<size_t>(file.tellg());
        file.seekg(0);
        std::vector<uint8_t> bytes(size);
        file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
        return bytes;
    }

    // A compressed .vfpak entry: bytes available, no seekable physical location.
    class ScopedHlodArchive
    {
    public:
        explicit ScopedHlodArchive(std::unordered_map<std::string, std::vector<uint8_t>> entries)
            : contents(std::make_shared<Entries>(std::move(entries)))
        {
            auto shared = contents;
            serialization::setSerializationFileAccess({
                [](const std::string&) -> std::optional<serialization::SerializationFileLocation>
                {
                    return std::nullopt;
                },
                [shared](const std::string& path)
                {
                    auto it = shared->find(path);
                    return it == shared->end() ? std::vector<uint8_t>{} : it->second;
                },
                [shared](const std::string& path) { return shared->contains(path); },
                [] { return true; }});
        }

        ScopedHlodArchive(const ScopedHlodArchive&) = delete;
        ScopedHlodArchive& operator=(const ScopedHlodArchive&) = delete;

        ~ScopedHlodArchive() { serialization::resetSerializationFileAccess(); }

    private:
        using Entries = std::unordered_map<std::string, std::vector<uint8_t>>;
        std::shared_ptr<Entries> contents;
    };
}

TEST_SUITE("HLODSerialization")
{
    TEST_CASE("save then load round-trips every section")
    {
        resetHlodTestRoot();
        const auto written = makeHlodData();
        const std::string path = (hlodTestRoot() / "cell_-3_7_hlod1.vfHLOD").string();
        REQUIRE(world::HLODSerialization::save(path, written));

        world::HLODFileData read;
        REQUIRE(world::HLODSerialization::load(path, read));

        CHECK(read.header.tier == written.header.tier);
        CHECK(read.header.cellX == written.header.cellX);
        CHECK(read.header.cellZ == written.header.cellZ);
        CHECK(read.header.submeshCount == written.header.submeshCount);
        CHECK(read.header.aabbMaxX == doctest::Approx(written.header.aabbMaxX));

        REQUIRE(read.submeshes.size() == written.submeshes.size());
        for (size_t i = 0; i < read.submeshes.size(); ++i)
        {
            CHECK(read.submeshes[i].materialPath == written.submeshes[i].materialPath);
            for (uint32_t lod = 0; lod < world::HLOD_LOD_LEVELS; ++lod)
            {
                CHECK(read.submeshes[i].lods[lod].vertexCount == (lod <= i ? 3 : 0));
                CHECK(read.submeshes[i].lods[lod].indexOffset ==
                      written.submeshes[i].lods[lod].indexOffset);
                CHECK(read.submeshes[i].lods[lod].indexCount ==
                      written.submeshes[i].lods[lod].indexCount);
            }

            const resource::SubmeshMeshletData& meshlets = read.submeshes[i].meshlets;
            const resource::SubmeshMeshletData& expected = written.submeshes[i].meshlets;
            CHECK(std::memcmp(&meshlets.lodLevels, &expected.lodLevels, sizeof(expected.lodLevels)) == 0);
            REQUIRE(meshlets.meshlets.size() == i + 1);
            CHECK(std::memcmp(meshlets.meshlets.data(), expected.meshlets.data(),
                              expected.meshlets.size() * sizeof(resource::Meshlet)) == 0);
            CHECK(meshlets.meshletVertices == expected.meshletVertices);
            CHECK(meshlets.meshletPrimitives == expected.meshletPrimitives);
        }

        REQUIRE(read.vertices.size() == written.vertices.size());
        CHECK(read.vertices[2].position.x == doctest::Approx(written.vertices[2].position.x));
        CHECK(read.indices == written.indices);

        // 3 vertices, 6 indices, and 3 meshlets with 3 vertex indices and 1 triangle each.
        CHECK(read.geometryBytes() == 3 * sizeof(resource::Vertex) + 6 * 4 + 3 * (sizeof(resource::Meshlet) + 3 * 4 + 4));
    }

    TEST_CASE("VK-1955: meshlets outside the file's data are refused")
    {
        resetHlodTestRoot();
        const std::string path = (hlodTestRoot() / "meshlets.vfHLOD").string();
        auto data = makeHlodData();
        resource::LODMeshletInfo& lod = data.submeshes[1].meshlets.lodLevels[1]; // the second of 2 meshlets
        SUBCASE("meshlets") { lod.meshletCount = 2; }
        SUBCASE("vertex indices") { lod.vertexDataOffset = 4; }
        SUBCASE("triangles") { lod.primitiveDataCount = 2; }
        SUBCASE("a sum that does not fit into 32 bits") { lod.meshletOffset = 0xFFFFFFFFu; }
        REQUIRE(world::HLODSerialization::save(path, data));

        world::HLODFileData read;
        CHECK_FALSE(world::HLODSerialization::load(path, read));
    }

    TEST_CASE("VK-1955: a bake of the old format, without bounds for its meshlets, is refused")
    {
        resetHlodTestRoot();
        const std::string path = (hlodTestRoot() / "old.vfHLOD").string();
        auto data = makeHlodData();
        data.header.version = 1;
        REQUIRE(world::HLODSerialization::save(path, data));

        world::HLODFileData read;
        CHECK_FALSE(world::HLODSerialization::load(path, read));

        // The error names the file and says what to do.
        const std::scoped_lock lock(util::imguiConsoleBufferMutex);
        CHECK(std::ranges::any_of(util::imguiConsoleBuffer, [&](const util::LogEntry& entry)
        {
            return entry.level == util::LogLevel::Error &&
                entry.message.find(path + " has format version 1, this engine reads only version 2. "
                                          "Generate the HLOD of its world again") != std::string::npos;
        }));
    }

    TEST_CASE("VK-1955: each level of detail of a bake has geometry and meshlets, or neither")
    {
        resetHlodTestRoot();
        const std::string path = (hlodTestRoot() / "levels.vfHLOD").string();
        auto data = makeHlodData();
        world::HLODSubmeshInfo& submesh = data.submeshes[1];
        SUBCASE("geometry without meshlets") { submesh.meshlets.lodLevels[1] = {}; }
        SUBCASE("meshlets without geometry") { submesh.lods[1] = {}; }
        SUBCASE("vertices without triangles") { submesh.lods[1].indexCount = 0; }
        SUBCASE("no finest level")
        {
            submesh.lods[0] = {};
            submesh.meshlets.lodLevels[0] = {};
        }
        REQUIRE(world::HLODSerialization::save(path, data));

        world::HLODFileData read;
        CHECK_FALSE(world::HLODSerialization::load(path, read));
    }

    TEST_CASE("VK-1845: save replaces the file as a whole")
    {
        resetHlodTestRoot();
        const fs::path path = hlodTestRoot() / "cell_0_0_hlod1.vfHLOD";
        const fs::path second = hlodTestRoot() / "second name";
        REQUIRE(world::HLODSerialization::save(path.string(), makeHlodData()));
        const auto before = slurpHlod(path.string());
        fs::create_hard_link(path, second); // sees every byte that is written into the old file

        auto changed = makeHlodData();
        changed.header.tier = 2;
        REQUIRE(world::HLODSerialization::save(path.string(), changed));
        CHECK(slurpHlod(second.string()) == before);
        CHECK(slurpHlod(path.string()) != before);

        const fs::path blocked = hlodTestRoot() / "a folder.vfHLOD";
        fs::create_directories(blocked);
        CHECK_FALSE(world::HLODSerialization::save(blocked.string(), changed));
        CHECK_FALSE(fs::exists(blocked.string() + ".tmp"));
    }

    TEST_CASE("readHeader agrees with the header a full load produced")
    {
        resetHlodTestRoot();
        const std::string path = (hlodTestRoot() / "headeronly.vfHLOD").string();
        REQUIRE(world::HLODSerialization::save(path, makeHlodData()));

        world::HLODFileData full;
        REQUIRE(world::HLODSerialization::load(path, full));

        world::HLODFileHeader header{};
        REQUIRE(world::HLODSerialization::readHeader(path, header));
        CHECK(header.tier == full.header.tier);
        CHECK(header.cellX == full.header.cellX);
        CHECK(header.cellZ == full.header.cellZ);
        CHECK(header.submeshCount == full.header.submeshCount);
        CHECK(header.totalVertexCount == full.header.totalVertexCount);
        CHECK(header.totalIndexCount == full.header.totalIndexCount);
    }

    TEST_CASE("loadFromMemory rejects malformed buffers instead of over-allocating")
    {
        resetHlodTestRoot();
        const std::string path = (hlodTestRoot() / "corrupt.vfHLOD").string();
        REQUIRE(world::HLODSerialization::save(path, makeHlodData()));
        const auto good = slurpHlod(path);

        world::HLODFileData out;

        SUBCASE("empty buffer")
        {
            CHECK_FALSE(world::HLODSerialization::loadFromMemory({}, out));
        }

        SUBCASE("shorter than the 64-byte header")
        {
            std::vector<uint8_t> bytes(good.begin(), good.begin() + 32);
            CHECK_FALSE(world::HLODSerialization::loadFromMemory(bytes, out));
        }

        SUBCASE("wrong magic")
        {
            auto bytes = good;
            bytes[0] = 'X';
            CHECK_FALSE(world::HLODSerialization::loadFromMemory(bytes, out));
        }

        SUBCASE("header only, no submesh table")
        {
            std::vector<uint8_t> bytes(good.begin(),
                                       good.begin() + static_cast<ptrdiff_t>(world::HLOD_HEADER_SIZE));
            CHECK_FALSE(world::HLODSerialization::loadFromMemory(bytes, out));
        }

        SUBCASE("submesh count larger than the file could hold")
        {
            auto bytes = good;
            world::HLODFileHeader header{};
            REQUIRE(world::HLODSerialization::parseHeader(bytes, header));
            header.submeshCount = 0xFFFFFFFFu;
            std::memcpy(bytes.data(), &header, world::HLOD_HEADER_SIZE);
            CHECK_FALSE(world::HLODSerialization::loadFromMemory(bytes, out));
        }

        SUBCASE("vertex count larger than the file could hold")
        {
            auto bytes = good;
            world::HLODFileHeader header{};
            REQUIRE(world::HLODSerialization::parseHeader(bytes, header));
            header.totalVertexCount = 0xFFFFFFFFu;
            std::memcpy(bytes.data(), &header, world::HLOD_HEADER_SIZE);
            CHECK_FALSE(world::HLODSerialization::loadFromMemory(bytes, out));
        }

        SUBCASE("truncated mid-geometry")
        {
            std::vector<uint8_t> bytes(good.begin(), good.end() - 8);
            CHECK_FALSE(world::HLODSerialization::loadFromMemory(bytes, out));
        }
    }

    TEST_CASE("archive mode loads a proxy that exists only inside the pak")
    {
        resetHlodTestRoot();
        const std::string diskPath = (hlodTestRoot() / "packed.vfHLOD").string();
        REQUIRE(world::HLODSerialization::save(diskPath, makeHlodData()));
        const auto bytes = slurpHlod(diskPath);

        const std::string archiveKey = "Assets/Worlds/sectors/sector_2_-3_hlod0.vfHLOD";
        REQUIRE_FALSE(fs::exists(archiveKey));

        ScopedHlodArchive archive{{{archiveKey, bytes}}};

        world::HLODFileData data;
        REQUIRE(world::HLODSerialization::load(archiveKey, data));
        CHECK(data.header.submeshCount == 2);
        CHECK(data.vertices.size() == 3);

        // No physical location for a compressed entry — readHeader inflates instead of seeking
        world::HLODFileHeader header{};
        REQUIRE(world::HLODSerialization::readHeader(archiveKey, header));
        CHECK(header.cellZ == 7);

        world::HLODFileData missing;
        CHECK_FALSE(world::HLODSerialization::load("Assets/Worlds/sectors/nope.vfHLOD", missing));
    }
}
