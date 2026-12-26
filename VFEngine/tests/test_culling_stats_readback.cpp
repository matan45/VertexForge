#include <doctest.h>

#include "test_repo_scan_helpers.hpp" // pulls in <windows.h>

#include <render/gpudriven/CullingStatsSnapshot.hpp>

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>

// VK-1813: every Debug > Culling Stats poll, and the status bar's four times a second, waited for the GPU three
// times: a device waitIdle plus a one-shot submit for the batch draw counts (IndirectBatchManager::readBackAllStats)
// and a graphics-queue idle each for the meshlet and terrain counters (readStats). The main view now copies all three
// into a per-frame-slot buffer after its scene pass (CullingStatsReadback), and the copy is read once that slot's
// fence has been waited. The layout, the aggregation and the slot latch are pure and pinned here; the recording needs
// Vulkan, so it is pinned as source text.

using render::gpudriven::BatchDrawStats;
using render::gpudriven::CullingStatsSlotLatch;
using render::gpudriven::GPUDrivenStats;
using render::gpudriven::MeshletCullingStats;
using render::gpudriven::TerrainCullingStats;
using render::gpudriven::aggregateBatchDrawStats;
namespace slot = render::gpudriven::cullingStatsSlot;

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

    fs::path graphicsDir()
    {
        return fs::path("VFEngine") / "graphics";
    }

    fs::path gpuDrivenDir()
    {
        return graphicsDir() / "render" / "gpudriven";
    }
}

TEST_SUITE("CullingStatsReadback")
{
    TEST_CASE("one slot holds the meshlet, terrain and batch counters at fixed, aligned offsets")
    {
        static_assert(slot::kMeshletOffset == 0);
        static_assert(slot::kTerrainOffset >= slot::kMeshletOffset + sizeof(MeshletCullingStats));
        static_assert(slot::kBatchOffset >= slot::kTerrainOffset + sizeof(TerrainCullingStats));
        static_assert(slot::kTerrainOffset % alignof(TerrainCullingStats) == 0);
        static_assert(slot::kBatchOffset % alignof(BatchDrawStats) == 0);
        static_assert(slot::kMaxBatchSections ==
                      std::size_t{render::gpudriven::MAX_BATCH_COUNT} * render::gpudriven::MAX_SHADER_GROUPS);
        static_assert(slot::slotBytes(0) == slot::kBatchOffset);

        // The whole terrain block is copied, the VK-1807 heartbeat included; the meshlet block mirrors the shader.
        CHECK(sizeof(MeshletCullingStats) == 20);
        CHECK(sizeof(TerrainCullingStats) == 64);
        CHECK(sizeof(BatchDrawStats) == 32);
        CHECK(slot::slotBytes(slot::kMaxBatchSections * sizeof(BatchDrawStats)) == 96 + 128 * 32);
    }

    TEST_CASE("the batch counters add up exactly as the old blocking readback summed them")
    {
        static_assert(aggregateBatchDrawStats({}).drawCalls == 0);
        static_assert(aggregateBatchDrawStats({}).visibleObjects == 0);

        // drawCount, lodCount0..3, culledByFrustum, culledByOcclusion, culledByDistance
        std::array<BatchDrawStats, 3> sections{};
        sections[0] = BatchDrawStats{5, 2, 1, 1, 1, 10, 3, 4};
        sections[1] = BatchDrawStats{0, 0, 0, 0, 0, 7, 1, 2}; // no draw: no draw call, but its culled counts add up
        sections[2] = BatchDrawStats{2, 0, 2, 0, 0, 0, 0, 1};

        const GPUDrivenStats total = aggregateBatchDrawStats(sections);
        CHECK(total.drawCalls == 2);
        CHECK(total.visibleObjects == 7);
        CHECK(total.objectsLOD0 == 2);
        CHECK(total.objectsLOD1 == 3);
        CHECK(total.objectsLOD2 == 1);
        CHECK(total.objectsLOD3 == 1);
        CHECK(total.culledByFrustum == 17);
        CHECK(total.culledByOcclusion == 4);
        CHECK(total.culledByDistance == 7);
        // CPU-side totals are not the readback's.
        CHECK(total.totalObjects == 0);
        CHECK(total.totalInstances == 0);
    }

    TEST_CASE("a copy is published once, on its own slot's fence")
    {
        static_assert(CullingStatsSlotLatch::kSlotCount == 2); // core::MAX_FRAMES_IN_FLIGHT

        CullingStatsSlotLatch latch;
        CHECK_FALSE(latch.onFenceWaited(0)); // nothing recorded yet
        CHECK_FALSE(latch.onFenceWaited(1));
        CHECK(latch.publishedSerial() == 0);

        const uint64_t first = latch.onRecorded(0);
        CHECK(first == 1);
        CHECK_FALSE(latch.onFenceWaited(1)); // another slot's fence says nothing about slot 0
        CHECK(latch.onFenceWaited(0));
        CHECK(latch.publishedSerial() == first);
        CHECK_FALSE(latch.onFenceWaited(0)); // published once

        // Alternating slots, the two-image case.
        const uint64_t second = latch.onRecorded(1);
        const uint64_t third = latch.onRecorded(0);
        CHECK(latch.onFenceWaited(1));
        CHECK(latch.publishedSerial() == second);
        CHECK(latch.onFenceWaited(0));
        CHECK(latch.publishedSerial() == third);
    }

    TEST_CASE("with three swapchain images the slots repeat, and an older copy never replaces a newer one")
    {
        // Image indices 0, 1, 2, 0, 1 map to slots 0, 1, 0, 0, 1. Each frame waits its slot's fence, then records.
        CullingStatsSlotLatch latch;
        CHECK_FALSE(latch.onFenceWaited(0));
        const uint64_t frame1 = latch.onRecorded(0);
        CHECK_FALSE(latch.onFenceWaited(1));
        const uint64_t frame2 = latch.onRecorded(1);
        CHECK(latch.onFenceWaited(0));
        CHECK(latch.publishedSerial() == frame1);
        const uint64_t frame3 = latch.onRecorded(0);
        CHECK(latch.onFenceWaited(0));
        CHECK(latch.publishedSerial() == frame3);
        latch.onRecorded(0);

        // Frame 2's copy is complete, but frame 3's is already published: frame 2 is dropped.
        CHECK(frame2 < frame3);
        CHECK_FALSE(latch.onFenceWaited(1));
        CHECK(latch.publishedSerial() == frame3);
    }

    TEST_CASE("slots out of range are ignored")
    {
        CullingStatsSlotLatch latch;
        CHECK(latch.onRecorded(2) == 0);
        CHECK(latch.onRecorded(0xFFFFFFFFu) == 0);
        CHECK_FALSE(latch.onFenceWaited(2));
        CHECK(latch.publishedSerial() == 0);

        CHECK(latch.onRecorded(1) == 1);
        CHECK(latch.onFenceWaited(1));
    }

    TEST_CASE("Culling Stats reads the published counters and nothing on that path waits for the GPU")
    {
        const std::string collector =
            compactSource(graphicsDir() / "controllers" / "offscreen" / "CullingStatsCollector.cpp");
        for (const char* gone : {"updateStatsFromGPU", "getMeshletCullingStats", "getTerrainCullingStats",
                                 "waitIdle", "waitGraphicsIdle"})
        {
            CAPTURE(gone);
            CHECK(collector.find(gone) == std::string::npos);
        }
        CHECK(countOccurrences(collector, "gpuDrivenRenderer->getCullingStatsSnapshot()") == 1);

        // The blocking readbacks are gone.
        const fs::path stillPinned[] = {
            gpuDrivenDir() / "scene" / "MeshShaderPipeline.hpp",
            gpuDrivenDir() / "scene" / "MeshShaderPipeline.cpp",
            gpuDrivenDir() / "terrain" / "TerrainMeshShaderPipeline.hpp",
            gpuDrivenDir() / "terrain" / "TerrainMeshShaderPipelineDispatch.cpp",
            gpuDrivenDir() / "scene" / "IndirectBatchManager.hpp",
            gpuDrivenDir() / "scene" / "IndirectBatchManager.cpp",
            gpuDrivenDir() / "GPUDrivenRenderer.hpp",
            gpuDrivenDir() / "GPUDrivenRendererQuery.cpp",
            gpuDrivenDir() / "GPUDrivenRendererTerrain.cpp",
        };
        for (const fs::path& file : stillPinned)
        {
            CAPTURE(file.string());
            const std::string code = compactSource(file);
            CHECK(code.find("readStats(") == std::string::npos);
            CHECK(code.find("readBackAllStats") == std::string::npos);
            CHECK(code.find("readBackAggregatedStats") == std::string::npos);
            CHECK(code.find("updateStatsFromGPU") == std::string::npos);
        }
        // Only IndirectBatchManager::cleanup still waits.
        CHECK(countOccurrences(compactSource(gpuDrivenDir() / "scene" / "IndirectBatchManager.cpp"), "waitIdle()") == 1);

        // The per-frame path of the readback waits for nothing either.
        const std::string readback = compactSource(gpuDrivenDir() / "CullingStatsReadback.cpp");
        const std::string record =
            bodyOf(readback, "voidCullingStatsReadback::record(", "voidCullingStatsReadback::onFenceWaited(");
        const std::string fenceWaited =
            bodyOf(readback, "voidCullingStatsReadback::onFenceWaited(", "CullingStatsSnapshotCullingStatsReadback::latest()");
        const size_t latestAt = readback.find("CullingStatsSnapshotCullingStatsReadback::latest()");
        REQUIRE(latestAt != std::string::npos);
        const std::string latest = readback.substr(latestAt); // the last function in the file
        for (const std::string* body : {&record, &fenceWaited, &latest})
        {
            CHECK(body->find("waitIdle") == std::string::npos);
            CHECK(body->find("waitGraphicsIdle") == std::string::npos);
            CHECK(body->find("waitForFences") == std::string::npos);
        }
    }

    TEST_CASE("the copy is ordered after the counters' writers and made visible to the host")
    {
        const std::string readback = compactSource(gpuDrivenDir() / "CullingStatsReadback.cpp");
        const std::string record =
            bodyOf(readback, "voidCullingStatsReadback::record(", "voidCullingStatsReadback::onFenceWaited(");

        const size_t toCopy =
            record.find("cmd.pipelineBarrier(writerStages,vk::PipelineStageFlagBits::eTransfer,{},toCopy,{},{});");
        const size_t copy = record.find("cmd.copyBuffer(source,destination,region);");
        const size_t toHost = record.find(
            "cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,"
            "vk::PipelineStageFlagBits::eAllCommands|vk::PipelineStageFlagBits::eHost,{},{},toHost,{});");
        const size_t recorded = record.find("latch.onRecorded(slot);");
        REQUIRE(toCopy != std::string::npos);
        REQUIRE(copy != std::string::npos);
        REQUIRE(toHost != std::string::npos);
        REQUIRE(recorded != std::string::npos);
        CHECK(toCopy < copy);
        CHECK(copy < toHost);
        CHECK(toHost < recorded);

        CHECK(record.find("vk::PipelineStageFlagswriterStages=vk::PipelineStageFlagBits::eComputeShader;") != std::string::npos);
        CHECK(record.find("writerStages|=vk::PipelineStageFlagBits::eTaskShaderEXT;") != std::string::npos);
        CHECK(record.find("toCopy.srcAccessMask=vk::AccessFlagBits::eShaderWrite;") != std::string::npos);
        CHECK(record.find("toCopy.dstAccessMask=vk::AccessFlagBits::eTransferRead;") != std::string::npos);
        CHECK(record.find("toHost.srcAccessMask=vk::AccessFlagBits::eTransferWrite;") != std::string::npos);
        CHECK(record.find("toHost.dstAccessMask=vk::AccessFlagBits::eHostRead;") != std::string::npos);
        // A missing source reads as zeros.
        CHECK(record.find("cmd.fillBuffer(destination,offset+copied,bytes-copied,0);") != std::string::npos);

        // Both counter buffers can be copied from.
        const std::string meshPipeline = compactSource(gpuDrivenDir() / "scene" / "MeshShaderPipeline.cpp");
        CHECK(bodyOf(meshPipeline, "voidMeshShaderPipeline::createStatsBuffer()", "voidMeshShaderPipeline::")
                  .find("vk::BufferUsageFlagBits::eTransferSrc") != std::string::npos);
        const std::string terrainPipeline = compactSource(gpuDrivenDir() / "terrain" / "TerrainMeshShaderPipeline.cpp");
        CHECK(bodyOf(terrainPipeline, "voidTerrainMeshShaderPipeline::createStatsBuffer()", "voidTerrainMeshShaderPipeline::")
                  .find("vk::BufferUsageFlagBits::eTransferSrc") != std::string::npos);
    }

    TEST_CASE("the main view copies after its scene pass and publishes once that slot's fence was waited")
    {
        // Main view only, in the slot the offscreen fences use.
        const std::string query = compactSource(gpuDrivenDir() / "GPUDrivenRendererQuery.cpp");
        const std::string recordCall = bodyOf(query, "voidGPUDrivenRenderer::recordCullingStatsReadback(",
                                              "voidGPUDrivenRenderer::onCullingStatsFenceWaited(");
        CHECK(recordCall.find("isThreadLocalRTTContext()") != std::string::npos);
        CHECK(recordCall.find("cullingStatsReadback->record(cmd,imageIndex%core::MAX_FRAMES_IN_FLIGHT,sources);")
              != std::string::npos);

        // After both scene-pass recorders, before the decals.
        const std::string draw = compactSource(graphicsDir() / "render" / "RenderPassHandlerDraw.cpp");
        CHECK(countOccurrences(draw, "recordCullingStatsReadback(") == 1);
        const size_t function = draw.find("voidRenderPassHandler::drawGPUDrivenMeshPassGraphManaged(");
        REQUIRE(function != std::string::npos);
        const size_t parallel = draw.find("recordParallelScenePassGraphManaged(commandBuffer,imageIndex,", function);
        const size_t inlinePass = draw.find("recordInlineScenePassGraphManaged(commandBuffer,imageIndex,", function);
        const size_t copy = draw.find("gpuDrivenRenderer->recordCullingStatsReadback(commandBuffer,imageIndex);", function);
        const size_t decals = draw.find("decalPipeline->renderGraphManaged(commandBuffer,imageIndex);", function);
        REQUIRE(parallel != std::string::npos);
        REQUIRE(inlinePass != std::string::npos);
        REQUIRE(copy != std::string::npos);
        REQUIRE(decals != std::string::npos);
        CHECK(parallel < copy);
        CHECK(inlinePass < copy);
        CHECK(copy < decals);

        // Read after the slot's fence was waited, before the frame records into that slot again.
        const std::string viewport = compactSource(graphicsDir() / "render" / "OffScreenViewPort.cpp");
        const size_t render = viewport.find("vk::DescriptorSetOffScreenViewPort::render(");
        REQUIRE(render != std::string::npos);
        const size_t fence = viewport.find("waitForFences(1,&inFlightFences[currentFrame]", render);
        const size_t pixels = viewport.find("viewportReadback.onFenceWaited(currentFrame);", render);
        const size_t counters = viewport.find("renderPassHandler->onCullingStatsFenceWaited(currentFrame);", render);
        const size_t drawCall = viewport.find("draw(commandBuffer,imageIndex);", render);
        REQUIRE(fence != std::string::npos);
        REQUIRE(pixels != std::string::npos);
        REQUIRE(counters != std::string::npos);
        REQUIRE(drawCall != std::string::npos);
        CHECK(fence < pixels);
        CHECK(pixels < counters);
        CHECK(counters < drawCall);

        // Created with the batch manager's draw-count size, destroyed with the renderer.
        const std::string renderer = compactSource(gpuDrivenDir() / "GPUDrivenRenderer.cpp");
        CHECK(renderer.find("cullingStatsReadback->init(batchManager->getCombinedDrawCountBufferSize())")
              != std::string::npos);
        CHECK(renderer.find("cullingStatsReadback->cleanup();") != std::string::npos);
    }
}
