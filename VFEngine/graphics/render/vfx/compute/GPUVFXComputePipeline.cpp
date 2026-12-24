#include "GPUVFXComputePipeline.hpp"
#include "GPUVFXTypes.hpp"
#include "../../../core/Device.hpp"
#include "../../../core/Shader.hpp"
#include "../../../core/PipelineUtilities.hpp"
#include "../../../core/BufferUtilities.hpp"
#include "../../../core/ImageUtilities.hpp"
#include "print/Log.hpp"
#include <cstring>

namespace render::vfx
{
    GPUVFXComputePipeline::GPUVFXComputePipeline(core::Device& device)
        : device(device)
    {
    }

    GPUVFXComputePipeline::~GPUVFXComputePipeline()
    {
        cleanup();
    }

    void GPUVFXComputePipeline::init()
    {
        if (initialized)
        {
            return;
        }

        createDescriptorSetLayout();
        createPipelineLayout();
        createComputePipeline();
        createDescriptorPool();
        allocateDescriptorSets();
        createDepthCollisionResources(); // VK-1502

        initialized = true;
    }

    void GPUVFXComputePipeline::cleanup()
    {
        if (!initialized)
        {
            return;
        }

        vk::Device vkDevice = device.getLogicalDevice();

        // VK-1502: depth-buffer collision resources.
        if (fallbackDepthImageView)
        {
            vkDevice.destroyImageView(fallbackDepthImageView);
            fallbackDepthImageView = nullptr;
        }
        if (fallbackDepthImage)
        {
            vkDevice.destroyImage(fallbackDepthImage);
            fallbackDepthImage = nullptr;
            device.getMemoryManager().free(fallbackDepthAllocation);
        }
        if (depthSampler)
        {
            vkDevice.destroySampler(depthSampler);
            depthSampler = nullptr;
        }
        if (cameraSSBO)
        {
            vkDevice.destroyBuffer(cameraSSBO);
            cameraSSBO = nullptr;
            device.getMemoryManager().free(cameraSSBOAllocation);
            cameraSSBOMapped = nullptr;
        }

        if (computePipeline)
        {
            vkDevice.destroyPipeline(computePipeline);
            computePipeline = nullptr;
        }

        if (pipelineLayout)
        {
            vkDevice.destroyPipelineLayout(pipelineLayout);
            pipelineLayout = nullptr;
        }

        if (descriptorPool)
        {
            vkDevice.destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
        }

        if (descriptorSetLayout)
        {
            vkDevice.destroyDescriptorSetLayout(descriptorSetLayout);
            descriptorSetLayout = nullptr;
        }

        shader.reset();

        initialized = false;
    }

    void GPUVFXComputePipeline::createDescriptorSetLayout()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        // Bindings 0-11 are storage buffers (11 = childSpawnBuffer, VK-1501). VK-1502 adds binding 12 =
        // camera as a read-only SSBO, and binding 13 = last-frame depth (combined-image-sampler array,
        // one element per frame-in-flight).
        constexpr uint32_t STORAGE_BINDING_COUNT = 13; // 0-11 buffers + 12 camera SSBO
        constexpr uint32_t BINDING_COUNT = 14;         // + 13 depth sampler array
        std::array<vk::DescriptorSetLayoutBinding, BINDING_COUNT> bindings{};

        for (uint32_t i = 0; i < STORAGE_BINDING_COUNT; ++i)
        {
            bindings[i].binding = i;
            bindings[i].descriptorType = vk::DescriptorType::eStorageBuffer;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = vk::ShaderStageFlagBits::eCompute;
        }

        bindings[13].binding = 13; // VK-1502: prevFrameDepth[MAX_FRAMES_IN_FLIGHT]
        bindings[13].descriptorType = vk::DescriptorType::eCombinedImageSampler;
        bindings[13].descriptorCount = core::MAX_FRAMES_IN_FLIGHT;
        bindings[13].stageFlags = vk::ShaderStageFlagBits::eCompute;

        descriptorSetLayout = core::PipelineUtilities::createUpdateAfterBindLayout(vkDevice, bindings.data(), static_cast<uint32_t>(bindings.size()));
    }

    void GPUVFXComputePipeline::createPipelineLayout()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::PushConstantRange pushConstantRange{};
        pushConstantRange.stageFlags = vk::ShaderStageFlagBits::eCompute;
        pushConstantRange.offset = 0;
        pushConstantRange.size = sizeof(GPUVFXComputePushConstants);

        vk::PipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &descriptorSetLayout;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &pushConstantRange;

        pipelineLayout = vkDevice.createPipelineLayout(layoutInfo);
    }

    void GPUVFXComputePipeline::createComputePipeline()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        shader = std::make_unique<core::Shader>(device);
        shader->readShader("../../resources/shaders/vfx/vfx_particle_sim.glsl");

        const auto& stages = shader->getShaderStages();
        if (stages.empty())
        {
            vfLogError("GPUVFXComputePipeline: Failed to load shader: {}",
                        shader->getLastCompilationError());
            return;
        }

        vk::ComputePipelineCreateInfo pipelineInfo{};
        pipelineInfo.stage = stages[0];
        pipelineInfo.layout = pipelineLayout;

        computePipeline = core::PipelineUtilities::createComputePipeline(vkDevice, pipelineInfo);
        if (!computePipeline)
        {
            vfLogError("GPUVFXComputePipeline: Failed to create compute pipeline");
            return;
        }
    }

    void GPUVFXComputePipeline::createDescriptorPool()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        std::array<vk::DescriptorPoolSize, 2> poolSizes{};
        poolSizes[0].type = vk::DescriptorType::eStorageBuffer;
        poolSizes[0].descriptorCount = 13 * core::MAX_FRAMES_IN_FLIGHT; // 0-11 buffers + 12 camera SSBO (VK-1502)
        poolSizes[1].type = vk::DescriptorType::eCombinedImageSampler;
        poolSizes[1].descriptorCount = core::MAX_FRAMES_IN_FLIGHT * core::MAX_FRAMES_IN_FLIGHT; // 13 = prevFrameDepth[] (VK-1502)

        descriptorPool = core::PipelineUtilities::createUpdateAfterBindPool(vkDevice, core::MAX_FRAMES_IN_FLIGHT, poolSizes.data(), static_cast<uint32_t>(poolSizes.size()));
    }

    void GPUVFXComputePipeline::allocateDescriptorSets()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        std::array<vk::DescriptorSetLayout, core::MAX_FRAMES_IN_FLIGHT> layouts;
        layouts.fill(descriptorSetLayout);

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = static_cast<uint32_t>(layouts.size());
        allocInfo.pSetLayouts = layouts.data();

        auto result = vkDevice.allocateDescriptorSets(allocInfo);
        std::copy(result.begin(), result.end(), descriptorSets.begin());
        descriptorsNeedUpdate.fill(true);
    }

    void GPUVFXComputePipeline::updateDescriptors(const GPUVFXBufferSet& buffers)
    {
        if (buffers.particleBuffer != cachedBuffers.particleBuffer ||
            buffers.configBuffer != cachedBuffers.configBuffer ||
            buffers.stateBuffer != cachedBuffers.stateBuffer ||
            buffers.drawCommandBuffer != cachedBuffers.drawCommandBuffer ||
            buffers.lutBuffer != cachedBuffers.lutBuffer ||
            buffers.ribbonRingBuffer != cachedBuffers.ribbonRingBuffer ||
            buffers.ribbonHeadBuffer != cachedBuffers.ribbonHeadBuffer ||
            buffers.eventBuffer != cachedBuffers.eventBuffer ||
            buffers.colliderBuffer != cachedBuffers.colliderBuffer ||
            buffers.terrainBuffer != cachedBuffers.terrainBuffer ||
            buffers.spawnRequestBuffer != cachedBuffers.spawnRequestBuffer ||
            buffers.childSpawnBuffer != cachedBuffers.childSpawnBuffer)
        {
            cachedBuffers = buffers;
            descriptorsNeedUpdate.fill(true);
        }
    }

    void GPUVFXComputePipeline::writeDescriptors(uint32_t copy)
    {
        if (!descriptorsNeedUpdate[copy])
        {
            return;
        }

        vk::Device vkDevice = device.getLogicalDevice();

        // Buffers ordered by binding index: particle(0), config(1), state(2),
        // drawCommand(3), lut(4), ribbonRing(5), ribbonHead(6), event(7),
        // collider(8), terrain(9), spawnRequest(10), childSpawn(11), camera SSBO(12, VK-1502)
        const auto whole = [](vk::Buffer buffer)
        {
            return vk::DescriptorBufferInfo{buffer, 0, VK_WHOLE_SIZE};
        };
        const auto copyOf = [copy](const GPUVFXFrameBuffer& frameBuffer)
        {
            return vk::DescriptorBufferInfo{frameBuffer.buffer, copy * frameBuffer.copySize, frameBuffer.copySize};
        };
        std::array<vk::DescriptorBufferInfo, 13> bufferInfos = {
            whole(cachedBuffers.particleBuffer),
            copyOf(cachedBuffers.configBuffer),
            whole(cachedBuffers.stateBuffer),
            whole(cachedBuffers.drawCommandBuffer),
            copyOf(cachedBuffers.lutBuffer),
            whole(cachedBuffers.ribbonRingBuffer),
            whole(cachedBuffers.ribbonHeadBuffer),
            whole(cachedBuffers.eventBuffer),
            copyOf(cachedBuffers.colliderBuffer),
            copyOf(cachedBuffers.terrainBuffer),
            whole(cachedBuffers.spawnRequestBuffer),
            whole(cachedBuffers.childSpawnBuffer),
            copyOf({cameraSSBO, CAMERA_COPY_SIZE})
        };

        std::array<vk::WriteDescriptorSet, 14> writes{};

        for (uint32_t i = 0; i < 13; ++i)
        {
            writes[i].dstSet = descriptorSets[copy];
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = vk::DescriptorType::eStorageBuffer;
            writes[i].pBufferInfo = &bufferInfos[i];
        }

        // VK-1502: last-frame depth sampler array (binding 13). Bind the real prevFrameDepth views when
        // available, else the 1x1 fallback (value 1.0 = far => "no hit"). Layout is eShaderReadOnlyOptimal
        // for both (fallback is transitioned once at creation; prevFrameDepth is left in it by DepthCopy).
        std::array<vk::DescriptorImageInfo, core::MAX_FRAMES_IN_FLIGHT> depthInfos{};
        for (uint32_t i = 0; i < core::MAX_FRAMES_IN_FLIGHT; ++i)
        {
            depthInfos[i].imageView = boundDepthViews[i] ? boundDepthViews[i] : fallbackDepthImageView;
            depthInfos[i].imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            depthInfos[i].sampler = depthSampler;
        }

        writes[13].dstSet = descriptorSets[copy];
        writes[13].dstBinding = 13;
        writes[13].descriptorCount = core::MAX_FRAMES_IN_FLIGHT;
        writes[13].descriptorType = vk::DescriptorType::eCombinedImageSampler;
        writes[13].pImageInfo = depthInfos.data();

        vkDevice.updateDescriptorSets(writes, {});

        descriptorsNeedUpdate[copy] = false;
    }

    void GPUVFXComputePipeline::createDepthCollisionResources()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        // Camera SSBO (host-visible, mapped) bound at binding 12; dispatch() fills the frame's copy.
        core::BufferInfoRequest cameraRequest(vkDevice, device.getPhysicalDevice());
        cameraRequest.usage = vk::BufferUsageFlagBits::eStorageBuffer;
        cameraRequest.properties = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
        cameraRequest.size = CAMERA_COPY_SIZE * core::MAX_FRAMES_IN_FLIGHT;
        core::BufferUtilities::createBuffer(cameraRequest, cameraSSBO, cameraSSBOAllocation, device.getMemoryManager());
        cameraSSBOMapped = cameraSSBOAllocation.mappedPtr;

        depthSampler = core::ImageUtilities::createVFXDepthSampler(vkDevice);

        // 1x1 fallback depth (value 1.0 = far). Bound whenever no real last-frame depth is available so the
        // binding-13 sampler array is always valid (the set layout is UpdateAfterBind but not PartiallyBound).
        core::ImageInfoRequest fallbackInfo(
            vkDevice, device.getPhysicalDevice(),
            1, 1, 1, 1,
            vk::Format::eR32Sfloat,
            vk::ImageTiling::eOptimal,
            vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
            vk::MemoryPropertyFlagBits::eDeviceLocal);
        core::ImageUtilities::createImage(fallbackInfo, fallbackDepthImage, fallbackDepthAllocation, device.getMemoryManager());

        core::ImageViewInfoRequest fallbackView(
            vkDevice, fallbackDepthImage,
            vk::Format::eR32Sfloat,
            vk::ImageAspectFlagBits::eColor,
            vk::ImageViewType::e2D);
        core::ImageUtilities::createImageView(fallbackView, fallbackDepthImageView);

        const float farValue = 1.0f; // uploadStagedPixelData leaves the image in eShaderReadOnlyOptimal
        core::ImageUtilities::uploadStagedPixelData(device, fallbackDepthImage, &farValue, sizeof(farValue), 1, 1);
    }

    void GPUVFXComputePipeline::updateCameraUBO(
        const glm::mat4& view, const glm::mat4& projection,
        const glm::vec3& cameraPos, float time, float nearPlane, float farPlane)
    {
        // Update only the view/projection fields on the CPU shadow; the depth-collision state fields
        // (depthCollisionActive / prevDepthSlot) are owned by setDepthCollisionState and preserved here.
        cpuCamera.view = view;
        cpuCamera.projection = projection;
        cpuCamera.cameraPos = cameraPos;
        cpuCamera.time = time;
        cpuCamera.nearPlane = nearPlane;
        cpuCamera.farPlane = farPlane;
    }

    void GPUVFXComputePipeline::setDepthCollisionState(uint32_t prevDepthSlot, bool active)
    {
        cpuCamera.prevDepthSlot = prevDepthSlot;
        cpuCamera.depthCollisionActive = active ? 1u : 0u;
    }

    void GPUVFXComputePipeline::setPrevFrameDepthImages(const std::array<vk::ImageView, core::MAX_FRAMES_IN_FLIGHT>& views)
    {
        if (views != boundDepthViews)
        {
            boundDepthViews = views;
            descriptorsNeedUpdate.fill(true); // rewrite binding 13 on each set's next dispatch (image identity changed)
        }
    }

    void GPUVFXComputePipeline::dispatch(
        vk::CommandBuffer cmd,
        uint32_t emitterIndex,
        uint32_t particleCount,
        uint32_t frameNumber,
        uint32_t emitterCount,
        uint32_t channelRequestBase,
        uint32_t particlesPerRequest,
        uint32_t gpuChildRegion)
    {
        if (!initialized || particleCount == 0)
        {
            return;
        }

        const uint32_t copy = cachedBuffers.configBuffer.currentCopy();
        if (cameraSSBOMapped)
        {
            std::memcpy(static_cast<std::byte*>(cameraSSBOMapped) + copy * CAMERA_COPY_SIZE, &cpuCamera, sizeof(cpuCamera));
        }
        writeDescriptors(copy);

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, computePipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, pipelineLayout,
                               0, descriptorSets[copy], {});

        uint32_t groupCount = (particleCount + GPUVFXConstants::WORKGROUP_SIZE - 1) /
            GPUVFXConstants::WORKGROUP_SIZE;

        GPUVFXComputePushConstants pushConstants{};
        pushConstants.emitterIndex = emitterIndex;
        pushConstants.frameNumber = frameNumber;
        pushConstants.emitterCount = emitterCount;
        pushConstants.channelRequestBase = channelRequestBase;
        pushConstants.particlesPerRequest = particlesPerRequest;
        pushConstants.gpuChildRegion = gpuChildRegion;

        cmd.pushConstants(pipelineLayout, vk::ShaderStageFlagBits::eCompute,
                          0, sizeof(GPUVFXComputePushConstants), &pushConstants);

        cmd.dispatch(groupCount, 1, 1);
    }

    void GPUVFXComputePipeline::insertBarriersBeforeCompute(
        vk::CommandBuffer cmd,
        vk::Buffer stateBuffer,
        vk::Buffer drawCommandBuffer,
        vk::Buffer particleBuffer,
        vk::Buffer eventBuffer)
    {
        std::vector<vk::BufferMemoryBarrier> barriers;
        barriers.reserve(8);

        vk::BufferMemoryBarrier stateBarrier{};
        stateBarrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        stateBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
        stateBarrier.buffer = stateBuffer;
        stateBarrier.offset = 0;
        stateBarrier.size = VK_WHOLE_SIZE;
        barriers.push_back(stateBarrier);

        vk::BufferMemoryBarrier drawCmdBarrier{};
        drawCmdBarrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        drawCmdBarrier.dstAccessMask = vk::AccessFlagBits::eShaderWrite;
        drawCmdBarrier.buffer = drawCommandBuffer;
        drawCmdBarrier.offset = 0;
        drawCmdBarrier.size = VK_WHOLE_SIZE;
        barriers.push_back(drawCmdBarrier);

        vk::BufferMemoryBarrier particleBarrier{};
        particleBarrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        particleBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
        particleBarrier.buffer = particleBuffer;
        particleBarrier.offset = 0;
        particleBarrier.size = VK_WHOLE_SIZE;
        barriers.push_back(particleBarrier);

        if (eventBuffer)
        {
            vk::BufferMemoryBarrier eventBarrier{};
            eventBarrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
            eventBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
            eventBarrier.buffer = eventBuffer;
            eventBarrier.offset = 0;
            eventBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(eventBarrier);
        }

        if (cachedBuffers.spawnRequestBuffer)
        {
            vk::BufferMemoryBarrier spawnRequestBarrier{};
            spawnRequestBarrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
            spawnRequestBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
            spawnRequestBarrier.buffer = cachedBuffers.spawnRequestBuffer;
            spawnRequestBarrier.offset = 0;
            spawnRequestBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(spawnRequestBarrier);
        }

        // The head of a new slot was cleared. No transfer writes the ring, but the previous frame's simulation wrote
        // both, and insertBarriersAfterCompute made that visible to the draws only.
        for (const vk::Buffer ribbonBuffer : {cachedBuffers.ribbonRingBuffer, cachedBuffers.ribbonHeadBuffer})
        {
            vk::BufferMemoryBarrier ribbonBarrier{};
            ribbonBarrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
            ribbonBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
            ribbonBarrier.buffer = ribbonBuffer;
            ribbonBarrier.offset = 0;
            ribbonBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(ribbonBarrier);
        }

        if (cachedBuffers.childSpawnBuffer)
        {
            // VK-1501: the counter reset (fillBuffer) must be visible before parents atomicAdd this
            // frame's write-half counters; children also read (read-half) so include ShaderRead.
            vk::BufferMemoryBarrier childSpawnBarrier{};
            childSpawnBarrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
            childSpawnBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
            childSpawnBarrier.buffer = cachedBuffers.childSpawnBuffer;
            childSpawnBarrier.offset = 0;
            childSpawnBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(childSpawnBarrier);
        }

        cmd.pipelineBarrier(
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eComputeShader,
            {},
            {},
            barriers,
            {}
        );
    }

    void GPUVFXComputePipeline::insertChildSpawnComputeBarrier(vk::CommandBuffer cmd)
    {
        // VK-1501: cross-frame RAW. The previous frame's parent appends (ShaderWrite) into what is now
        // the read half must be visible to this frame's child-listener reads (ShaderRead). Consecutive
        // frames can overlap on the GPU, so submission order alone is insufficient -- an explicit
        // compute->compute dependency is required. This runs once before the dispatch loop.
        if (!cachedBuffers.childSpawnBuffer)
        {
            return;
        }

        vk::BufferMemoryBarrier barrier{};
        barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
        barrier.buffer = cachedBuffers.childSpawnBuffer;
        barrier.offset = 0;
        barrier.size = VK_WHOLE_SIZE;

        cmd.pipelineBarrier(
            vk::PipelineStageFlagBits::eComputeShader,
            vk::PipelineStageFlagBits::eComputeShader,
            {},
            {},
            {barrier},
            {}
        );
    }

    vk::PipelineStageFlags GPUVFXComputePipeline::drawReadStages() const
    {
        // With a compute-only family the commands may be recorded for its queue, where a barrier must not name the
        // vertex shader. The graphics submit then waits for the compute submit's semaphore.
        if (device.getQueueFamilyIndices().hasDedicatedComputeFamily())
        {
            return vk::PipelineStageFlagBits::eAllCommands;
        }
        return vk::PipelineStageFlagBits::eDrawIndirect | vk::PipelineStageFlagBits::eVertexShader;
    }

    void GPUVFXComputePipeline::insertBarriersAfterCompute(vk::CommandBuffer cmd,
                                                           const GPUVFXBufferSet& buffers)
    {
        std::vector<vk::BufferMemoryBarrier> barriers;
        barriers.reserve(5);

        vk::BufferMemoryBarrier particleBarrier{};
        particleBarrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
        particleBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
        particleBarrier.buffer = buffers.particleBuffer;
        particleBarrier.offset = 0;
        particleBarrier.size = VK_WHOLE_SIZE;
        barriers.push_back(particleBarrier);

        vk::BufferMemoryBarrier stateBarrier{};
        stateBarrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
        stateBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
        stateBarrier.buffer = buffers.stateBuffer;
        stateBarrier.offset = 0;
        stateBarrier.size = VK_WHOLE_SIZE;
        barriers.push_back(stateBarrier);

        vk::BufferMemoryBarrier drawCmdBarrier{};
        drawCmdBarrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
        drawCmdBarrier.dstAccessMask = vk::AccessFlagBits::eIndirectCommandRead;
        drawCmdBarrier.buffer = buffers.drawCommandBuffer;
        drawCmdBarrier.offset = 0;
        drawCmdBarrier.size = VK_WHOLE_SIZE;
        barriers.push_back(drawCmdBarrier);

        if (buffers.ribbonRingBuffer)
        {
            vk::BufferMemoryBarrier ringBarrier{};
            ringBarrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
            ringBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
            ringBarrier.buffer = buffers.ribbonRingBuffer;
            ringBarrier.offset = 0;
            ringBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(ringBarrier);
        }

        if (buffers.ribbonHeadBuffer)
        {
            vk::BufferMemoryBarrier headBarrier{};
            headBarrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
            headBarrier.dstAccessMask = vk::AccessFlagBits::eShaderRead;
            headBarrier.buffer = buffers.ribbonHeadBuffer;
            headBarrier.offset = 0;
            headBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(headBarrier);
        }

        if (buffers.eventBuffer)
        {
            vk::BufferMemoryBarrier eventBarrier{};
            eventBarrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
            eventBarrier.dstAccessMask = vk::AccessFlagBits::eTransferRead;
            eventBarrier.buffer = buffers.eventBuffer;
            eventBarrier.offset = 0;
            eventBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(eventBarrier);
        }

        cmd.pipelineBarrier(
            vk::PipelineStageFlagBits::eComputeShader,
            drawReadStages() | vk::PipelineStageFlagBits::eTransfer,
            {},
            {},
            barriers,
            {}
        );
    }

    void GPUVFXComputePipeline::insertBarriersBeforeTransfer(
        vk::CommandBuffer cmd,
        vk::Buffer stateBuffer,
        vk::Buffer drawCommandBuffer,
        vk::Buffer particleBuffer)
    {
        std::vector<vk::BufferMemoryBarrier> barriers(4);

        barriers[0].srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
        barriers[0].dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        barriers[0].buffer = stateBuffer;
        barriers[0].offset = 0;
        barriers[0].size = VK_WHOLE_SIZE;

        barriers[1].srcAccessMask = vk::AccessFlagBits::eShaderWrite;
        barriers[1].dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        barriers[1].buffer = drawCommandBuffer;
        barriers[1].offset = 0;
        barriers[1].size = VK_WHOLE_SIZE;

        barriers[2].srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
        barriers[2].dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        barriers[2].buffer = particleBuffer;
        barriers[2].offset = 0;
        barriers[2].size = VK_WHOLE_SIZE;

        barriers[3].srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
        barriers[3].dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        barriers[3].buffer = cachedBuffers.ribbonHeadBuffer;
        barriers[3].offset = 0;
        barriers[3].size = VK_WHOLE_SIZE;

        if (cachedBuffers.spawnRequestBuffer)
        {
            vk::BufferMemoryBarrier spawnRequestBarrier{};
            spawnRequestBarrier.srcAccessMask = vk::AccessFlagBits::eShaderRead;
            spawnRequestBarrier.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
            spawnRequestBarrier.buffer = cachedBuffers.spawnRequestBuffer;
            spawnRequestBarrier.offset = 0;
            spawnRequestBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(spawnRequestBarrier);
        }

        if (cachedBuffers.childSpawnBuffer)
        {
            // VK-1501: WAR -- the previous frame's child reads and parent writes must complete before
            // this frame's fillBuffer counter reset (TransferWrite) overwrites the write-half counters.
            vk::BufferMemoryBarrier childSpawnBarrier{};
            childSpawnBarrier.srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
            childSpawnBarrier.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
            childSpawnBarrier.buffer = cachedBuffers.childSpawnBuffer;
            childSpawnBarrier.offset = 0;
            childSpawnBarrier.size = VK_WHOLE_SIZE;
            barriers.push_back(childSpawnBarrier);
        }

        // On one queue the previous frame's draws may still read what this frame is about to write. Waiting for them is
        // enough: they wrote nothing, so there is no access to add. The barrier before the dispatches carries the wait
        // on to the simulation's own writes.
        cmd.pipelineBarrier(
            vk::PipelineStageFlagBits::eComputeShader | drawReadStages(),
            vk::PipelineStageFlagBits::eTransfer,
            {},
            {},
            barriers,
            {}
        );
    }

    void GPUVFXComputePipeline::insertTransferToTransferBarrier(
        vk::CommandBuffer cmd,
        vk::Buffer stateBuffer)
    {
        vk::BufferMemoryBarrier barrier{};
        barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.dstAccessMask = vk::AccessFlagBits::eTransferWrite;
        barrier.buffer = stateBuffer;
        barrier.offset = 0;
        barrier.size = VK_WHOLE_SIZE;

        cmd.pipelineBarrier(
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eTransfer,
            {},
            {},
            {barrier},
            {}
        );
    }
}
