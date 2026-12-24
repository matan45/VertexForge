#include <doctest.h>

#include <render/vfx/compute/GPUVFXTypes.hpp>
#include <render/vfx/compute/VFXPerFrameContents.hpp>

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// The particle simulation and its draws read buffers that the CPU writes in every tick. They were written on the main
// thread, straight into memory that the frames in flight still read. And a paused Play, which ticks nothing, simulated
// the last tick again in every rendered frame. The copy logic is tested directly; what needs a device is pinned as
// source text.

namespace
{
    namespace fs = std::filesystem;
    // A source file without comments and without any whitespace, so the checks survive reformatting.
    std::string compactSource(const char* relative)
    {
        const auto root = repo_scan::findRepoRoot();
        REQUIRE_MESSAGE(root.has_value(), "could not locate the repo root from Tests.exe");
        const fs::path path = *root / "VFEngine" / relative;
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
            CAPTURE(needle);
            const size_t at = body.find(needle, from);
            REQUIRE(at != std::string::npos);
            from = at + 1;
        }
    }

    constexpr size_t COPY_SIZE = 16;

    // The two copies of a small buffer, as the GPU would read them.
    struct Copies
    {
        std::array<std::array<uint8_t, COPY_SIZE>, core::MAX_FRAMES_IN_FLIGHT> bytes{};
        render::vfx::VFXPerFrameContents contents;

        Copies() { contents.reset(COPY_SIZE); }

        void write(size_t offset, size_t size, uint8_t value)
        {
            std::memset(static_cast<uint8_t*>(contents.data()) + offset, value, size);
            contents.markChanged(offset, size);
        }
        void record(uint32_t copy) { contents.flush(copy, bytes[copy].data()); }
    };

    struct GraphicsPipeline
    {
        const char* name;
        const char* layoutFile;
        const char* renderFile;
    };
    constexpr std::array<GraphicsPipeline, 4> GRAPHICS_PIPELINES = {{
        {"billboard", "graphics/render/vfx/scene/VFXSceneGPUPipelineSetup.cpp",
         "graphics/render/vfx/scene/VFXSceneGPUPipelineRender.cpp"},
        {"mesh", "graphics/render/vfx/mesh/VFXMeshGPUPipeline.cpp",
         "graphics/render/vfx/mesh/VFXMeshGPUPipelineRender.cpp"},
        {"ribbon", "graphics/render/vfx/ribbon/VFXRibbonGPUPipeline.cpp",
         "graphics/render/vfx/ribbon/VFXRibbonGPUPipelineRender.cpp"},
        {"distortion", "graphics/render/vfx/distortion/VFXDistortionPipelineSetup.cpp",
         "graphics/render/vfx/distortion/VFXDistortionPipeline.cpp"},
    }};
}

TEST_SUITE("VfxFramesInFlight")
{
    TEST_CASE("VFX per-frame contents: a write changes only the copy of the frame being recorded")
    {
        Copies buffer;
        buffer.write(4, 4, 0x11);
        CHECK(buffer.bytes[0][4] == 0);
        CHECK(buffer.bytes[1][4] == 0);

        buffer.record(1);
        CHECK(buffer.bytes[1][3] == 0);
        CHECK(buffer.bytes[1][4] == 0x11);
        CHECK(buffer.bytes[1][7] == 0x11);
        CHECK(buffer.bytes[1][8] == 0);
        CHECK(buffer.bytes[0][4] == 0); // may still be read by the previous frame

        buffer.record(0);
        CHECK(buffer.bytes[0][4] == 0x11);
    }

    TEST_CASE("VFX per-frame contents: a copy gets each change once, and every change made while it waited")
    {
        Copies buffer;
        buffer.write(0, 2, 0x11);
        buffer.record(0);
        buffer.write(10, 2, 0x22);
        buffer.write(12, 1, 0x33);
        buffer.write(12, 1, 0x44);

        buffer.bytes[0][0] = 0x77; // a second copy of the first write would undo this mark
        buffer.record(0);
        CHECK(buffer.bytes[0][0] == 0x77);
        CHECK(buffer.bytes[0][10] == 0x22);
        CHECK(buffer.bytes[0][12] == 0x44);

        buffer.record(1); // it missed all four writes
        CHECK(buffer.bytes[1][0] == 0x11);
        CHECK(buffer.bytes[1][11] == 0x22);
        CHECK(buffer.bytes[1][12] == 0x44);

        buffer.bytes[1][10] = 0x77;
        buffer.record(1);
        CHECK(buffer.bytes[1][10] == 0x77);
    }

    TEST_CASE("VFX per-frame buffer: the dynamic offset follows the buffer manager's current copy")
    {
        uint32_t currentCopy = 0;
        const render::vfx::GPUVFXFrameBuffer buffer{vk::Buffer{}, 512, &currentCopy};
        CHECK(buffer.dynamicOffset() == 0);
        currentCopy = 1;
        CHECK(buffer.currentCopy() == 1);
        CHECK(buffer.dynamicOffset() == 512);

        CHECK(render::vfx::GPUVFXFrameBuffer{}.dynamicOffset() == 0);
    }

    TEST_CASE("VFX buffer manager: the main thread writes no memory that the GPU reads")
    {
        const std::string code = compactSource("graphics/render/vfx/compute/GPUVFXBufferManagerUpdate.cpp");

        // Every write of the tick comes before beginRecord() in the file, but for the spawn requests.
        const std::string tickWrites = bodyOf(code, "voidGPUVFXBufferManager::updateEmitterConfig(",
                                              "voidGPUVFXBufferManager::beginRecord(");
        CHECK(tickWrites.find("Mapped[") == std::string::npos);
        CHECK(tickWrites.find("mappedPtr") == std::string::npos);
        const std::string spawnRequests = bodyOf(code, "GPUVFXBufferManager::mapSpawnRequestStaging(",
                                                 "voidGPUVFXBufferManager::uploadSpawnRequestBuffer(");
        CHECK(spawnRequests.find("static_cast<GPUVFXSpawnRequest*>(spawnRequestContents.data())") != std::string::npos);

        // A recorded frame moves on to its own copy before it fills it, and only there.
        const std::string beginRecord = bodyOf(code, "voidGPUVFXBufferManager::beginRecord(",
                                               "voidGPUVFXBufferManager::resetActiveCount(");
        checkInOrder(beginRecord, {
            "currentFrameIndex=(currentFrameIndex+1)%core::MAX_FRAMES_IN_FLIGHT;",
            "flushInto(configContents,configAllocation,getConfigBufferSize());",
            "flushInto(lutContents,lutAllocation,getLUTBufferSize());",
            "flushInto(colliderContents,colliderAllocation,getColliderBufferSize());",
            "flushInto(terrainContents,terrainAllocation,getTerrainBufferSize());",
            "stateContents.flush(currentFrameIndex,stateStagingMapped[currentFrameIndex]);",
            "spawnRequestContents.flush(currentFrameIndex,spawnRequestStagingMapped[currentFrameIndex]);",
        });
        const std::string header = compactSource("graphics/render/vfx/compute/GPUVFXBufferManager.hpp");
        const std::string advanceFrame = bodyOf(header, "voidadvanceFrame()", "getCurrentFrameIndex()");
        CHECK(advanceFrame.find("currentFrameIndex=") == std::string::npos);

        const std::string create = compactSource("graphics/render/vfx/compute/GPUVFXBufferManagerCreate.cpp");
        checkInOrder(create, {
            "getConfigBufferSize()*core::MAX_FRAMES_IN_FLIGHT,vk::BufferUsageFlagBits::eStorageBuffer",
            "getLUTBufferSize()*core::MAX_FRAMES_IN_FLIGHT,vk::BufferUsageFlagBits::eStorageBuffer",
            "getColliderBufferSize()*core::MAX_FRAMES_IN_FLIGHT,vk::BufferUsageFlagBits::eStorageBuffer",
            "getTerrainBufferSize()*core::MAX_FRAMES_IN_FLIGHT,vk::BufferUsageFlagBits::eStorageBuffer",
        });
    }

    TEST_CASE("VFX draws bind the config and LUT copies of the frame being recorded")
    {
        for (const GraphicsPipeline& pipeline : GRAPHICS_PIPELINES)
        {
            CAPTURE(pipeline.name);
            const std::string layout = compactSource(pipeline.layoutFile);
            CHECK(layout.find("bindings[2].binding=3;bindings[2].descriptorType=vk::DescriptorType::eStorageBufferDynamic;")
                  != std::string::npos);
            const std::string render = compactSource(pipeline.renderFile);
            CHECK(render.find("writes[2].dstBinding=3;writes[2].descriptorCount=1;"
                              "writes[2].descriptorType=vk::DescriptorType::eStorageBufferDynamic;") != std::string::npos);
            CHECK(render.find("cachedConfigBuffer.dynamicOffset()") != std::string::npos);
        }

        const std::string ribbonLayout = compactSource("graphics/render/vfx/ribbon/VFXRibbonGPUPipeline.cpp");
        CHECK(ribbonLayout.find("bindings[6].binding=7;bindings[6].descriptorType=vk::DescriptorType::eStorageBufferDynamic;")
              != std::string::npos);
        const std::string ribbonRender = compactSource("graphics/render/vfx/ribbon/VFXRibbonGPUPipelineRender.cpp");
        CHECK(ribbonRender.find("writes[6].dstBinding=7;writes[6].descriptorCount=1;"
                                "writes[6].descriptorType=vk::DescriptorType::eStorageBufferDynamic;") != std::string::npos);
        // Vulkan takes the dynamic offsets in binding order: 3, 7, 8.
        CHECK(ribbonRender.find("dynamicOffsets={cachedConfigBuffer.dynamicOffset(),cachedLutBuffer.dynamicOffset(),"
                                "frameIndex*GPUVFXConstants::MAX_EMITTERS*") != std::string::npos);
    }

    TEST_CASE("VFX simulation: one descriptor set and one camera per frame in flight")
    {
        const std::string code = compactSource("graphics/render/vfx/compute/GPUVFXComputePipeline.cpp");

        const std::string camera = bodyOf(code, "voidGPUVFXComputePipeline::updateCameraUBO(",
                                          "voidGPUVFXComputePipeline::setPrevFrameDepthImages(");
        CHECK(camera.find("memcpy") == std::string::npos); // setCamera runs while the previous frame may read it

        const std::string dispatch = bodyOf(code, "voidGPUVFXComputePipeline::dispatch(",
                                            "voidGPUVFXComputePipeline::insertBarriersBeforeCompute(");
        checkInOrder(dispatch, {
            "copy=cachedBuffers.configBuffer.currentCopy();",
            "std::memcpy(static_cast<std::byte*>(cameraSSBOMapped)+copy*CAMERA_COPY_SIZE,&cpuCamera,sizeof(cpuCamera));",
            "writeDescriptors(copy);",
            "descriptorSets[copy]",
            "cmd.dispatch(",
        });

        const std::string write = bodyOf(code, "voidGPUVFXComputePipeline::writeDescriptors(",
                                         "voidGPUVFXComputePipeline::createDepthCollisionResources(");
        checkInOrder(write, {
            "copyOf(cachedBuffers.configBuffer)",
            "copyOf(cachedBuffers.lutBuffer)",
            "copyOf(cachedBuffers.colliderBuffer)",
            "copyOf(cachedBuffers.terrainBuffer)",
            "copyOf({cameraSSBO,CAMERA_COPY_SIZE})",
        });
    }

    TEST_CASE("VFX events are read only after the frame that wrote them has finished")
    {
        const std::string code = compactSource("graphics/render/vfx/compute/GPUVFXBufferManagerUpdate.cpp");

        // beginRecord() runs behind the frame's fence; the main thread waits for none.
        const std::string beginRecord = bodyOf(code, "voidGPUVFXBufferManager::beginRecord(",
                                               "voidGPUVFXBufferManager::resetActiveCount(");
        checkInOrder(beginRecord, {"currentFrameIndex=(currentFrameIndex+1)", "collectFinishedEvents();"});
        const std::string readback = bodyOf(code, "GPUVFXBufferManager::readbackEvents(",
                                            "GPUVFXBufferManager::allocateEmitter(");
        CHECK(readback.find("eventReadbackMapped") == std::string::npos);

        const std::string copy = bodyOf(code, "voidGPUVFXBufferManager::copyEventBufferToReadback(",
                                        "voidGPUVFXBufferManager::collectFinishedEvents(");
        checkInOrder(copy, {"cmd.copyBuffer(", "vk::AccessFlagBits::eHostRead", "vk::PipelineStageFlagBits::eHost"});

        // An event arrives at most three ticks after its dispatch, so before its emitter's slot has a new owner.
        const std::string collect = bodyOf(code, "voidGPUVFXBufferManager::collectFinishedEvents(",
                                           "GPUVFXBufferManager::readbackEvents(");
        checkInOrder(collect, {
            "if(tickCount-eventReadbackTick[currentFrameIndex]>core::MAX_FRAMES_IN_FLIGHT){return;}",
            "eventReadbackMapped[currentFrameIndex]",
        });
        const std::string renderer = compactSource("graphics/controllers/VFXSceneRenderer.hpp");
        CHECK(renderer.find("FRAMES_BEFORE_FREE=3;") != std::string::npos);
    }

    TEST_CASE("VFX simulation: a frame without a tick, as in a paused Play, simulates nothing")
    {
        const std::string header = compactSource("graphics/render/vfx/compute/GPUVFXBufferManager.hpp");
        const std::string advanceFrame = bodyOf(header, "voidadvanceFrame()", "getCurrentFrameIndex()");
        CHECK(advanceFrame.find("tickPending=true;") != std::string::npos);

        const std::string code = compactSource("graphics/render/vfx/compute/GPUVFXBufferManagerUpdate.cpp");
        const std::string beginRecord = bodyOf(code, "voidGPUVFXBufferManager::beginRecord(",
                                               "voidGPUVFXBufferManager::resetActiveCount(");
        CHECK(beginRecord.find("simulating=tickPending;tickPending=false;") != std::string::npos);

        const std::string upload = bodyOf(code, "voidGPUVFXBufferManager::uploadStateBuffer(",
                                          "GPUVFXBufferManager::mapSpawnRequestStaging(");
        checkInOrder(upload, {
            "beginRecord();",
            "if(!simulating){cmd.fillBuffer(stateBuffer,0,getStateBufferSize(),0);return;}",
            "cmd.copyBuffer(stateStagingBuffers[currentFrameIndex],stateBuffer,copyRegion);",
        });

        // An empty state stops the shader before it reads or writes anything else.
        const std::string shader = compactSource("../resources/shaders/vfx/vfx_particle_sim.glsl");
        const std::string shaderStart = bodyOf(shader, "voidmain()", "uintparticleIdx=");
        CHECK(shaderStart.find("uintmaxParts=states[pc.emitterIndex].maxParticles;if(localIdx>=maxParts)return;")
              != std::string::npos);
        CHECK(shaderStart.find("atomicAdd(") == std::string::npos);
        CHECK(shaderStart.find("drawCommands[") == std::string::npos);

        // The next tick still reads the child requests of the last one.
        const std::string childCounters = bodyOf(code, "voidGPUVFXBufferManager::clearChildSpawnCounters(",
                                                 "voidGPUVFXBufferManager::copyEventBufferToReadback(");
        checkInOrder(childCounters, {"||!simulating){return;}", "cmd.fillBuffer("});

        // A mesh reimported meanwhile is drawn with its new index count; no dispatch writes a cleared command again.
        const std::string clearDraw = bodyOf(code, "voidGPUVFXBufferManager::clearDrawCommand(",
                                             "voidGPUVFXBufferManager::clearParticleBufferIfNeeded(");
        checkInOrder(clearDraw, {
            "if(!simulating&&changedIndexCounts.erase(emitterIndex)>0)",
            "commandOffset+offsetof(VFXDrawIndirectCommand,indexCount),sizeof(uint32_t),",
            "return;",
            "cmd.fillBuffer(drawCommandBuffer,commandOffset,sizeof(VFXDrawIndirectCommand),0);",
        });

        // uploadStateBuffer() decides whether the frame simulates, so it comes before everything that asks.
        const std::string record = bodyOf(compactSource("graphics/controllers/VFXSceneRendererRender.cpp"),
                                          "voidVFXSceneRenderer::recordComputeCommands(",
                                          "voidVFXSceneRenderer::recordGPUDrawCommands(");
        checkInOrder(record, {
            "gpuBufferManager->uploadStateBuffer(cmd);",
            "gpuBufferManager->uploadSpawnRequestBuffer(cmd);",
            "gpuBufferManager->clearDrawCommand(cmd,slot);",
            "gpuBufferManager->clearChildSpawnCounters(",
            "gpuComputePipeline->dispatch(",
            "gpuBufferManager->copyEventBufferToReadback(cmd);",
        });
    }
}
