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

namespace
{
    using render::gpudriven::FreeListAllocator;
    using render::gpudriven::LODDrawInfo;
    using render::gpudriven::SubmeshLocation;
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

    std::string compactStreamingSource()
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        std::string code = repo_scan::stripComments(repo_scan::readFile(
            *root / "VFEngine" / "graphics" / "render" / "gpudriven" / "scene" / "MergedMeshBufferStreaming.cpp"));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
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

    TEST_CASE("the mesh buffer frees geometry through the helper only")
    {
        const std::string code = compactStreamingSource();
        const size_t reserve = code.find("MergedMeshBuffer::reserveMesh(");
        const size_t upload = code.find("MergedMeshBuffer::uploadLOD(");
        const size_t release = code.find("voidMergedMeshBuffer::freeMesh(");
        const size_t end = code.find("voidMergedMeshBuffer::setPersistentMode(");
        REQUIRE(reserve < upload);
        REQUIRE(upload < release);
        REQUIRE(release < end);
        REQUIRE(end != std::string::npos);

        const std::string failed = code.substr(reserve, upload - reserve);
        CHECK(failed.find("freeSubmeshGeometry(loc,vertexAllocator,indexAllocator);") != std::string::npos);
        CHECK(failed.find("freeSubmeshGeometry(reserved,vertexAllocator,indexAllocator);") != std::string::npos);
        const std::string freed = code.substr(release, end - release);
        CHECK(freed.find("freeSubmeshGeometry(loc,vertexAllocator,indexAllocator);") != std::string::npos);
        CHECK(freed.find("Allocator.free(") == std::string::npos);
    }
}
