// VK-1896 / VK-1897: the GPU object slots of streamed World-mode entities.
// VK-1897: MergedMeshBuffer mapped an entity to ONE slot although it uploads one object per submesh, so only the last
// submesh was drawn, and an eviction or a sector unload freed one slot and leaked the others. ObjectSlotTable keeps
// them all.
// VK-1896: the LOD mask was copied into the object once, at upload. A mesh streams LOD3 first, so an object uploaded
// early stayed at LOD3. refreshSubmeshGeometry() now rewrites it when the submesh's LODs change.
// MergedMeshBuffer needs a core::Device and GPUObjectStreamManager needs a MergedMeshBuffer, so the slot and geometry
// logic runs here for real and its call sites are checked as source text.

#include <doctest.h>

#include <render/gpudriven/FreeListAllocator.hpp>
#include <render/gpudriven/GPUDrivenTypes.hpp>
#include <render/gpudriven/scene/ObjectSlotTable.hpp>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using render::gpudriven::FreeListAllocator;
using render::gpudriven::GPUObjectData;
using render::gpudriven::LODStreamState;
using render::gpudriven::MergedMeshInfo;
using render::gpudriven::ObjectSlotTable;
using render::gpudriven::StreamedSlot;
using render::gpudriven::SubmeshLocation;
using render::gpudriven::refreshSubmeshGeometry;
using render::gpudriven::streamedSubmeshes;
using render::gpudriven::writeSubmeshGeometry;

namespace
{
    namespace fs = std::filesystem;

    // A submesh as reserveMesh leaves it: every range allocated, no bounds, no LOD ready. Each number is unique.
    SubmeshLocation reservedSubmesh()
    {
        SubmeshLocation location{};
        location.submeshName = "body";
        location.aabbMin = glm::vec3(0.0f);
        location.aabbMax = glm::vec3(0.0f);
        for (uint32_t lod = 0; lod < render::gpudriven::LOD_LEVEL_COUNT; ++lod)
        {
            const uint32_t base = (lod + 1) * 100;
            location.lods[lod].vertexOffset = base + 1;
            location.lods[lod].indexOffset = base + 2;
            location.lods[lod].indexCount = base + 3;
            location.lods[lod].vertexCount = base + 4;
            location.meshletLods[lod].meshletOffset = base + 5;
            location.meshletLods[lod].meshletCount = base + 6;
            location.meshletLods[lod].baseVertexOffset = base + 7;
        }
        return location;
    }

    uint32_t bitsOf(float value)
    {
        uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }

    // Allocates `count` slots as GPUObjectStreamManager::processUploads does; empty when the pool runs out.
    std::vector<StreamedSlot> allocateSlots(FreeListAllocator& allocator, uint32_t count)
    {
        std::vector<StreamedSlot> slots;
        for (uint32_t submesh = 0; submesh < count; ++submesh)
        {
            const uint32_t slot = allocator.allocate(1);
            if (slot == FreeListAllocator::ALLOCATION_FAILED) return {};
            allocator.markUsed(1);
            slots.push_back({slot, submesh});
        }
        return slots;
    }

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactGpuDrivenSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / "graphics" / "render" / "gpudriven" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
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

TEST_SUITE("ObjectSlotTable")
{
    TEST_CASE("an entity keeps one slot per submesh, and releasing it gives them all back")
    {
        ObjectSlotTable table;
        table.assign(7, {{10, 0}, {11, 1}, {12, 2}});
        table.assign(8, {{20, 5}});
        CHECK(table.slotCount() == 4);

        std::vector<uint32_t> active(16, 999);
        REQUIRE(table.collect(active) == 4);
        std::sort(active.begin(), active.begin() + 4);
        CHECK(active[0] == 10);
        CHECK(active[1] == 11);
        CHECK(active[2] == 12);
        CHECK(active[3] == 20);
        CHECK(active[4] == 999); // the tail is not touched

        const auto slots = table.slotsOf(7);
        REQUIRE(slots.size() == 3);
        CHECK(slots[1].slot == 11);
        CHECK(slots[1].submeshLocation == 1);

        const std::vector<StreamedSlot> released = table.release(7);
        REQUIRE(released.size() == 3);
        CHECK(released[0].slot == 10);
        CHECK(released[2].slot == 12);
        CHECK(table.slotCount() == 1);
        CHECK(table.slotsOf(7).empty());
        CHECK(table.release(7).empty());

        table.clear();
        CHECK(table.slotCount() == 0);
        CHECK(table.collect(active) == 0);
    }

    TEST_CASE("assigning again replaces the entity's slots")
    {
        ObjectSlotTable table;
        table.assign(7, {{1, 0}, {2, 1}});
        table.assign(7, {{3, 0}});
        CHECK(table.slotCount() == 1);
        REQUIRE(table.slotsOf(7).size() == 1);
        CHECK(table.slotsOf(7)[0].slot == 3);

        table.assign(7, {});
        CHECK(table.slotCount() == 0);
        CHECK(table.slotsOf(7).empty());
    }

    TEST_CASE("collect never writes past the active index list")
    {
        ObjectSlotTable table;
        table.assign(1, {{1, 0}, {2, 1}});
        table.assign(2, {{3, 0}, {4, 1}});

        std::vector<uint32_t> active(3, 0);
        CHECK(table.collect(active) == 3);
        CHECK(std::count(active.begin(), active.end(), 0u) == 0);
    }

    TEST_CASE("forEach visits every slot once")
    {
        ObjectSlotTable table;
        table.assign(1, {{1, 0}, {2, 1}});
        table.assign(2, {{3, 4}});

        std::vector<uint32_t> visited;
        table.forEach([&visited](const StreamedSlot& streamed) { visited.push_back(streamed.slot); });
        std::sort(visited.begin(), visited.end());
        CHECK(visited == std::vector<uint32_t>{1, 2, 3});
    }

    TEST_CASE("streaming a mesh with three submeshes in and out leaks no slot")
    {
        // Room for two such entities. Freeing one slot of the three ran this pool dry on the second round.
        FreeListAllocator allocator;
        allocator.reset(6);
        ObjectSlotTable table;

        for (uint32_t round = 0; round < 1000; ++round)
        {
            CAPTURE(round);
            for (uint64_t uuid : {1ull, 2ull})
            {
                std::vector<StreamedSlot> slots = allocateSlots(allocator, 3);
                REQUIRE(slots.size() == 3);
                table.assign(uuid, std::move(slots));
            }

            std::vector<uint32_t> active(6);
            REQUIRE(table.collect(active) == 6);
            std::sort(active.begin(), active.end());
            REQUIRE(std::adjacent_find(active.begin(), active.end()) == active.end());

            for (uint64_t uuid : {1ull, 2ull})
            {
                for (const StreamedSlot& streamed : table.release(uuid))
                    allocator.free(streamed.slot, 1);
            }
            REQUIRE(table.slotCount() == 0);
        }
    }
}

TEST_SUITE("StreamedSubmeshGeometry")
{
    TEST_CASE("an entity draws every submesh of its mesh, or only the one it names")
    {
        MergedMeshInfo mesh{};
        mesh.firstSubmeshIndex = 40;
        mesh.submeshCount = 3;

        CHECK(streamedSubmeshes(mesh, -1) == std::vector<uint32_t>{40, 41, 42});
        CHECK(streamedSubmeshes(mesh, 0) == std::vector<uint32_t>{40});
        CHECK(streamedSubmeshes(mesh, 2) == std::vector<uint32_t>{42});
        CHECK(streamedSubmeshes(mesh, 3).empty());
        CHECK(streamedSubmeshes(MergedMeshInfo{}, -1).empty());
    }

    TEST_CASE("the submesh's ranges land in their own lanes")
    {
        SubmeshLocation location = reservedSubmesh();
        location.lodStates[1] = LODStreamState::Ready;

        GPUObjectData obj{};
        writeSubmeshGeometry(obj, location);

        CHECK((obj.lod0Data == glm::uvec4(101, 102, 103, 104)));
        CHECK((obj.lod1Data == glm::uvec4(201, 202, 203, 204)));
        CHECK((obj.lod2Data == glm::uvec4(301, 302, 303, 304)));
        CHECK((obj.lod3Data == glm::uvec4(401, 402, 403, 404)));
        CHECK((glm::uvec3(obj.meshletLod0) == glm::uvec3(105, 106, 107)));
        CHECK((glm::uvec3(obj.meshletLod1) == glm::uvec3(205, 206, 207)));
        CHECK((glm::uvec3(obj.meshletLod2) == glm::uvec3(305, 306, 307)));
        CHECK((glm::uvec3(obj.meshletLod3) == glm::uvec3(405, 406, 407)));
        CHECK(obj.availableLODMask == 0b0010u);
    }

    TEST_CASE("an object uploaded at LOD3 gains the finer LODs as they arrive")
    {
        SubmeshLocation location = reservedSubmesh();
        location.lodStates[3] = LODStreamState::Ready;
        GPUObjectData obj{};
        writeSubmeshGeometry(obj, location);
        REQUIRE(obj.availableLODMask == 0b1000u);

        // Uploading is not drawable yet.
        location.lodStates[0] = LODStreamState::Uploading;
        CHECK_FALSE(refreshSubmeshGeometry(obj, location));
        CHECK(obj.availableLODMask == 0b1000u);

        location.lodStates[0] = LODStreamState::Ready;
        CHECK(refreshSubmeshGeometry(obj, location));
        CHECK(obj.availableLODMask == 0b1001u);

        CHECK_FALSE(refreshSubmeshGeometry(obj, location));
    }

    TEST_CASE("a slot taken before its submesh streamed in gets the bounds with the first LOD")
    {
        SubmeshLocation location = reservedSubmesh();
        GPUObjectData obj{};
        writeSubmeshGeometry(obj, location);
        REQUIRE(obj.availableLODMask == 0u); // the culls skip mask 0
        REQUIRE((glm::vec3(obj.aabbMax) == glm::vec3(0.0f)));

        location.aabbMin = glm::vec3(-1.0f, -2.0f, -3.0f);
        location.aabbMax = glm::vec3(4.0f, 5.0f, 6.0f);
        location.lodStates[3] = LODStreamState::Ready;
        CHECK(refreshSubmeshGeometry(obj, location));
        CHECK(obj.availableLODMask == 0b1000u);
        CHECK((glm::vec3(obj.aabbMin) == location.aabbMin));
        CHECK((glm::vec3(obj.aabbMax) == location.aabbMax));
    }

    TEST_CASE("a freed mesh takes the object out of the culls")
    {
        SubmeshLocation location = reservedSubmesh();
        location.lodStates.fill(LODStreamState::Ready);
        GPUObjectData obj{};
        writeSubmeshGeometry(obj, location);
        REQUIRE(obj.availableLODMask == 0b1111u);

        location.lodStates.fill(LODStreamState::NotRequested);
        CHECK(refreshSubmeshGeometry(obj, location));
        CHECK(obj.availableLODMask == 0u);
    }

    TEST_CASE("a refresh keeps what belongs to the object")
    {
        const uint32_t instanceCount = 1;
        GPUObjectData obj{};
        obj.aabbMin.w = 2500.0f;                                           // squared draw distance
        std::memcpy(&obj.aabbMax.w, &instanceCount, sizeof(instanceCount)); // a uint, not a float
        obj.meshletLod3.w = 77;                                            // bone offset
        obj.flags = 0x1234u;
        obj.textureIndices0 = glm::uvec4(9, 8, 7, 6);

        SubmeshLocation location = reservedSubmesh();
        location.aabbMin = glm::vec3(-1.0f);
        location.aabbMax = glm::vec3(1.0f);
        location.lodStates[2] = LODStreamState::Ready;
        REQUIRE(refreshSubmeshGeometry(obj, location));

        CHECK(obj.aabbMin.w == 2500.0f);
        CHECK(bitsOf(obj.aabbMax.w) == instanceCount);
        CHECK(obj.meshletLod3.w == 77u);
        CHECK(obj.flags == 0x1234u);
        CHECK((obj.textureIndices0 == glm::uvec4(9, 8, 7, 6)));
    }
}

TEST_SUITE("ObjectStreamingSources")
{
    TEST_CASE("every path that drops a streamed object frees all of its slots")
    {
        const std::string header = compactGpuDrivenSource("scene/GPUObjectStreamManager.hpp");
        const std::string code = compactGpuDrivenSource("scene/GPUObjectStreamManager.cpp");

        // The single slot the entry remembered; the table is the only record now.
        CHECK(header.find("gpuSlot") == std::string::npos);
        CHECK(code.find("gpuSlot") == std::string::npos);

        const std::string next = "GPUObjectStreamManager::";
        for (const char* function : {"cleanup()", "unregisterSectorObjects(uint64_tsectorId)",
                                     "requeue(uint64_tuuid,ObjectStreamEntry&entry)", "processEvictions()"})
        {
            CAPTURE(function);
            CHECK(countOccurrences(bodyOf(code, next + function, next), "buffer.freeEntitySlots(uuid)") == 1);
        }
    }

    TEST_CASE("resident objects are refreshed after a LOD state change, before new ones upload")
    {
        const std::string buffer = compactGpuDrivenSource("scene/MergedMeshBufferStreaming.cpp");
        const std::string next = "MergedMeshBuffer::";
        CHECK(bodyOf(buffer, "voidMergedMeshBuffer::markLODReady(", "SubmeshLocation*" + next)
                  .find("lodStates[lodLevel]=LODStreamState::Ready;lodStatesChanged=true;") != std::string::npos);
        CHECK(bodyOf(buffer, "voidMergedMeshBuffer::freeMesh(", "void" + next + "setPersistentMode")
                  .find("lodStatesChanged=true;") != std::string::npos);

        const std::string manager = compactGpuDrivenSource("scene/GPUObjectStreamManager.cpp");
        const std::string update = bodyOf(manager, "voidGPUObjectStreamManager::update(", "voidGPUObjectStreamManager::");
        const size_t refresh = update.find("buffer.refreshStreamedSlots();");
        const size_t uploads = update.find("processUploads(resolvers,registry);");
        REQUIRE(refresh != std::string::npos);
        REQUIRE(uploads != std::string::npos);
        CHECK(refresh < uploads);
    }

    TEST_CASE("a moved bone range and a render-texture binding reach every submesh")
    {
        const std::string code = compactGpuDrivenSource("GPUDrivenRendererScene.cpp");
        const std::string bones = bodyOf(code, "voidGPUDrivenRenderer::patchBoneOffsetsInGPUData(", "voidGPUDrivenRenderer::");
        CHECK(bones.find("for(constStreamedSlot&streamed:mergedBuffer->getEntitySlots(") != std::string::npos);
        const std::string textures =
            bodyOf(code, "voidGPUDrivenRenderer::patchRenderTextureMaterialSlots(", "voidGPUDrivenRenderer::");
        CHECK(textures.find("for(constStreamedSlot&streamed:slots)") != std::string::npos);
    }

    TEST_CASE("both instanced paths of updateObjects write the near edge of the distance fade")
    {
        // The path for 512 or more draw items left instanceData.y at 0, so foliage popped out instead of fading.
        const std::string code = compactGpuDrivenSource("scene/MergedMeshBufferScene.cpp");
        const std::string instanced = "obj.flags|=ObjectFlags::Instanced;";
        CHECK(countOccurrences(code, instanced) == 2);
        CHECK(countOccurrences(code, "writeStartFade(obj,meshRender);" + instanced) == 2);
    }

    TEST_CASE("the memory window counts the LODs that are resident now")
    {
        // MergedMeshInfo::submeshes is a copy from before the first LOD was ready, so every mesh counted 0 bytes.
        const std::string code = compactGpuDrivenSource("scene/MergedMeshBuffer.cpp");
        const std::string body = bodyOf(code, "MergedMeshBuffer::residentBytes(", "voidMergedMeshBuffer::");
        CHECK(body.find("allSubmeshLocations[mesh.firstSubmeshIndex+i]") != std::string::npos);
        CHECK(body.find("mesh.submeshes") == std::string::npos);
    }
}
