#include <doctest.h>

#include <render/common/ReadbackSlots.hpp>
#include <render/common/UpdateChunks.hpp>

#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1928: the main thread and the render thread rewrote mapped scene buffers that the previous frame's GPU work could
// still read. The data now stays on the CPU until the frame's command buffer writes it, in order, into device-local
// memory. The split into chunks is tested directly; the rest needs a device and is pinned as source text.

namespace
{
    namespace fs = std::filesystem;

    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const std::string& relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / "graphics" / "render" / relative;
        REQUIRE_MESSAGE(fs::exists(path), "missing " << path.string());
        std::string code = repo_scan::stripComments(repo_scan::readFile(path));
        std::erase_if(code, [](unsigned char c) { return std::isspace(c) != 0; });
        return code;
    }

    // The text from `signature` to the next `next`; both must exist.
    std::string bodyOf(const std::string& code, const std::string& signature, const std::string& next)
    {
        const size_t start = code.find(signature);
        REQUIRE_MESSAGE(start != std::string::npos, "missing " << signature);
        const size_t end = code.find(next, start + signature.size());
        REQUIRE_MESSAGE(end != std::string::npos, "missing " << next);
        return code.substr(start, end - start);
    }

    // Each needle appears in `body`, in the given order.
    void checkInOrder(const std::string& body, std::initializer_list<const char*> needles)
    {
        size_t from = 0;
        for (const char* needle : needles)
        {
            CAPTURE(std::string(needle));
            const size_t at = body.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + 1;
        }
    }

    struct SceneBuffer
    {
        const char* source;
        const char* buffer; // the buffer argument of its createBuffer() call
    };

    // Buffers with one copy that the CPU changes while frames are in flight.
    constexpr SceneBuffer SCENE_BUFFERS[] = {
        {"common/SharedCameraUBO.cpp", "buffer"},
        {"gpudriven/GPUDrivenCameraBuffer.cpp", "buffer"},
        {"lighting/GPULightBufferManager.cpp", "directionalBuffer"},
        {"lighting/GPULightBufferManager.cpp", "pointBuffer"},
        {"lighting/GPULightBufferManager.cpp", "spotBuffer"},
        {"lighting/GPULightBufferManager.cpp", "countsBuffer"},
        {"lighting/ClusterGridManager.cpp", "paramsBuffer"},
        {"lighting/ClusterGridManager.cpp", "clusterAABBBuffer"},
        {"gi/ProbeStorageBuffer.cpp", "cascadeInfoBuffer"},
        {"shadow/ShadowGPUDataManager.cpp", "shadowDataBuffer"},
        {"shadow/VSMFeedbackPipeline.cpp", "paramsBuffer"},
        {"occlusion/LightOcclusionCulling.cpp", "lightBoundsBuffer"},
        {"occlusion/LightOcclusionCulling.cpp", "cameraBuffer"},
        {"postprocess/effects/DepthOfFieldEffect.cpp", "dofBuffer"},
        {"postprocess/effects/SSAOEffectResources.cpp", "paramsBuffer"},
        {"gi/SSGIPipeline.cpp", "paramsBuffer"},
        {"ssr/SSRPipeline.cpp", "paramsBuffer"},
        {"atmosphere/AtmospherePipeline.cpp", "paramsBuffer"},
        {"atmosphere/AtmospherePipeline.cpp", "compositeParamsBuffer"},
        {"decal/DecalPipeline.cpp", "decalDataBuffer"},
        {"decal/DecalPipeline.cpp", "cameraUBOBuffer"},
        {"postprocess/effects/ColorGradingEffect.cpp", "paramsBuffer"},
        {"volumetric/VolumetricGridManager.cpp", "paramsBuffer"},
        {"volumetric/VolumetricFogComposite.cpp", "paramsBuffer"},
        {"volumetric/FogVolumeBufferManager.cpp", "fogVolumeBuffer"},
        {"vegetation/WindSystem.cpp", "buffer"},
        {"gpudriven/scene/ToonProfileGpuTable.cpp", "deviceBuffer_"},
        {"gpudriven/terrain/TerrainMeshShaderPipeline.cpp", "tileDataBuffer"},
        {"gpudriven/terrain/TerrainMeshShaderPipeline.cpp", "terrainLayerBuffer"},
        {"gpudriven/terrain/TerrainMeshShaderPipeline.cpp", "terrainAntiTilingBuffer"},
        {"gpudriven/terrain/TerrainMeshShaderPipeline.cpp", "parallaxParamsBuffer"},
        {"gpudriven/terrain/TerrainSurfaceMaskTexture.cpp", "paramsBuffer"},
        {"water/WaterMeshBuffer.cpp", "tileSSBO"},
        {"water/WaterPipeline.cpp", "refractionDummyParamsBuffer"},
        {"water/WaterRefractionResources.cpp", "paramsBuffer"},
        {"water/WaterCausticsResources.cpp", "paramsBuffer"},
        {"gpudriven/billboard/BillboardBufferManager.cpp", "instanceBuffer"},
        {"gpudriven/billboard/BillboardBufferManager.cpp", "countBuffer"},
        {"probe/ReflectionProbeBufferManager.cpp", "probeBuffer"},
        {"custom/PluginTextureManager.cpp", "maskParamsBuffer"},
    };
}

TEST_SUITE("SceneUploadsInFlight")
{
    TEST_CASE("an inline update is split at the limit of vkCmdUpdateBuffer")
    {
        const auto chunksOf = [](uint64_t size)
        {
            std::vector<std::pair<uint64_t, uint64_t>> chunks;
            render::common::forEachUpdateChunk(size, [&](uint64_t offset, uint64_t bytes)
            {
                chunks.emplace_back(offset, bytes);
            });
            return chunks;
        };

        using Chunks = std::vector<std::pair<uint64_t, uint64_t>>;
        CHECK(chunksOf(0).empty());
        CHECK((chunksOf(4) == Chunks{{0, 4}}));
        CHECK((chunksOf(65536) == Chunks{{0, 65536}}));
        CHECK((chunksOf(65540) == Chunks{{0, 65536}, {65536, 4}}));
        // The cluster AABBs: 16 * 9 * 24 * 64 bytes.
        CHECK((chunksOf(221184) == Chunks{{0, 65536}, {65536, 65536}, {131072, 65536}, {196608, 24576}}));
    }

    TEST_CASE("the CPU cannot write a scene buffer directly")
    {
        for (const SceneBuffer& scene : SCENE_BUFFERS)
        {
            CAPTURE(std::string(scene.source));
            CAPTURE(std::string(scene.buffer));
            const std::string code = compactSource(scene.source);

            const std::string call = "createBuffer(";
            const std::string buffer = std::string(scene.buffer) + ",";
            size_t creations = 0;
            for (size_t at = code.find(call); at != std::string::npos; at = code.find(call, at + call.size()))
            {
                const size_t comma = code.find(',', at);
                REQUIRE(comma != std::string::npos);
                if (code.compare(comma + 1, buffer.size(), buffer) != 0) continue;
                ++creations;

                const size_t request = code.rfind("BufferInfoRequest", at);
                REQUIRE(request != std::string::npos);
                const std::string setup = code.substr(request, at - request);
                CHECK(setup.find("eTransferDst") != std::string::npos);
                CHECK(setup.find("eDeviceLocal") != std::string::npos);
                CHECK(setup.find("eHost") == std::string::npos);
            }
            CHECK(creations == 1);
        }
    }

    TEST_CASE("a frame records its uploads before the first pass that reads them")
    {
        const std::string code = compactSource("RenderPassHandlerDraw.cpp");

        const std::string draw = bodyOf(code, "RenderPassHandler::draw(constvk::CommandBuffer&", "frameGraph->compile();");
        checkInOrder(draw, {"sharedCameraUBO->recordUpload(commandBuffer);", "reflectionProbes->recordUpload(commandBuffer);",
                            "frameGraph->reset();"});

        const std::string scene = bodyOf(code, "voidRenderPassHandler::drawSceneMeshesGraphManaged(",
                                         "voidRenderPassHandler::drawGPUDrivenMeshPassGraphManaged(");
        checkInOrder(scene, {"updateGPUDrivenSceneData();", "gpuDrivenRenderer->recordSceneUploads(commandBuffer);",
                             "if(!needsMeshPass)", "drawGPUDrivenMeshPassGraphManaged("});

        // The RT shadow dispatches change the light counts.
        const std::string pass = bodyOf(code, "voidRenderPassHandler::drawGPUDrivenMeshPassGraphManaged(",
                                        "recordParallelScenePassGraphManaged(");
        checkInOrder(pass, {"gpuDrivenRenderer->dispatchRTShadow(", "gpuDrivenRenderer->dispatchRTSpotShadow(",
                            "gpuDrivenRenderer->dispatchRTPointShadow(", "gpuDrivenRenderer->recordLightCounts(commandBuffer);"});

        const std::string uploads = bodyOf(compactSource("gpudriven/GPUDrivenRendererScene.cpp"),
                                           "voidGPUDrivenRenderer::recordSceneUploads(", "voidGPUDrivenRenderer::");
        for (const char* upload : {"cameraBuffer->recordUpload(cmd);", "clusterGridManager->uploadToGPU(cmd);",
                                   "windSystem->recordUpload(cmd);",
                                   "->recordUploads(cmd);", "water.meshBuffer->recordUpload(cmd);",
                                   "water.pipeline->recordDummyParams(cmd);", "water.refractionResources->recordUpload(cmd);",
                                   "water.causticsResources->recordUpload(cmd);", "billboard.bufferManager->recordUpload(cmd);"})
        {
            CAPTURE(std::string(upload));
            CHECK(uploads.find(upload) != std::string::npos);
        }
    }

    TEST_CASE("a render texture records its camera in its own command buffer")
    {
        const std::string code = compactSource("RenderTextureViewPort.cpp");
        checkInOrder(code, {"commandBuffer.begin(", "->recordUpload(commandBuffer);", "gpuRenderer->dispatchCompute("});
    }

    TEST_CASE("the scene copies wait for the previous frame's reads")
    {
        const std::string order = "orderUploadsAfterReads(cmd,render::common::sceneReaderStages);";
        const std::string compute = bodyOf(compactSource("gpudriven/GPUDrivenRendererCompute.cpp"),
                                           "voidGPUDrivenRenderer::dispatchCompute(", "batchManager->resetAllBatches(cmd);");
        CHECK(compute.find(order) != std::string::npos);

        const std::string graphics = bodyOf(compactSource("gpudriven/GPUDrivenRendererGI.cpp"),
                                            "voidGPUDrivenRenderer::dispatchGraphicsCompute(",
                                            "batchManager->resetAllBatches(cmd);");
        CHECK(graphics.find(order) != std::string::npos);
    }

    TEST_CASE("a frame reads only results of frames that have finished")
    {
        // While frame N records, frame N - 1 may still run.
        for (const uint32_t skipEvery : {0u, 2u, 3u, 5u})
        {
            CAPTURE(skipEvery);
            render::common::ReadbackSlots slots;
            std::array<uint32_t, core::MAX_FRAMES_IN_FLIGHT> recordedBy{};
            uint32_t newestTaken = 0;
            uint32_t takenCount = 0;
            for (uint32_t frame = 1; frame <= 40; ++frame)
            {
                CAPTURE(frame);
                if (const std::optional<uint32_t> slot = slots.takeFinished())
                {
                    CHECK(recordedBy[*slot] + 2 <= frame);
                    CHECK(recordedBy[*slot] > newestTaken);
                    newestTaken = recordedBy[*slot];
                    ++takenCount;
                    CHECK_FALSE(slots.takeFinished().has_value());
                }
                if (skipEvery != 0 && frame % skipEvery == 0) continue; // nothing to copy in this frame
                recordedBy[slots.record()] = frame;
            }
            CHECK(newestTaken >= 36);
            if (skipEvery == 0) CHECK(takenCount == 38);
        }

        // The other half of the rule: a frame reads before it records.
        checkInOrder(compactSource("OffScreenViewPort.cpp"),
                     {"waitForFences(", "renderPassHandler->readBackLightOcclusionResults();",
                      "commandBuffer=draw(commandBuffer,imageIndex);"});
        const std::string delegates = compactSource("RenderPassHandlerDelegates.cpp");
        const std::string readBack = bodyOf(delegates, "voidRenderPassHandler::readBackLightOcclusionResults()",
                                            "voidRenderPassHandler::onCullingStatsFenceWaited(");
        for (const char* read : {"gpuDrivenRenderer->readBackLightOcclusionResults();", "shadowSystem->readBackFeedback();",
                                 "gpuDrivenRenderer->updateTerrainRVTResidency();", "gpuDrivenRenderer->beginSVTFrame();"})
        {
            CAPTURE(std::string(read));
            CHECK(readBack.find(read) != std::string::npos);
        }
    }

    TEST_CASE("the number of lights after the Hi-Z test comes from the readback")
    {
        const std::string state = bodyOf(compactSource("gpudriven/GPUDrivenRendererCompute.cpp"),
                                         "voidGPUDrivenRenderer::updateLightCullingState(", "voidGPUDrivenRenderer::");
        CHECK(state.find("if(lightCulling.useOcclusion&&lightCulling.hasPrevFrameOcclusionData)"
                         "lightCulling.lightsAfterHiZCull=std::min(lightCulling.lightsAfterHiZCull,"
                         "lightCulling.lightsAfterBVHCull);"
                         "elselightCulling.lightsAfterHiZCull=lightCulling.lightsAfterBVHCull;") != std::string::npos);
    }

    TEST_CASE("a frame never destroys an image or a buffer that a command names")
    {
        // updateGPUDrivenSceneData() can release the terrain surface mask, so its copy is recorded after that.
        const std::string draw = bodyOf(compactSource("RenderPassHandlerDraw.cpp"),
                                        "RenderPassHandler::draw(constvk::CommandBuffer&", "frameGraph->compile();");
        CHECK(draw.find("SurfaceMask") == std::string::npos);
        const std::string uploads = bodyOf(compactSource("gpudriven/terrain/TerrainMeshShaderPipelineDispatch.cpp"),
                                           "voidTerrainMeshShaderPipeline::recordUploads(", "voidTerrainMeshShaderPipeline::");
        checkInOrder(uploads, {"surfaceMask.flushUploads(cmd);", "surfaceMask.recordParams(cmd);"});

        const std::string ocean = bodyOf(compactSource("gpudriven/GPUDrivenRendererWater.cpp"),
                                         "voidGPUDrivenRenderer::cleanupOceanFFT()", "voidGPUDrivenRenderer::");
        checkInOrder(ocean, {"waitIdle();", "water.causticsResources->cleanup();", "band->cleanup();"});
    }

    TEST_CASE("a terrain hit from before the cursor left is never used")
    {
        // The cursor leaves in frame 10 and comes back `away` frames later: 0 is a change of the brush mode, which
        // clears and sets the cursor between two frames.
        constexpr uint32_t leaves = 10;
        for (const uint32_t away : {0u, 1u, 2u, 3u, 7u})
        {
            CAPTURE(away);
            render::common::ReadbackSlots slots;
            std::array<uint32_t, core::MAX_FRAMES_IN_FLIGHT> recordedBy{};
            uint32_t firstTakenAfter = 0;
            for (uint32_t frame = 1; frame <= 30; ++frame)
            {
                CAPTURE(frame);
                if (frame == leaves) slots.dropRecorded();
                if (const std::optional<uint32_t> slot = slots.takeFinished())
                {
                    CHECK(recordedBy[*slot] + 2 <= frame);
                    if (frame >= leaves)
                    {
                        CHECK(recordedBy[*slot] >= leaves + away);
                        if (firstTakenAfter == 0) firstTakenAfter = frame;
                    }
                }
                if (frame >= leaves && frame < leaves + away) continue; // no cursor: nothing to copy
                recordedBy[slots.record()] = frame;
            }
            CHECK(firstTakenAfter == leaves + away + 2);
        }

        const std::string raycast = compactSource("gpudriven/terrain/TerrainRaycastPipeline.cpp");
        checkInOrder(bodyOf(raycast, "voidTerrainRaycastPipeline::clearCursor()", "voidTerrainRaycastPipeline::updateDepth"),
                     {"hasValidCursor=false;", "resultReadback.dropCopies();", "lastResult={};"});
        CHECK(raycast.find("resultReadback.recordCopy(cmd,resultBuffer,RESULT_BUFFER_SIZE);") != std::string::npos);
        CHECK(raycast.find("resultReadback.takeFinished();") != std::string::npos);
        checkInOrder(compactSource("OffScreenViewPort.cpp"),
                     {"waitForFences(", "renderPassHandler->readBackTerrainRaycastResults();",
                      "commandBuffer=draw(commandBuffer,imageIndex);"});
    }

    TEST_CASE("a render texture draws the grass with its own camera")
    {
        const std::string scene = compactSource("gpudriven/GPUDrivenRendererScene.cpp");
        CHECK(bodyOf(scene, "voidGPUDrivenRenderer::beginRTTContext(", "voidGPUDrivenRenderer::endRTTContext()")
                  .find("tlsCameraDescriptorSet=ctx.cameraBuffer->getDescriptorSet();") != std::string::npos);
        CHECK(bodyOf(scene, "voidGPUDrivenRenderer::endRTTContext()", "GPUDrivenRenderer::getThreadLocal")
                  .find("tlsCameraDescriptorSet=nullptr;") != std::string::npos);
        CHECK(bodyOf(compactSource("gpudriven/GPUDrivenRendererVegetation.cpp"), "voidGPUDrivenRenderer::renderGrassDraw(",
                     "voidGPUDrivenRenderer::cleanupVegetation(")
                  .find("getThreadLocalCameraDescriptorSet()") != std::string::npos);
    }

    TEST_CASE("staging and descriptor rings advance with their own use")
    {
        // A ring that somebody else advances can reuse the slot of a frame that still runs.
        CHECK(compactSource("lighting/GPULightBufferManager.hpp").find("advanceStagingFrame") == std::string::npos);
        CHECK(compactSource("shadow/ShadowGPUDataManager.hpp").find("advanceStagingFrame") == std::string::npos);

        const std::string upload = bodyOf(compactSource("shadow/VSMPageTable.cpp"), "voidVSMPageTable::uploadToGPU(",
                                          "dirty=false;");
        checkInOrder(upload, {"currentStagingFrame=(currentStagingFrame+1)%core::MAX_FRAMES_IN_FLIGHT;", "std::memcpy("});

        const std::string feedback = compactSource("shadow/VSMFeedbackPipeline.hpp");
        CHECK(feedback.find("std::array<vk::DescriptorSet,core::MAX_FRAMES_IN_FLIGHT>descriptorSets") != std::string::npos);
        CHECK(feedback.find("lastDescriptorTileCount") == std::string::npos);
        CHECK(feedback.find("setImageCount") == std::string::npos);
    }
}
