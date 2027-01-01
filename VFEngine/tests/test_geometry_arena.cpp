#include <doctest.h>

#include <render/gpudriven/RefusalPause.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1985: the geometry buffers start small, and a GeometryArena gives itself a larger vk::Buffer when an allocation does
// not fit. The device test of it is in gpu/test_gpu_readback.cpp, the arithmetic in test_free_list_allocator.cpp. What needs
// the renderer is checked as source text here: nobody may use the old buffer when it goes, and every descriptor set that
// holds one is written again.

namespace
{
    // A source file of gpudriven without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const char* relativePath)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const auto path = *root / "VFEngine" / "graphics" / "render" / "gpudriven" / relativePath;
        REQUIRE_MESSAGE(std::filesystem::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // The text of a function, from its signature to the start of the next member function of the class.
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& nextFunction)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(nextFunction, start + signature.size());
        return code.substr(start, end == std::string::npos ? std::string::npos : end - start);
    }
}

TEST_SUITE("GeometryArena")
{
    TEST_CASE("VK-1985: a larger buffer takes over only when nothing uses the old one")
    {
        const std::string grow =
            bodyOf(compactSource("GeometryArena.cpp"), "boolGeometryArena::growFor(", "voidGeometryArena::");

        size_t last = 0;
        for (const char* step : {"createBuffer(newCapacity,newBuffer,newAllocation);", // no memory: nothing was touched yet
                                 "uploads->waitAll();", "device->waitRenderQueuesIdle();", "copyElementsTo(newBuffer);",
                                 "destroyBuffer(device->getLogicalDevice(),buffer,allocation,", "buffer=newBuffer;",
                                 "ranges.grow(newCapacity);", "onReplaced();"})
        {
            CAPTURE(step);
            const size_t at = grow.find(step);
            REQUIRE(at != std::string::npos);
            CHECK(at > last);
            last = at;
        }
    }

    TEST_CASE("VK-1985: what the GPU refused is not asked for again at once, but something smaller is")
    {
        using render::gpudriven::RefusalPause;
        using namespace std::chrono_literals;
        const RefusalPause::Clock::time_point start{1h};
        RefusalPause pause;
        CHECK(pause.mayTry(1, start));
        CHECK(pause.mayTry(1, RefusalPause::Clock::time_point{}));

        pause.refused(100, start);
        CHECK_FALSE(pause.mayTry(100, start));
        CHECK_FALSE(pause.mayTry(101, start + 1999ms));
        CHECK(pause.mayTry(99, start));
        CHECK(pause.mayTry(101, start + 2s));

        // The smaller one did not fit either: now it counts, and everything above it waits with it.
        pause.refused(40, start + 1s);
        CHECK_FALSE(pause.mayTry(40, start + 2s));
        CHECK_FALSE(pause.mayTry(100, start + 2s));
        CHECK(pause.mayTry(39, start + 2s));
        CHECK(pause.mayTry(100, start + 3s));

        pause = {}; // everything was freed
        CHECK(pause.mayTry(100, start + 1s));

        // Size 0 is for what has no size: only the time counts.
        pause.refused(0, start);
        CHECK_FALSE(pause.mayTry(0, start + 1999ms));
        CHECK(pause.mayTry(0, start + 2s));
    }

    TEST_CASE("VK-1985: a growth that fails leaves the elements where they are")
    {
        const std::string arena = compactSource("GeometryArena.cpp");
        const std::string grow = bodyOf(arena, "boolGeometryArena::growFor(", "voidGeometryArena::");
        const size_t asks = grow.find("if(!growthPause.mayTry(newCapacity,RefusalPause::Clock::now()))returnfalse;");
        REQUIRE(asks != std::string::npos);
        CHECK(asks < grow.find("createBuffer(newCapacity,"));

        // Every step that can fail is inside the try, and what follows a failure touches the new buffer alone.
        const size_t tries = grow.find("try{");
        const size_t catches = grow.find("catch(conststd::exception&");
        REQUIRE(tries != std::string::npos);
        REQUIRE(catches != std::string::npos);
        CHECK(tries < grow.find("createBuffer(newCapacity,"));
        CHECK(grow.find("copyElementsTo(newBuffer);") < catches);
        const std::string failed = grow.substr(catches, grow.find("returnfalse;", catches) - catches);
        CHECK(failed.find("newBuffer,newAllocation,") != std::string::npos);
        CHECK(failed.find(",buffer,") == std::string::npos);
        CHECK(failed.find("growthPause.refused(newCapacity,") != std::string::npos);

        // endSingleTimeCommands swallows a failed submit: the copy would be missing and nobody would know.
        CHECK(arena.find("endSingleTimeCommands") == std::string::npos);
        const size_t submits = arena.find("device->submitGraphics(submit);");
        REQUIRE(submits != std::string::npos);
        CHECK(submits < arena.find("device->waitGraphicsIdle();", submits));

        // Uploads that could not be waited for are still in flight for the next growth.
        const std::string uploads = compactSource("../../core/TransferManager.cpp");
        const std::string waits = bodyOf(uploads, "voidTransferManager::waitAll(", "voidTransferManager::");
        const size_t wait = waits.find("device.waitForFences(");
        REQUIRE(wait != std::string::npos);
        CHECK(waits.find("pendingTransfers.insert(pendingTransfers.begin(),localPending.begin(),localPending.end());throw;") >
              wait);
        CHECK(waits.find("throw;") != std::string::npos);
    }

    TEST_CASE("VK-1985: a terrain LOD without room waits, and the weights go on")
    {
        const std::string streamer = compactSource("terrain/TerrainStreamManager.cpp");
        const std::string upload =
            bodyOf(streamer, "boolTerrainStreamManager::uploadMissingLOD(", "voidTerrainStreamManager::");
        CHECK(upload.find("if(adapter.mayHaveRoomFor(tile.lodLevels[lodLevel])&&adapter.uploadTileAddLOD(tile,lodLevel))"
                          "returntrue;uploadPutOff=true;returnfalse;") != std::string::npos);

        const std::string fallback =
            bodyOf(streamer, "voidTerrainStreamManager::updateFallbackLODs(", "voidTerrainStreamManager::");
        const size_t weights = fallback.find("adapter.uploadWeightMap(*tile)");
        const size_t geometry = fallback.find("uploadMissingLOD(*tile,FALLBACK_LOD)");
        REQUIRE(weights != std::string::npos);
        REQUIRE(geometry != std::string::npos);
        CHECK(weights < geometry);

        const std::string detail =
            bodyOf(streamer, "voidTerrainStreamManager::updateDetailLODs(", "voidTerrainStreamManager::");
        CHECK(detail.find("uploadMissingLOD(*tile,entry.targetLOD)") != std::string::npos);
        for (const std::string& loop : {fallback, detail})
            CHECK(loop.find("adapter.uploadTileAddLOD(") == std::string::npos);
    }

    TEST_CASE("VK-1985: a tile that waits for room for its weights or heights is reported once")
    {
        // Such a tile asks in every frame, so the arena's owner stays silent and the adapter remembers that it spoke.
        const std::string buffer = compactSource("terrain/TerrainMeshBuffer.cpp");
        const std::string adapter = compactSource("terrain/TerrainGPUAdapter.cpp");
        struct Kind { const char* allocates; const char* uploads; const char* flag; };
        for (const Kind& kind : {Kind{"allocateWeightMap(", "uploadWeightMap(", "weightMapAllocFailed"},
                                 Kind{"allocateHeightField(", "uploadHeightField(", "heightFieldAllocFailed"}})
        {
            CAPTURE(kind.allocates);
            const std::string allocates =
                bodyOf(buffer, std::string("uint32_tTerrainMeshBuffer::") + kind.allocates, "boolTerrainMeshBuffer::");
            CHECK(allocates.find("if(offset==FreeListAllocator::ALLOCATION_FAILED)returnoffset;") != std::string::npos);
            CHECK(allocates.find("vfLog") == std::string::npos);

            const std::string uploads =
                bodyOf(adapter, std::string("boolTerrainGPUAdapter::") + kind.uploads, "boolTerrainGPUAdapter::");
            const std::string flag = kind.flag;
            CHECK(uploads.find("if(!alloc." + flag + "){alloc." + flag + "=true;vfLogError(") != std::string::npos);
        }
    }

    TEST_CASE("VK-1985: the descriptor sets with a geometry buffer are written in one place")
    {
        const std::string scene = compactSource("GPUDrivenRendererScene.cpp");
        const std::string rewrite =
            bodyOf(scene, "voidGPUDrivenRenderer::rewriteGeometryDescriptors(", "GPUDrivenRenderer::resolveTextureSlot(");
        for (const char* pipeline : {"meshShaderPipeline.get()", "transparentMeshShaderPipeline.get()",
                                     "wboitMeshShaderPipeline.get()"})
        {
            CAPTURE(pipeline);
            CHECK(rewrite.find(pipeline) != std::string::npos);
        }

        for (const char* call : {"->updateMeshletDescriptors(", "->updateVertexDescriptors(",
                                 "->updateTerrainBufferDescriptors(", "->updateWeightMapDescriptor("})
        {
            CAPTURE(call);
            CHECK(rewrite.find(call) != std::string::npos);
            CHECK(scene.find(call) == scene.rfind(call));
        }

        const std::string everyFrame =
            bodyOf(scene, "voidGPUDrivenRenderer::updatePipelineDescriptors(", "GPUDrivenRenderer::rewriteGeometryDescriptors(");
        CHECK(everyFrame.find("rewriteGeometryDescriptors();") != std::string::npos);
    }

    TEST_CASE("VK-1985: every owner of an arena reports a new buffer")
    {
        struct Owner
        {
            const char* file;
            const char* created;
            const char* callback;
            const char* initialized;
        };
        for (const Owner& owner :
             {Owner{"GPUDrivenRenderer.cpp", "mergedBuffer=std::make_unique<MergedMeshBuffer>(device);",
                    "mergedBuffer->onGeometryReplaced=[this]{rewriteGeometryDescriptors();};", "mergedBuffer->init("},
              Owner{"GPUDrivenRenderer.cpp", "meshletBuffer=std::make_unique<MeshletBuffer>(device);",
                    "meshletBuffer->onGeometryReplaced=[this]{rewriteGeometryDescriptors();};", "meshletBuffer->init("},
              Owner{"GPUDrivenRendererTerrain.cpp", "terrain.meshBuffer=std::make_unique<TerrainMeshBuffer>(device);",
                    "terrain.meshBuffer->onGeometryReplaced=[this]{rewriteGeometryDescriptors();};",
                    "terrain.meshBuffer->init("}})
        {
            CAPTURE(owner.created);
            const std::string code = compactSource(owner.file);
            const size_t created = code.find(owner.created);
            const size_t callback = code.find(owner.callback);
            const size_t initialized = code.find(owner.initialized);
            REQUIRE(created != std::string::npos);
            REQUIRE(callback != std::string::npos);
            REQUIRE(initialized != std::string::npos);
            CHECK(created < callback);
            CHECK(callback < initialized);
        }

        for (const char* file :
             {"scene/MergedMeshBuffer.cpp", "scene/MeshletBuffer.cpp", "terrain/TerrainMeshBuffer.cpp"})
        {
            CAPTURE(file);
            CHECK(compactSource(file).find("if(onGeometryReplaced)onGeometryReplaced();") != std::string::npos);
        }
    }
}
