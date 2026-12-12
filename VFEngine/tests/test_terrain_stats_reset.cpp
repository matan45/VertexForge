// VK-1809: the terrain culling stats buffer was zeroed only when it was created, so Debug > Culling Stats >
// Terrain Performance showed totals since then instead of per-frame values. TerrainMeshShaderPipeline::resetStats
// now clears the counters every main-view frame, before the frame's first terrain draw, and leaves the VK-1807
// heartbeat (offset 48) alone. The reset is GPU work recorded in Vulkan command buffers, which the CPU-only Tests
// project cannot run, so the layout is pinned here and the recording is pinned as source text.
#include "doctest.h"

#include <render/gpudriven/GPUDrivenTypes.hpp>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

using render::gpudriven::TerrainCullingStats;

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const fs::path& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    fs::path gpuDrivenDir()
    {
        return fs::path("VFEngine") / "graphics" / "render" / "gpudriven";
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

    // Barrier before the clear < clear < barrier after it, inside one resetStats body.
    void checkClearIsFencedOnBothSides(const std::string& body)
    {
        const size_t before = body.find(
            "cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTaskShaderEXT,vk::PipelineStageFlagBits::eTransfer,");
        const size_t fill = body.find("cmd.fillBuffer(statsBuffer,0,");
        const size_t after = body.find(
            "cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eTaskShaderEXT,");
        REQUIRE(before != std::string::npos);
        REQUIRE(fill != std::string::npos);
        REQUIRE(after != std::string::npos);
        CHECK(before < fill);
        CHECK(fill < after);
        CHECK(countOccurrences(body, "fillBuffer(") == 1);
    }
}

TEST_SUITE("TerrainStatsReset")
{
    TEST_CASE("every terrain counter lies before the heartbeat, in the bytes the reset clears")
    {
        static_assert(offsetof(TerrainCullingStats, totalTiles) == 0);
        // The last counter ends where the heartbeat starts: a counter added after the heartbeat would never be
        // reset, and would fail here.
        static_assert(offsetof(TerrainCullingStats, culledByOcclusion) + sizeof(std::uint32_t)
                      == offsetof(TerrainCullingStats, mainViewHeartbeat));
        // vkCmdFillBuffer needs a size that is a multiple of 4.
        static_assert(offsetof(TerrainCullingStats, mainViewHeartbeat) % 4 == 0);
        CHECK(offsetof(TerrainCullingStats, mainViewHeartbeat) == 48);

        // The GLSL block has the same order: twelve counters, then the heartbeat.
        const std::string glsl = compactSource(fs::path("resources") / "shaders" / "gpudriven" / "task_terrain.glsl");
        CHECK(glsl.find("bufferTerrainStatsBuffer{uinttotalTiles;") != std::string::npos);
        CHECK(glsl.find("uintculledByOcclusion;uintmainViewHeartbeat;") != std::string::npos);
    }

    TEST_CASE("TerrainMeshShaderPipeline::resetStats clears the counters only, fenced on both sides")
    {
        const std::string code = compactSource(gpuDrivenDir() / "terrain" / "TerrainMeshShaderPipelineDispatch.cpp");
        // Up to the next member definition, or the end of the file (VK-1813 removed readStats, which followed).
        const std::string body = bodyOf(code, "voidTerrainMeshShaderPipeline::resetStats(vk::CommandBuffercmd)",
                                        "TerrainMeshShaderPipeline::");

        // Up to the heartbeat, never the whole buffer.
        CHECK(body.find("constexprvk::DeviceSizekCounterBytes=offsetof(TerrainCullingStats,mainViewHeartbeat);")
              != std::string::npos);
        CHECK(body.find("cmd.fillBuffer(statsBuffer,0,kCounterBytes,0);") != std::string::npos);
        CHECK(body.find("sizeof(TerrainCullingStats)") == std::string::npos);
        CHECK(body.find("VK_WHOLE_SIZE") == std::string::npos);
        CHECK(countOccurrences(body, ".offset=0;") == 2);
        CHECK(countOccurrences(body, ".size=kCounterBytes;") == 2);

        checkClearIsFencedOnBothSides(body);

        // Earlier task-stage atomics before the clear; the clear before this frame's atomics.
        CHECK(body.find("beforeClear.srcAccessMask=vk::AccessFlagBits::eShaderWrite;") != std::string::npos);
        CHECK(body.find("beforeClear.dstAccessMask=vk::AccessFlagBits::eTransferWrite;") != std::string::npos);
        CHECK(body.find("afterClear.srcAccessMask=vk::AccessFlagBits::eTransferWrite;") != std::string::npos);
        CHECK(body.find("afterClear.dstAccessMask=vk::AccessFlagBits::eShaderRead|vk::AccessFlagBits::eShaderWrite;")
              != std::string::npos);
    }

    TEST_CASE("MeshShaderPipeline::resetStats orders earlier atomics before its clear too")
    {
        const std::string code = compactSource(gpuDrivenDir() / "scene" / "MeshShaderPipeline.cpp");
        const std::string body = bodyOf(code, "voidMeshShaderPipeline::resetStats(vk::CommandBuffercmd)",
                                        "MeshShaderPipeline::");

        checkClearIsFencedOnBothSides(body);
        CHECK(body.find("beforeClear.srcAccessMask=vk::AccessFlagBits::eShaderWrite;") != std::string::npos);
        CHECK(body.find("beforeClear.dstAccessMask=vk::AccessFlagBits::eTransferWrite;") != std::string::npos);
    }

    TEST_CASE("both GPU-driven dispatch paths reset the terrain counters for the main view, before any terrain work")
    {
        const std::string reset =
            "if(terrain.pipeline&&!GPUDrivenRenderer::isThreadLocalRTTContext())terrain.pipeline->resetStats(cmd);";

        struct DispatchPath
        {
            const char* file;
            const char* signature;
        };
        const DispatchPath paths[] = {
            {"GPUDrivenRendererCompute.cpp", "voidGPUDrivenRenderer::dispatchCompute(vk::CommandBuffercmd,uint32_timageIndex)"},
            {"GPUDrivenRendererGI.cpp", "voidGPUDrivenRenderer::dispatchGraphicsCompute(vk::CommandBuffercmd,uint32_timageIndex)"},
        };

        for (const DispatchPath& path : paths)
        {
            CAPTURE(path.file);
            const std::string code = compactSource(gpuDrivenDir() / path.file);
            CHECK(countOccurrences(code, "terrain.pipeline->resetStats(") == 1);

            const size_t function = code.find(path.signature);
            REQUIRE(function != std::string::npos);
            const size_t meshReset = code.find("meshShaderPipeline->resetStats(cmd);", function);
            const size_t terrainReset = code.find(reset, function);
            const size_t lightCulling = code.find("updateLightCullingState(cmd);", function);
            const size_t earlyReturn = code.find("if(!hasMeshObjects&&!hasTerrainTiles)", function);
            REQUIRE(meshReset != std::string::npos);
            REQUIRE(terrainReset != std::string::npos);
            REQUIRE(lightCulling != std::string::npos);
            REQUIRE(earlyReturn != std::string::npos);

            // Next to the mesh reset, outside any render pass, and before the early return, so a frame
            // without terrain reads 0 instead of the last totals.
            CHECK(meshReset < terrainReset);
            CHECK(terrainReset < lightCulling);
            CHECK(terrainReset < earlyReturn);
        }
    }
}
