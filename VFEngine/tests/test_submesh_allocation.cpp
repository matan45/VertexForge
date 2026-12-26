#include <doctest.h>

#include <render/gpudriven/FreeListAllocator.hpp>
#include <render/gpudriven/GPUDrivenTypes.hpp>
#include <render/gpudriven/scene/SubmeshAllocation.hpp>

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// Found with VK-1897: an empty LOD shares the geometry range of the LOD before it, and freeing the mesh gave that range
// back twice, so two meshes loaded later got the same memory and drew each other's vertices. HLOD proxies have such LODs.
// A mesh that did not fit also kept what it had reserved, on every one of its retries.
// VK-1899: the list of submeshes grew with every mesh that streamed out and in again, and a scene over the object limit
// lost its last meshes without a word. MergedMeshBuffer needs a core::Device, so its own code is checked as source text.

namespace
{
    using render::gpudriven::FreeListAllocator;
    using render::gpudriven::LODDrawInfo;
    using render::gpudriven::SubmeshLocation;
    using render::gpudriven::SubmeshRuns;
    using render::gpudriven::freeSubmeshGeometry;

    struct Pools
    {
        FreeListAllocator vertices;
        FreeListAllocator indices;

        Pools()
        {
            vertices.reset(1000);
            indices.reset(3000);
        }

        LODDrawInfo reserve(uint32_t vertexCount, uint32_t indexCount)
        {
            LODDrawInfo range{};
            range.vertexOffset = vertices.allocate(vertexCount);
            range.indexOffset = indices.allocate(indexCount);
            range.vertexCount = vertexCount;
            range.indexCount = indexCount;
            return range;
        }
    };

    // A source file of gpudriven/scene without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSceneSource(const char* fileName)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const auto path = *root / "VFEngine" / "graphics" / "render" / "gpudriven" / "scene" / fileName;
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    size_t countOccurrences(const std::string& haystack, const std::string& needle)
    {
        size_t count = 0;
        for (auto at = haystack.find(needle); at != std::string::npos; at = haystack.find(needle, at + needle.size()))
            ++count;
        return count;
    }

    // The text from `signature` to the next `next` (or to the end of the file).
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        return code.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }
}

TEST_SUITE("SubmeshAllocation")
{
    TEST_CASE("a range that two LODs share is given back once")
    {
        Pools pools;
        SubmeshLocation location{};
        location.lods[0] = pools.reserve(100, 300);
        location.lods[1] = location.lods[0]; // empty LODs, as allocateLODSpace fills them
        location.lods[2] = pools.reserve(50, 60);
        location.lods[3] = location.lods[2];

        freeSubmeshGeometry(location, pools.vertices, pools.indices);
        CHECK(pools.vertices.getFreeBlockCount() == 1);
        CHECK(pools.indices.getFreeBlockCount() == 1);

        // The next two meshes do not get the same memory.
        const LODDrawInfo first = pools.reserve(100, 300);
        const LODDrawInfo second = pools.reserve(100, 300);
        CHECK(first.vertexOffset == 0);
        CHECK(second.vertexOffset >= first.vertexOffset + first.vertexCount);
        CHECK(second.indexOffset >= first.indexOffset + first.indexCount);
    }

    TEST_CASE("four LODs with their own ranges are all given back")
    {
        Pools pools;
        SubmeshLocation location{};
        for (LODDrawInfo& range : location.lods)
            range = pools.reserve(250, 750); // both pools are full now
        REQUIRE(pools.vertices.allocate(1) == FreeListAllocator::ALLOCATION_FAILED);

        freeSubmeshGeometry(location, pools.vertices, pools.indices);
        CHECK(pools.vertices.allocate(1000) == 0);
        CHECK(pools.indices.allocate(3000) == 0);
    }

    TEST_CASE("an empty first LOD does not hide the range of the second one")
    {
        Pools pools;
        SubmeshLocation location{};
        location.lods[1] = pools.reserve(1000, 3000); // starts at 0, like the empty LOD 0
        location.lods[2] = location.lods[1];
        location.lods[3] = location.lods[1];

        freeSubmeshGeometry(location, pools.vertices, pools.indices);
        CHECK(pools.vertices.allocate(1000) == 0);
        CHECK(pools.vertices.allocate(1) == FreeListAllocator::ALLOCATION_FAILED);
        CHECK(pools.indices.allocate(3000) == 0);
    }

    TEST_CASE("a submesh that was only partly reserved gives back what it got")
    {
        Pools pools;
        SubmeshLocation location{};
        location.lods[0] = pools.reserve(1000, 3000);

        freeSubmeshGeometry(location, pools.vertices, pools.indices);
        CHECK(pools.vertices.getFreeBlockCount() == 1);
        CHECK(pools.vertices.allocate(1000) == 0);
        CHECK(pools.indices.allocate(3000) == 0);
    }

    TEST_CASE("the entries of a freed mesh go to the next mesh with as many submeshes")
    {
        SubmeshRuns runs;
        CHECK(runs.take(3, 40) == 40); // nothing freed yet: the end of the list

        runs.giveBack(10, 3);
        runs.giveBack(20, 3);
        runs.giveBack(30, 1);
        CHECK(runs.take(2, 40) == 40); // a longer run is not split
        CHECK(runs.take(3, 40) == 20);
        CHECK(runs.take(3, 40) == 10);
        CHECK(runs.take(3, 40) == 40);
        CHECK(runs.take(1, 40) == 30);

        // A mesh without submeshes owns no entry.
        runs.giveBack(5, 0);
        CHECK(runs.take(0, 40) == 40);

        runs.giveBack(10, 3);
        runs.clear();
        CHECK(runs.take(3, 40) == 40);
    }

    TEST_CASE("the mesh buffer frees geometry through the helper only")
    {
        const std::string code = compactSceneSource("MergedMeshBufferStreaming.cpp");
        const std::string reserve = bodyOf(code, "MergedMeshBuffer::reserveMesh(", "MergedMeshBuffer::uploadLOD(");
        CHECK(reserve.find("freeSubmeshGeometry(loc,vertexAllocator,indexAllocator);") != std::string::npos);
        const size_t lastFree = reserve.find("freeSubmeshGeometry(reserved,vertexAllocator,indexAllocator);");
        REQUIRE(lastFree != std::string::npos);

        // A try that fails leaves every list as it was.
        const size_t takesEntries = reserve.find("submeshRuns.take(");
        REQUIRE(takesEntries != std::string::npos);
        CHECK(lastFree < takesEntries);
        CHECK(reserve.find("allSubmeshLocations") > lastFree);
        CHECK(reserve.find("submeshKeyToIndex[") > lastFree);

        const std::string freed = bodyOf(code, "voidMergedMeshBuffer::freeMesh(", "voidMergedMeshBuffer::");
        CHECK(freed.find("freeSubmeshGeometry(loc,vertexAllocator,indexAllocator);") != std::string::npos);
        CHECK(freed.find("submeshRuns.giveBack(meshInfo.firstSubmeshIndex,meshInfo.submeshCount);") !=
              std::string::npos);
        CHECK(freed.find("Allocator.free(") == std::string::npos);
    }

    TEST_CASE("both ways to fill the object list report a scene that does not fit")
    {
        const std::string code = compactSceneSource("MergedMeshBufferScene.cpp");
        const std::string sequential =
            bodyOf(code, "voidMergedMeshBuffer::updateObjectsSequential(", "voidMergedMeshBuffer::");
        const std::string large = bodyOf(code, "voidMergedMeshBuffer::updateObjectsLargeScene(", "voidMergedMeshBuffer::");
        for (const std::string& path : {sequential, large})
        {
            CHECK(countOccurrences(path, "objectLimitHit=true;") == 2); // instanced and plain objects
            CHECK(countOccurrences(path, "instanceLimitHit=true;") == 1);
        }
        // Instanced objects and the plain ones gathered so far share the same array.
        CHECK(countOccurrences(large, "if(parallelWorkItems.size()+currentObjectCount>=maxObjectCount)") == 2);
        CHECK(countOccurrences(code, "vfLogWarning(") == 1);
    }

    TEST_CASE("both instanced paths of updateObjects write the near edge of the distance fade")
    {
        // The path for 512 or more draw items left instanceData.y at 0, so foliage popped out instead of fading.
        const std::string code = compactSceneSource("MergedMeshBufferScene.cpp");
        const std::string instanced = "obj.flags|=ObjectFlags::Instanced;";
        CHECK(countOccurrences(code, instanced) == 2);
        CHECK(countOccurrences(code, "writeStartFade(obj,meshRender);" + instanced) == 2);
    }

    TEST_CASE("the memory window counts the LODs that are resident now")
    {
        // MergedMeshInfo::submeshes is a copy from before the first LOD was ready, so every mesh counted 0 bytes.
        const std::string code = compactSceneSource("MergedMeshBuffer.cpp");
        const std::string body = bodyOf(code, "MergedMeshBuffer::residentBytes(", "voidMergedMeshBuffer::");
        CHECK(body.find("allSubmeshLocations[mesh.firstSubmeshIndex+i]") != std::string::npos);
        CHECK(body.find("mesh.submeshes") == std::string::npos);
    }
}
