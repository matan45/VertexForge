#include <doctest.h>

#include <core/AsyncComputeSync.hpp>
#include <render/graph/SceneSplit.hpp>

#include <cctype>
#include <filesystem>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "test_repo_scan_helpers.hpp" // pulls <windows.h>: keep it last

// VK-1905: the async compute work overwrites the single copy of what the scene passes read, and it did not wait for the
// previous frame, which could still be reading. The pure rules are tested directly; the submits need a device and are
// pinned as source text.

namespace
{
    namespace fs = std::filesystem;
    using render::graph::HookSegment;
    using render::graph::SplitPass;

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

    // The code without its sharedStages(...) calls, which may name any stage.
    std::string withoutSharedStages(std::string code)
    {
        const std::string call = "sharedStages(";
        for (size_t at = code.find(call); at != std::string::npos; at = code.find(call, at))
        {
            size_t end = at + call.size();
            for (int depth = 1; depth > 0; ++end)
            {
                REQUIRE(end < code.size());
                if (code[end] == '(') ++depth;
                if (code[end] == ')') --depth;
            }
            code.erase(at, end - at);
        }
        return code;
    }

    size_t occurrences(const std::string& code, const std::string& needle)
    {
        size_t count = 0;
        for (size_t at = code.find(needle); at != std::string::npos; at = code.find(needle, at + needle.size())) ++count;
        return count;
    }

    std::string renderBody()
    {
        return bodyOf(compactSource("graphics/render/OffScreenViewPort.cpp"),
                      "OffScreenViewPort::render(constPreRenderCallback&", "voidOffScreenViewPort::setAsyncComputeManager(");
    }
}

TEST_SUITE("AsyncComputeSync")
{
    TEST_CASE("VK-1905: a timeline value counts only once its submit returned")
    {
        core::TimelineCounter counter;
        CHECK(counter.submitted() == 0); // the semaphore's initial value: a wait for it never blocks
        CHECK(counter.next() == 1);
        CHECK(counter.next() == 1); // a submit that failed leaves its value to the next one
        CHECK(counter.submitted() == 0);

        counter.commit(counter.next());
        CHECK(counter.submitted() == 1);
        CHECK(counter.next() == 2);

        counter.commit(5);
        counter.commit(3);
        CHECK(counter.submitted() == 5);
    }

    TEST_CASE("VK-1922: work that async compute records names graphics stages only through sharedStages")
    {
        const std::vector<std::pair<std::string, std::string>> recorded = {
            {"LightCullingPipeline", compactSource("graphics/render/lighting/LightCullingPipeline.cpp")},
            {"CloudNoise", compactSource("graphics/render/cloud/CloudNoise.cpp")},
            {"CloudRayMarch", compactSource("graphics/render/cloud/CloudRayMarch.cpp")},
            {"CloudTemporal", compactSource("graphics/render/cloud/CloudTemporal.cpp")},
            {"GPUVFXComputePipeline", compactSource("graphics/render/vfx/compute/GPUVFXComputePipeline.cpp")},
            {"ProbeStorageBuffer", compactSource("graphics/render/gi/ProbeStorageBuffer.cpp")},
            {"atmosphere", bodyOf(compactSource("graphics/render/atmosphere/AtmospherePipelineRender.cpp"),
                                  "AtmospherePipeline::dispatchCompute(", "AtmospherePipeline::renderSky(")},
            {"grass", bodyOf(compactSource("graphics/render/gpudriven/GPUDrivenRendererVegetation.cpp"),
                             "voidGPUDrivenRenderer::dispatchGrassCompute(", "voidGPUDrivenRenderer::renderGrassDraw(")},
            {"GI probes", bodyOf(compactSource("graphics/render/gpudriven/GPUDrivenRendererGI.cpp"),
                                 "voidGPUDrivenRenderer::dispatchGIProbeUpdate(", "voidGPUDrivenRenderer::initGI(")},
        };
        for (const auto& [name, code] : recorded)
        {
            CAPTURE(name);
            const std::string rest = withoutSharedStages(code);
            for (const std::string stage : {"eFragmentShader", "eVertexShader", "eTaskShaderEXT", "eMeshShaderEXT",
                                            "eDrawIndirect", "eAllGraphics", "sceneReaderStages"})
            {
                CAPTURE(stage);
                CHECK(rest.find(stage) == std::string::npos);
            }
        }
    }

    TEST_CASE("VK-1922: what async compute shares with graphics is created for both families")
    {
        const std::string buffers = compactSource("graphics/core/BufferUtilities.cpp");
        CHECK(buffers.find("memManager.getDevice().getBufferSharing().applyTo(bufferCreateInfo);") != std::string::npos);
        CHECK(buffers.find("eExclusive") == std::string::npos);

        for (const char* path : {"graphics/render/atmosphere/AtmospherePipelineSetup.cpp", "graphics/render/cloud/CloudNoise.cpp",
                                 "graphics/render/cloud/CloudRayMarch.cpp", "graphics/render/cloud/CloudPipeline.cpp"})
        {
            CAPTURE(path);
            const std::string code = compactSource(path);
            const std::string start = "vk::ImageCreateInfo";
            CHECK(occurrences(code, start) > 0);
            for (size_t at = code.find(start); at != std::string::npos; at = code.find(start, at + 1))
            {
                const size_t create = code.find("createImage(", at);
                REQUIRE(create != std::string::npos);
                CHECK(code.find("device.getAsyncImageSharing().applyTo(", at) < create);
            }
        }
        for (const char* path : {"graphics/render/cloud/CloudTemporal.cpp", "graphics/render/vfx/compute/GPUVFXComputePipeline.cpp"})
        {
            CAPTURE(path);
            const std::string code = compactSource(path);
            CHECK(occurrences(code, "createImage(") == 1);
            CHECK(occurrences(code, ".usedByAsyncCompute=true;") == 1);
        }
        checkInOrder(bodyOf(compactSource("graphics/render/OffScreenViewPort.cpp"),
                            "voidOffScreenViewPort::createPrevFrameDepthResources(",
                            "voidOffScreenViewPort::cleanupPrevFrameDepthResources("),
                     {"device.getAsyncImageSharing().applyTo(imageInfo);", "createImage(imageInfo);"});
    }

    TEST_CASE("VK-1905: the scene part ends after the last executed Scene or PostScene pass")
    {
        using render::graph::findSceneEnd;
        using render::graph::noSceneEnd;

        const std::vector<SplitPass> usual = {{HookSegment::Scene, false}, {HookSegment::PostScene, false},
                                              {HookSegment::PostProcess, false}, {HookSegment::UI, false},
                                              {HookSegment::Overlay, false}};
        CHECK(findSceneEnd(usual) == 1);

        const std::vector<SplitPass> culled = {{HookSegment::Scene, false}, {HookSegment::PostScene, true},
                                               {HookSegment::PostProcess, false}};
        CHECK(findSceneEnd(culled) == 0);

        const std::vector<SplitPass> late = {{HookSegment::Scene, false}, {HookSegment::PostProcess, false},
                                             {HookSegment::PostScene, false}, {HookSegment::UI, false}};
        CHECK(findSceneEnd(late) == 2);

        const std::vector<SplitPass> none = {{HookSegment::PostProcess, false}, {HookSegment::UI, false}};
        CHECK(findSceneEnd(none) == noSceneEnd);
        CHECK(findSceneEnd({}) == noSceneEnd);
    }

    TEST_CASE("VK-1905: the compute submit waits for the submitted scene part and signals its own value")
    {
        const std::string code = compactSource("graphics/core/AsyncComputeManager.cpp");
        const std::string submit = bodyOf(code, "voidAsyncComputeManager::submitComputeWork(",
                                          "voidAsyncComputeManager::signalAfterEarlierViews(");
        checkInOrder(submit, {
            "waitValue=graphicsValues.submitted();",
            "waitStage=vk::PipelineStageFlagBits::eAllCommands;",
            "signalValue=computeValues.next();",
            "submitInfo.pWaitSemaphores=&graphicsTimeline;",
            "submitInfo.pSignalSemaphores=&computeTimeline;",
            "getAsyncComputeQueue().submit(submitInfo,frame.fence);",
            "computeValues.commit(signalValue);",
        });

        const std::string views = bodyOf(code, "voidAsyncComputeManager::signalAfterEarlierViews(",
                                         "voidAsyncComputeManager::waitIdle(");
        checkInOrder(views, {"graphicsValues.next();", "pSignalSemaphores=&graphicsTimeline;",
                             "device.submitGraphics(submitInfo);", "graphicsValues.commit(signalValue);"});

        CHECK(bodyOf(code, "voidAsyncComputeManager::init(", "voidAsyncComputeManager::cleanUp(")
                  .find("if(!device.hasAsyncComputeQueue()){")
              != std::string::npos);
    }

    TEST_CASE("VK-1905: views come before the compute work, and every scene part signals")
    {
        const std::string render = renderBody();
        checkInOrder(render, {
            "consumePendingRenderWaits();",
            "probeSubmitted=renderPassHandler->tickReflectionProbes();",
            "if(probeSubmitted||!pendingWaits.empty())asyncComputeManager->signalAfterEarlierViews();",
            "renderPassHandler->recordAsyncCompute(asyncCmd);",
            "asyncComputeManager->submitComputeWork(currentFrame);",
            "renderPassHandler->setSceneEndCallback(",
            "commandBuffer=draw(commandBuffer,imageIndex);",
            "batches[0].pCommandBuffers=&sceneBuffer;",
            // Not useAsyncCompute: the first frame with async compute waits for a frame without it.
            "if(sceneSignals){sceneTimeline=asyncComputeManager->getGraphicsTimelineSemaphore();",
            "sceneValue=asyncComputeManager->getNextGraphicsValue();",
            "batches[0].pSignalSemaphores=&sceneTimeline;",
            "batches[1].pCommandBuffers=&commandBuffer;",
            "device.submitGraphics(",
            "if(sceneSignals)asyncComputeManager->onGraphicsSubmitted(sceneValue);",
        });
        CHECK(render.find("batches[1].pWaitSemaphores") == std::string::npos);
        CHECK(render.find("batches[1].pSignalSemaphores") == std::string::npos);

        // Submitted during the graph build, the probe face raced the compute work of its own frame.
        CHECK(compactSource("graphics/render/RenderPassHandlerGraph.cpp").find("tickReflectionProbes(") == std::string::npos);
    }

    TEST_CASE("VK-1905: only passes that read no async compute result run after the split")
    {
        const std::string code = compactSource("graphics/render/RenderPassHandlerGraph.cpp");
        const std::string addPass = "frameGraph->addPass(\"";
        const std::string setSegment = "setSegment(graph::HookSegment::";

        std::set<std::string> scene;
        std::set<std::string> tail;
        for (size_t at = code.find(addPass); at != std::string::npos;)
        {
            const size_t nameStart = at + addPass.size();
            const std::string name = code.substr(nameStart, code.find('"', nameStart) - nameStart);
            CAPTURE(name);
            const size_t next = code.find(addPass, nameStart);
            const size_t segmentAt = code.find(setSegment, nameStart);
            REQUIRE(segmentAt != std::string::npos);
            REQUIRE(segmentAt < next);
            const size_t segmentStart = segmentAt + setSegment.size();
            const std::string segment = code.substr(segmentStart, code.find(')', segmentStart) - segmentStart);
            (segment == "Scene" || segment == "PostScene" ? scene : tail).insert(name);
            at = next;
        }

        // A new pass here must read nothing that recordAsyncCompute() writes: light grid, sky, clouds, GI probes, grass,
        // particles.
        CHECK(tail == std::set<std::string>{"PreUpscalePostProcess", "Upscale", "PostUpscalePostProcess", "PostProcess",
                                            "Hook_PostPostProcess", "SelectionOutline", "UIOverlays", "Hook_Overlay"});
        for (const char* reader : {"Atmosphere", "Clouds", "SceneMeshes", "Distortion", "AtmosphereComposite",
                                   "VolumetricFogComposite", "DepthCopy"})
        {
            CAPTURE(reader);
            CHECK(scene.contains(reader));
        }
    }

    TEST_CASE("VK-1905: the graph switches the command buffer between two passes and returns the last one")
    {
        const std::string execute = bodyOf(compactSource("graphics/render/graph/RenderGraph.cpp"),
                                           "vk::CommandBufferRenderGraph::execute(", "voidRenderGraph::reset(");
        checkInOrder(execute, {"barrierBatcher->flush(cmd,passIdx);", "pass.execute(cmd,imageIndex);",
                               "profiler->endPass(cmd,imageIndex,profiledIdx);",
                               "if(i==sceneEnd)cmd=sceneEndCallback(cmd);", "returncmd;"});

        const std::string draw = bodyOf(compactSource("graphics/render/RenderPassHandlerDraw.cpp"),
                                        "vk::CommandBufferRenderPassHandler::draw(",
                                        "voidRenderPassHandler::beginPipelineWarmup(");
        checkInOrder(draw, {"lastBuffer=frameGraph->execute(commandBuffer,imageIndex);",
                            "endFrameTiming(lastBuffer,imageIndex);returnlastBuffer;"});
    }

    TEST_CASE("VK-1905: the depth copy for the particles alternates per rendered frame, not per image")
    {
        const std::string draw = bodyOf(compactSource("graphics/render/RenderPassHandlerDraw.cpp"),
                                        "voidRenderPassHandler::updateVFXPrevFrameDepth()",
                                        "voidRenderPassHandler::drawSceneMeshesGraphManaged(");
        checkInOrder(draw, {"prevFrameDepthWriteSlot=(prevFrameDepthWriteSlot+1u)%core::MAX_FRAMES_IN_FLIGHT;",
                            "(prevFrameDepthWriteSlot+core::MAX_FRAMES_IN_FLIGHT-1u)%core::MAX_FRAMES_IN_FLIGHT;",
                            "setPrevFrameDepth(slots,readSlot,depthReady);"});

        const std::string graph = compactSource("graphics/render/RenderPassHandlerGraph.cpp");
        CHECK(graph.find("writeSlot=prevFrameDepthWriteSlot") != std::string::npos);
        CHECK(graph.find("offscreenResources.prevFrameDepth[writeSlot].image") != std::string::npos);
        CHECK(graph.find("prevFrameDepth[currentFrame]") == std::string::npos);
    }

    // The compute work of frame N is submitted before the scene part of frame N is recorded. What the scene part
    // replaces (the TLAS) and what the compute work shares with frame N-1 (parameters, grass) must not change under it.

    TEST_CASE("VK-1905: a TLAS has a descriptor set of its own, written once and retired with it")
    {
        const std::string code = compactSource("graphics/render/raytracing/AccelerationStructureManager.cpp");
        checkInOrder(code, {"if(!canUpdate){",
                            "deferTLASDestruction(tlas,tlasBuffer,tlasAllocation,tlasDescriptorPool);",
                            "tlasDescriptorPool=nullptr;tlasDescriptorSet=nullptr;",
                            "tlas=vkDevice.createAccelerationStructureKHR(tlasCreateInfo);createTLASDescriptorSet();",
                            "buildInfo.mode=vk::BuildAccelerationStructureModeKHR::eBuild;"});
        // A refit keeps the TLAS, so it writes no descriptor.
        CHECK(occurrences(code, "createTLASDescriptorSet();") == 1);
        CHECK(occurrences(code, "updateDescriptorSets(") == 1);
        checkInOrder(code, {"AccelerationStructureManager::createTLASDescriptorSet(){",
                            "tlasDescriptorPool=vkDevice.createDescriptorPool(poolInfo);",
                            "tlasDescriptorSet=vkDevice.allocateDescriptorSets(allocInfo)[0];", "updateDescriptorSets("});
        // With it the validation layer would accept a write while the set is in use.
        CHECK(code.find("eUpdateAfterBind") == std::string::npos);

        const std::string retire = bodyOf(code, "voidAccelerationStructureManager::deferTLASDestruction(",
                                          "voidAccelerationStructureManager::");
        checkInOrder(retire, {"dq->queueCustom(", "dev.destroyDescriptorPool(oldDescriptorPool);",
                              "dev.destroyAccelerationStructureKHR(oldTlas);", "else{",
                              "vkDevice.destroyDescriptorPool(oldDescriptorPool);"});
    }

    TEST_CASE("VK-1929: the TLAS build empties a TLAS that lost its last instance")
    {
        const std::string code = compactSource("graphics/render/raytracing/AccelerationStructureManager.cpp");
        const std::string build = bodyOf(code, "voidAccelerationStructureManager::buildTLASWithTerrain(",
                                         "voidAccelerationStructureManager::createDescriptorLayout()");
        checkInOrder(build, {"if(!initialized)return;", "instanceCount=static_cast<uint32_t>(instances.size());",
                             "plan=planTlasBuild(tlasBuilt,currentInstanceCount,instanceCount,forceNextTlasRebuild);",
                             "if(plan==TlasBuild::None)return;", "sizedInstances=std::max(instanceCount,1u);",
                             "if(instanceCount>0){", "instanceStagingBuffers[frameSlot];",
                             "canUpdate=plan==TlasBuild::Update;", "&buildInfo,&sizedInstances,&sizeInfo);",
                             "rangeInfo.primitiveCount=instanceCount;"});
        CHECK(occurrences(build, "return;") == 2); // no early way out when nothing is left
        CHECK(code.find("currentStagingFrame") == std::string::npos);
        CHECK(compactSource("graphics/render/raytracing/AccelerationStructureManager.hpp").find("currentStagingFrame")
              == std::string::npos);
    }

    TEST_CASE("VK-1929: a frame without geometry still empties the TLAS")
    {
        const std::string empty = "if(!hasMeshObjects&&!hasTerrainTiles){emptyAccelerationStructure(cmd,imageIndex);";
        const std::string gi = compactSource("graphics/render/gpudriven/GPUDrivenRendererGI.cpp");
        CHECK(occurrences(gi, empty) == 1);
        const std::string compute = compactSource("graphics/render/gpudriven/GPUDrivenRendererCompute.cpp");
        CHECK(occurrences(compute, empty) == 1);
        // Without an async queue this command buffer also updates the probes, which the fog goes on sampling.
        CHECK(compute.find(empty + "if(fogPlan.mode==volumetric::FogComputeMode::FogOnly){"
                                   "dispatchFogWithoutGeometry(cmd,true);dispatchGIProbeUpdate(cmd);}return;}")
              != std::string::npos);

        // Nothing else asks for the GPU-driven branch once the last mesh is gone.
        const std::string draw = bodyOf(compactSource("graphics/render/RenderPassHandlerDraw.cpp"),
                                        "voidRenderPassHandler::drawSceneMeshesGraphManaged(",
                                        "voidRenderPassHandler::drawGPUDrivenMeshPassGraphManaged(");
        checkInOrder(draw, {"hasTlasToEmpty=", "gpuDrivenRenderer->hasTracedInstances();", "needsMeshPass=",
                            "||hasTlasToEmpty);", "updateGPUDrivenSceneData();", "||hasTlasToEmpty)&&gpuDrivenRendererInitialized",
                            "drawGPUDrivenMeshPassGraphManaged("});
    }

    TEST_CASE("VK-1929: render textures neither build the TLAS nor update the GI probes")
    {
        const std::string gi = compactSource("graphics/render/gpudriven/GPUDrivenRendererGI.cpp");
        const std::string rttReturn = "if(GPUDrivenRenderer::isThreadLocalRTTContext())return;";
        CHECK(gi.find("voidGPUDrivenRenderer::buildAccelerationStructures(vk::CommandBuffercmd,uint32_timageIndex){" + rttReturn)
              != std::string::npos);
        const std::string probes = bodyOf(gi, "voidGPUDrivenRenderer::dispatchGIProbeUpdate(", "voidGPUDrivenRenderer::initGI(");
        // A render texture may be the first to upload the probes, and its fragment shader reads them.
        checkInOrder(probes, {"storage->uploadToGPU(cmd);",
                              "initBarrier.dstStageMask=core::sharedStages(device.getQueueFamilyIndices(),"
                              "vk::PipelineStageFlagBits2::eFragmentShader|vk::PipelineStageFlagBits2::eComputeShader);",
                              rttReturn.c_str(), "giCascadeManager->beginFrame();", "getProbeUpdateBatches();"});
    }

    TEST_CASE("VK-1905: the sky and cloud parameters are replaced on the GPU, between the frames that read them")
    {
        checkInOrder(compactSource("graphics/render/common/UniformBufferUpdate.hpp"),
                     {"cmd.pipelineBarrier(readers,vk::PipelineStageFlagBits::eTransfer,",
                      "cmd.updateBuffer(buffer,0,sizeof(Params),&params);",
                      "cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,readers,"});

        for (const char* name : {"CloudRayMarch", "CloudTemporal"})
        {
            CAPTURE(name);
            const std::string base = std::string("graphics/render/cloud/") + name;
            const std::string code = compactSource((base + ".cpp").c_str());
            checkInOrder(code, {"::dispatch(constvk::CommandBuffer&cmd){",
                                "common::recordUniformUpdate(cmd,paramsBuffer,params,vk::PipelineStageFlagBits::eComputeShader);",
                                "cmd.bindPipeline("});
            CHECK(code.find("eHostVisible") == std::string::npos);
            CHECK(compactSource((base + ".hpp").c_str()).find("paramsBufferMapped") == std::string::npos);
        }

        // The sky pass reads the atmosphere's buffer in its fragment shader.
        checkInOrder(compactSource("graphics/render/atmosphere/AtmospherePipelineRender.cpp"),
                     {"AtmospherePipeline::dispatchCompute(",
                      "common::recordUniformUpdate(cmd,paramsBuffer,buildGPUParams(),"
                      "core::sharedStages(device.getQueueFamilyIndices(),"
                      "vk::PipelineStageFlagBits::eComputeShader|vk::PipelineStageFlagBits::eFragmentShader));",
                      "if(paramsDirty)"});
        CHECK(compactSource("graphics/render/atmosphere/AtmospherePipeline.hpp").find("paramsBufferMapped") == std::string::npos);
    }

    TEST_CASE("VK-1905: the grass upload has one staging copy per frame in flight, and only the main view uses it")
    {
        const std::string upload = bodyOf(compactSource("graphics/render/gpudriven/GPUDrivenRendererVegetation.cpp"),
                                          "voidGPUDrivenRenderer::dispatchGrassCompute(",
                                          "voidGPUDrivenRenderer::renderGrassDraw(");
        checkInOrder(upload, {"if(GPUDrivenRenderer::isThreadLocalRTTContext())return;",
                              "needsVegetationUpload(visibleTiles)",
                              "auto&staging=vegetation.instanceStaging[vegetation.instanceStagingSlot];",
                              "vegetation.instanceStagingSlot=(vegetation.instanceStagingSlot+1)%core::MAX_FRAMES_IN_FLIGHT;",
                              "ensureInstanceStagingCapacity(staging,dataSize);",
                              "std::memcpy(staging.allocation.mappedPtr,",
                              "readers=core::sharedStages(device.getQueueFamilyIndices(),"
                              "vk::PipelineStageFlagBits::eTaskShaderEXT|vk::PipelineStageFlagBits::eMeshShaderEXT);",
                              "cmd.pipelineBarrier(readers,vk::PipelineStageFlagBits::eTransfer,",
                              "cmd.copyBuffer(staging.buffer,vegetation.grassInstanceBuffer,"});
        CHECK(compactSource("graphics/render/gpudriven/GPUDrivenState.hpp")
                  .find("std::array<InstanceStaging,core::MAX_FRAMES_IN_FLIGHT>instanceStaging") != std::string::npos);
    }

    TEST_CASE("VK-1905: the probe capture signals no semaphore, because nobody waits for it")
    {
        const std::string capture = bodyOf(compactSource("graphics/render/probe/ReflectionProbeManager.cpp"),
                                           "voidReflectionProbeManager::ensureCaptureViewport(",
                                           "ReflectionProbeManager::selectNextDirtyProbe(");
        checkInOrder(capture, {"if(captureViewport&&captureViewport->getImageCount()!=swapChain.getImageCount()){",
                               "captureViewport->cleanUp();captureViewport.reset();", "if(captureViewport)return;",
                               "captureViewport->setSignalsRenderComplete(false);", "captureViewport->init("});

        const std::string render = bodyOf(compactSource("graphics/render/RenderTextureViewPort.cpp"),
                                          "RenderTextureViewPort::render(", "voidRenderTextureViewPort::cleanUp(");
        checkInOrder(render, {"signalSemaphore=signalsRenderComplete?renderCompleteSemaphores[imageIndex]:vk::Semaphore{};",
                              "signalsRenderComplete?1u:0u,&signalSemaphore);",
                              "device.submitGraphics(submitInfo,inFlightFences[imageIndex]);",
                              "lastRenderCompleteSemaphore=signalSemaphore;"});
    }

    TEST_CASE("VK-1905: a swapchain with more images indexes nothing out of range")
    {
        const std::string recreate = bodyOf(compactSource("graphics/render/OffScreenViewPort.cpp"),
                                            "voidOffScreenViewPort::recreate(){", "renderPassHandler->recreate();");
        checkInOrder(recreate, {"device.getLogicalDevice().waitIdle();", "commandPool->recreate();",
                                "tailCommandPool->recreate();"});

        const std::string viewport = compactSource("graphics/render/RenderTextureViewPort.cpp");
        checkInOrder(bodyOf(viewport, "RenderTextureViewPort::render(", "voidRenderTextureViewPort::cleanUp("),
                     {"if(!hasResourcesFor(imageIndex)){return", "ensurePerRTTResources(mainPassHandler);",
                      "lastRenderedImageIndex=imageIndex;", "inFlightFences[imageIndex]"});
        const std::string sets = bodyOf(viewport, "voidRenderTextureViewPort::ensurePerRTTDescriptorResources(",
                                        "voidRenderTextureViewPort::cleanupPerRTTDescriptorResources(");
        CHECK(sets.find("imageCount=static_cast<uint32_t>(rttMeshCameraUBOs.size());") != std::string::npos);
        CHECK(sets.find("swapChain.getImageCount()") == std::string::npos);
    }
}
