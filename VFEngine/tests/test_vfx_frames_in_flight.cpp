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

    TEST_CASE("VFX draws bind the camera, config and LUT copies of the frame being recorded")
    {
        for (const GraphicsPipeline& pipeline : GRAPHICS_PIPELINES)
        {
            CAPTURE(pipeline.name);
            const std::string layout = compactSource(pipeline.layoutFile);
            checkInOrder(layout, {
                "bindings[0].binding=0;bindings[0].descriptorType=vk::DescriptorType::eUniformBufferDynamic;",
                "poolSizes[0].type=vk::DescriptorType::eUniformBufferDynamic;",
                "uboRequest.size=CAMERA_COPY_SIZE*core::MAX_FRAMES_IN_FLIGHT;",
            });
            CHECK(layout.find("bindings[2].binding=3;bindings[2].descriptorType=vk::DescriptorType::eStorageBufferDynamic;")
                  != std::string::npos);
            const std::string render = compactSource(pipeline.renderFile);
            CHECK(render.find("writes[2].dstBinding=3;writes[2].descriptorCount=1;"
                              "writes[2].descriptorType=vk::DescriptorType::eStorageBufferDynamic;") != std::string::npos);
            CHECK(render.find("writes[0].dstBinding=0;writes[0].descriptorCount=1;"
                              "writes[0].descriptorType=vk::DescriptorType::eUniformBufferDynamic;") != std::string::npos);

            // setCamera runs before the frame has moved on to its own copy, so it only remembers the camera.
            const std::string camera = bodyOf(render, "::updateCameraUBO(", "::setSceneDepthImageView(");
            CHECK(camera.find("camera.view=view;") != std::string::npos);
            CHECK(camera.find("memcpy") == std::string::npos);
            // Vulkan takes the dynamic offsets in binding order: 0, 3, then the others.
            checkInOrder(render, {
                "::recordCommandsInline(",
                "cameraOffset=frameIndex*CAMERA_COPY_SIZE;",
                "std::memcpy(static_cast<std::byte*>(cameraUBOMapped)+cameraOffset,&camera,sizeof(camera));",
                "dynamicOffsets={cameraOffset,cachedConfigBuffer.dynamicOffset(),",
                "0,defaultDescriptorSet,dynamicOffsets);",
            });
        }

        const std::string ribbonLayout = compactSource("graphics/render/vfx/ribbon/VFXRibbonGPUPipeline.cpp");
        CHECK(ribbonLayout.find("bindings[6].binding=7;bindings[6].descriptorType=vk::DescriptorType::eStorageBufferDynamic;")
              != std::string::npos);
        const std::string ribbonRender = compactSource("graphics/render/vfx/ribbon/VFXRibbonGPUPipelineRender.cpp");
        CHECK(ribbonRender.find("writes[6].dstBinding=7;writes[6].descriptorCount=1;"
                                "writes[6].descriptorType=vk::DescriptorType::eStorageBufferDynamic;") != std::string::npos);
        // Bindings 0, 3, 7 and 8.
        CHECK(ribbonRender.find("dynamicOffsets={cameraOffset,cachedConfigBuffer.dynamicOffset(),"
                                "cachedLutBuffer.dynamicOffset(),frameIndex*GPUVFXConstants::MAX_EMITTERS*")
              != std::string::npos);
    }

    TEST_CASE("VFX mesh materials: a new material reaches only the copy of the frame being recorded")
    {
        const std::string setup = compactSource("graphics/render/vfx/mesh/VFXMeshGPUPipeline.cpp");
        checkInOrder(setup, {
            "bindings[4].binding=5;bindings[4].descriptorType=vk::DescriptorType::eStorageBufferDynamic;",
            "matRequest.size=MATERIAL_COPY_SIZE*core::MAX_FRAMES_IN_FLIGHT;",
            "std::memset(materialSlotsMapped,0,static_cast<size_t>(matRequest.size));",
            "materialContents.reset(MATERIAL_COPY_SIZE);",
        });

        const std::string render = compactSource("graphics/render/vfx/mesh/VFXMeshGPUPipelineRender.cpp");
        CHECK(render.find("writes[4].dstBinding=5;writes[4].descriptorCount=1;"
                          "writes[4].descriptorType=vk::DescriptorType::eStorageBufferDynamic;") != std::string::npos);
        const std::string upload = bodyOf(render, "voidVFXMeshGPUPipeline::uploadMaterialSlot(",
                                          "voidVFXMeshGPUPipeline::setEmitterMaterial(");
        CHECK(upload.find("materialContents.markChanged(") != std::string::npos);
        CHECK(upload.find("memcpy") == std::string::npos);
        checkInOrder(render, {
            "materialOffset=frameIndex*MATERIAL_COPY_SIZE;",
            "materialContents.flush(frameIndex,static_cast<std::byte*>(materialSlotsMapped)+materialOffset);",
            "dynamicOffsets={cameraOffset,cachedConfigBuffer.dynamicOffset(),materialOffset};",
        });
    }

    TEST_CASE("VFX particles simulated on the CPU: each recorded frame fills and draws its own copy")
    {
        const std::string code = compactSource("graphics/render/vfx/scene/VFXScenePipeline.cpp");
        checkInOrder(code, {
            "bindings[0].descriptorType=vk::DescriptorType::eUniformBufferDynamic;",
            "poolSizes[0].type=vk::DescriptorType::eUniformBufferDynamic;",
            "uboWrite.descriptorType=vk::DescriptorType::eUniformBufferDynamic;",
            "uboRequest.size=CAMERA_STRIDE*core::MAX_FRAMES_IN_FLIGHT;",
            "instanceBufferSize=sizeof(VFXInstanceData)*maxInstances*core::MAX_FRAMES_IN_FLIGHT;",
        });
        const std::string camera = bodyOf(code, "voidVFXScenePipeline::updateCameraUBO(",
                                          "voidVFXScenePipeline::setParticleInstances(");
        CHECK(camera.find("memcpy") == std::string::npos);
        checkInOrder(bodyOf(code, "voidVFXScenePipeline::setParticleInstances(", "voidVFXScenePipeline::setTexture("), {
            "currentCopy=(currentCopy+1)%core::MAX_FRAMES_IN_FLIGHT;",
            "static_cast<VFXInstanceData*>(instanceBufferAllocation.mappedPtr)+currentCopy*maxInstances,",
        });
        const size_t record = code.find("voidVFXScenePipeline::recordCommandsInline(");
        REQUIRE(record != std::string::npos);
        checkInOrder(code.substr(record), {
            "cameraOffset=currentCopy*CAMERA_STRIDE;",
            "std::memcpy(static_cast<std::byte*>(cameraUBOAllocation.mappedPtr)+cameraOffset,&camera,sizeof(camera));",
            "0,descriptorSet,cameraOffset);",
            "offsets[]={0,sizeof(VFXInstanceData)*maxInstances*currentCopy};",
        });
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

    TEST_CASE("VFX draws and simulation wait for each other at the stages that share their buffers")
    {
        // The draws read the draw commands and, in the vertex shader, the particles.
        const std::string viewport = compactSource("graphics/render/OffScreenViewPort.cpp");
        checkInOrder(viewport, {
            "waitSemaphores.push_back(asyncComputeManager->getComputeTimelineSemaphore());",
            "waitStages.push_back(vk::PipelineStageFlagBits::eDrawIndirect|vk::PipelineStageFlagBits::eVertexShader|",
            "waitValues.push_back(asyncComputeManager->getComputeWaitValue());",
        });

        // A barrier recorded for a compute-only queue must not name the vertex shader (VUID-vkCmdPipelineBarrier-
        // dstStageMask-06462), so only the helper names it.
        const std::string code = compactSource("graphics/render/vfx/compute/GPUVFXComputePipeline.cpp");
        checkInOrder(bodyOf(code, "GPUVFXComputePipeline::drawReadStages()const",
                            "voidGPUVFXComputePipeline::insertBarriersAfterCompute("), {
            "if(device.getQueueFamilyIndices().hasDedicatedComputeFamily()){returnvk::PipelineStageFlagBits::eAllCommands;}",
            "returnvk::PipelineStageFlagBits::eDrawIndirect|vk::PipelineStageFlagBits::eVertexShader;",
        });
        CHECK(code.find("PipelineStageFlagBits::eVertexShader") == code.rfind("PipelineStageFlagBits::eVertexShader"));

        checkInOrder(code, {
            "voidGPUVFXComputePipeline::insertBarriersAfterCompute(",
            "cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,"
            "drawReadStages()|vk::PipelineStageFlagBits::eTransfer,",
            // On one queue, the previous frame's draws come before this frame's writes.
            "voidGPUVFXComputePipeline::insertBarriersBeforeTransfer(",
            "cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader|drawReadStages(),"
            "vk::PipelineStageFlagBits::eTransfer,",
        });
    }

    TEST_CASE("VFX throttling: the tick that simulates takes over the time and the spawns of the skipped ones")
    {
        const std::string tick = bodyOf(compactSource("graphics/controllers/VFXSceneRendererGPU.cpp"),
                                        "voidVFXSceneRenderer::updateGPU(", "voidVFXSceneRenderer::initDistortion(");
        checkInOrder(tick, {
            "instance.simulatesThisTick=false;if(!instance.gpuDriven||!instance.active)continue;",
            "instance.waitingTime+=effectiveDt;",
            "instance.emitterVelocity=(currentPos-prevPos)/instance.waitingTime;",
            "instance.waitingSpawns+=spawnThisFrame;",
            "toGPUConfig(instance.config,instance.waitingTime,",
            "gpuState.spawnThisFrame=instance.waitingSpawns;",
            "instance.simulatesThisTick=vfx::simulatesOnTick(instance.updateInterval,"
            "frameNumber+static_cast<uint32_t>(instance.updatePhase),instance.waitingTime,deltaTime);",
            // Only then: prevWorldTransform is where the last simulated step ended.
            "if(instance.simulatesThisTick){instance.waitingTime=0.0f;instance.waitingSpawns=0;"
            "instance.prevWorldTransform=instance.worldTransform;}",
        });

        const std::string record = bodyOf(compactSource("graphics/controllers/VFXSceneRendererRender.cpp"),
                                          "voidVFXSceneRenderer::recordComputeCommands(",
                                          "voidVFXSceneRenderer::recordGPUDrawCommands(");
        checkInOrder(record, {"if(!instance.simulatesThisTick){", "continue;", "gpuComputePipeline->dispatch("});
        CHECK(record.find("updatePhase") == std::string::npos); // the tick alone decides
    }

    TEST_CASE("VFX slots: a new owner neither simulates nor draws what the last one left")
    {
        // Until its first tick the slot's config and state are the last owner's, and its draw command until its first
        // simulation. Its particles and its ribbon head would live on after that. The next recorded frame clears them,
        // and the draw command of the slots that are in both draw sets.
        const std::string code = compactSource("graphics/controllers/VFXSceneRenderer.cpp");
        CHECK(code.find("voidVFXSceneRenderer::clearNewSlot(uint32_temitterIndex)"
                        "{newSlots.insert(emitterIndex);liveDrawSlots.insert(emitterIndex);"
                        "staleDrawSlots.insert(emitterIndex);}") != std::string::npos);
        // reloadMesh() clears draw commands too, but the particles stay: nothing else marks a slot as new.
        CHECK(code.find("newSlots.insert(") == code.rfind("newSlots.insert("));
        checkInOrder(bodyOf(code, "VFXInstanceIdVFXSceneRenderer::createChannel(", "voidVFXSceneRenderer::emitToChannel("),
                     {"gpuBufferManager->allocateEmitter(", "clearNewSlot(allocation.emitterIndex);"});
        checkInOrder(bodyOf(code, "voidVFXSceneRenderer::configureInstanceEmitter(",
                            "voidVFXSceneRenderer::clearNewSlot("),
                     {"instance.simulatesThisTick=false;", "emitterPool->acquire();", "gpuBufferManager->allocateEmitter(",
                      "if(instance.gpuDriven){", "clearNewSlot(instance.gpuEmitterIndex);"});
        const std::string header = compactSource("graphics/controllers/VFXSceneRenderer.hpp");
        CHECK(header.find("boolsimulatesThisTick=false;") != std::string::npos);
    }

    TEST_CASE("VFX slots: the particles and the ribbon head of the last owner are cleared before the simulation")
    {
        // The barrier before it waits for the previous frame's simulation and draws, the one after it for the clear.
        const std::string record = bodyOf(compactSource("graphics/controllers/VFXSceneRendererRender.cpp"),
                                          "voidVFXSceneRenderer::recordComputeCommands(",
                                          "voidVFXSceneRenderer::recordGPUDrawCommands(");
        checkInOrder(record, {
            "gpuComputePipeline->insertBarriersBeforeTransfer(",
            "gpuBufferManager->clearNewSlots(cmd,newSlots);newSlots.clear();",
            "gpuComputePipeline->insertBarriersBeforeCompute(",
            "gpuComputePipeline->dispatch(",
        });

        const std::string clear = bodyOf(compactSource("graphics/render/vfx/compute/GPUVFXBufferManagerUpdate.cpp"),
                                         "voidGPUVFXBufferManager::clearNewSlots(",
                                         "voidGPUVFXBufferManager::clearEventBuffer(");
        checkInOrder(clear, {
            "if(!particleBufferCleared){cmd.fillBuffer(particleBuffer,0,getParticleBufferSize(),0);}",
            "for(constuint32_tslot:slots)",
            // A slot freed meanwhile: its range may be part of a live emitter's.
            "if(slot>=maxEmitters||!emitterSlots[slot]){continue;}",
            "if(particleBufferCleared){cmd.fillBuffer(particleBuffer,",
            "(emitterParticleOffsets[slot])*sizeof(GPUParticle),",
            "(emitterParticleCounts[slot])*sizeof(GPUParticle),0);}",
            "cmd.fillBuffer(ribbonHeadBuffer,static_cast<vk::DeviceSize>(slot)*sizeof(uint32_t),sizeof(uint32_t),0);",
            "particleBufferCleared=true;",
        });

        // What makes zeroed memory empty: a particle of size 0 is dead, and the head bounds the segments drawn.
        const std::string shader = compactSource("../resources/shaders/vfx/vfx_particle_sim.glsl");
        checkInOrder(shader, {
            "boolwasActive=(p.size>0.0);",
            "uintusedPoints=min(head,config.maxTrailPoints);",
            "uintsegments=(usedPoints>1u)?(usedPoints-1u):0u;",
        });
    }

    TEST_CASE("VFX ribbons: a frame's simulation sees the trail that the previous frame's wrote")
    {
        // The barrier after the dispatches makes the ring and the head visible to the draws only. The next frame's
        // dispatches write both again, and atomicAdd reads the head.
        const std::string code = compactSource("graphics/render/vfx/compute/GPUVFXComputePipeline.cpp");
        checkInOrder(bodyOf(code, "voidGPUVFXComputePipeline::insertBarriersBeforeCompute(",
                            "voidGPUVFXComputePipeline::insertChildSpawnComputeBarrier("), {
            "for(constvk::BufferribbonBuffer:{cachedBuffers.ribbonRingBuffer,cachedBuffers.ribbonHeadBuffer})",
            "ribbonBarrier.dstAccessMask=vk::AccessFlagBits::eShaderRead|vk::AccessFlagBits::eShaderWrite;",
            "ribbonBarrier.buffer=ribbonBuffer;",
            "barriers.push_back(ribbonBarrier);",
            "cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eComputeShader,",
        });

        // The head of a new slot is cleared in between.
        checkInOrder(bodyOf(code, "voidGPUVFXComputePipeline::insertBarriersBeforeTransfer(",
                            "voidGPUVFXComputePipeline::insertTransferToTransferBarrier("), {
            "barriers[3].srcAccessMask=vk::AccessFlagBits::eShaderRead|vk::AccessFlagBits::eShaderWrite;",
            "barriers[3].dstAccessMask=vk::AccessFlagBits::eTransferWrite;",
            "barriers[3].buffer=cachedBuffers.ribbonHeadBuffer;",
        });
    }

    TEST_CASE("VFX seek: the next tick keeps the given time and does not sweep from an unset transform")
    {
        // A scene restore seeks an instance before its first tick, so prevWorldTransform is still the identity.
        const std::string seek = bodyOf(compactSource("graphics/controllers/VFXSceneRenderer.cpp"),
                                        "voidVFXSceneRenderer::seekInstance(",
                                        "voidVFXSceneRenderer::applySignificanceCap(");
        checkInOrder(seek, {
            "inst.emissionTime=emissionTime;",
            "inst.spawnAccumulator=spawnAccumulator;",
            "inst.firstFrame=true;",
        });

        const std::string firstTick = bodyOf(compactSource("graphics/controllers/VFXSceneRendererGPU.cpp"),
                                             "if(instance.firstFrame){", "}");
        CHECK(firstTick.find("instance.prevWorldTransform=instance.worldTransform;") != std::string::npos);
        CHECK(firstTick.find("emissionTime") == std::string::npos);
        CHECK(firstTick.find("spawnAccumulator") == std::string::npos);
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
                                             "voidGPUVFXBufferManager::clearNewSlots(");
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
