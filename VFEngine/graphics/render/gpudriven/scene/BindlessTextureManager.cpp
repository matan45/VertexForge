#include "BindlessTextureManager.hpp"
#include "../../../core/Device.hpp"
#include "print/Log.hpp"
#include <stdexcept>


namespace render::gpudriven {

    BindlessTextureManager::BindlessTextureManager(core::Device& device, uint32_t maxTextures)
        : device(device), requestedMaxTextures(maxTextures)
    {
    }

    BindlessTextureManager::~BindlessTextureManager()
    {
        cleanup();
    }

    void BindlessTextureManager::init()
    {
        if (initialized) {
            return;
        }

        // Validate against hardware limits
        auto limits = device.getPhysicalDevice().getProperties().limits;
        uint32_t maxSampledImages = limits.maxPerStageDescriptorSampledImages;
        effectiveMaxTextures = requestedMaxTextures;
        if (effectiveMaxTextures > maxSampledImages)
        {
            vfLogWarning("BindlessTextureManager: MAX_BINDLESS_TEXTURES ({}) exceeds device limit ({}), clamping",
                         effectiveMaxTextures, maxSampledImages);
            effectiveMaxTextures = maxSampledImages;
        }

        vfLogDebug("BindlessTextureManager: Initializing with max {} textures", effectiveMaxTextures);

        createDescriptorSetLayout();
        createDescriptorPool();
        allocateDescriptorSet();

        initialized = true;
    }

    void BindlessTextureManager::cleanup()
    {
        if (!initialized) {
            return;
        }

        std::lock_guard lock(textureMutex);

        vk::Device vkDevice = device.getLogicalDevice();

        if (descriptorPool) {
            vkDevice.destroyDescriptorPool(descriptorPool);
            descriptorPool = nullptr;
        }

        if (descriptorSetLayout) {
            vkDevice.destroyDescriptorSetLayout(descriptorSetLayout);
            descriptorSetLayout = nullptr;
        }

        texturePathToIndex.clear();
        freeIndices.clear();
        releasedSlots = {};
        tableFullLogged = false;
        nextTextureIndex = 1;
        initialized = false;
        defaultTextureSet = false;

    }

    void BindlessTextureManager::createDescriptorSetLayout()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::DescriptorSetLayoutBinding textureBinding{};
        textureBinding.binding = 0;
        textureBinding.descriptorType = vk::DescriptorType::eCombinedImageSampler;
        textureBinding.descriptorCount = effectiveMaxTextures;
        textureBinding.stageFlags = vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute;
        textureBinding.pImmutableSamplers = nullptr;

        std::array<vk::DescriptorBindingFlags, 1> bindingFlags = {
            vk::DescriptorBindingFlagBits::ePartiallyBound |
            vk::DescriptorBindingFlagBits::eVariableDescriptorCount |
            vk::DescriptorBindingFlagBits::eUpdateAfterBind |
            // VK-1926: a new slot is written while submitted frames use the others.
            vk::DescriptorBindingFlagBits::eUpdateUnusedWhilePending
        };

        vk::DescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsInfo{};
        bindingFlagsInfo.bindingCount = 1;
        bindingFlagsInfo.pBindingFlags = bindingFlags.data();

        vk::DescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.pNext = &bindingFlagsInfo;
        layoutInfo.flags = vk::DescriptorSetLayoutCreateFlagBits::eUpdateAfterBindPool;
        layoutInfo.bindingCount = 1;
        layoutInfo.pBindings = &textureBinding;

        descriptorSetLayout = vkDevice.createDescriptorSetLayout(layoutInfo);
        vfLogDebug("BindlessTextureManager: Created descriptor set layout");
    }

    void BindlessTextureManager::createDescriptorPool()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::DescriptorPoolSize poolSize{};
        poolSize.type = vk::DescriptorType::eCombinedImageSampler;
        poolSize.descriptorCount = effectiveMaxTextures;

        vk::DescriptorPoolCreateInfo poolInfo{};
        poolInfo.flags = vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;

        descriptorPool = vkDevice.createDescriptorPool(poolInfo);
        vfLogDebug("BindlessTextureManager: Created descriptor pool");
    }

    void BindlessTextureManager::allocateDescriptorSet()
    {
        vk::Device vkDevice = device.getLogicalDevice();

        uint32_t variableDescCount = effectiveMaxTextures;

        vk::DescriptorSetVariableDescriptorCountAllocateInfo variableCountInfo{};
        variableCountInfo.descriptorSetCount = 1;
        variableCountInfo.pDescriptorCounts = &variableDescCount;

        vk::DescriptorSetAllocateInfo allocInfo{};
        allocInfo.pNext = &variableCountInfo;
        allocInfo.descriptorPool = descriptorPool;
        allocInfo.descriptorSetCount = 1;
        allocInfo.pSetLayouts = &descriptorSetLayout;

        std::vector<vk::DescriptorSet> sets = vkDevice.allocateDescriptorSets(allocInfo);
        descriptorSet = sets[0];

        vfLogDebug("BindlessTextureManager: Allocated descriptor set");
    }

    void BindlessTextureManager::setDefaultTexture(vk::ImageView imageView, vk::Sampler sampler)
    {
        if (!initialized) {
            throw std::runtime_error("BindlessTextureManager: Cannot set default texture before initialization");
        }

        defaultImageView = imageView;
        defaultSampler = sampler;
        updateDescriptor(0, imageView, sampler);
        defaultTextureSet = true;

        vfLogDebug("BindlessTextureManager: Set default texture at index 0");
    }

    uint32_t BindlessTextureManager::registerTexture(const std::string& path, vk::ImageView imageView, vk::Sampler sampler)
    {
        if (!initialized) {
            throw std::runtime_error("BindlessTextureManager: Cannot register texture before initialization");
        }

        std::lock_guard lock(textureMutex);

        auto it = texturePathToIndex.find(path);
        if (it != texturePathToIndex.end()) {
            return it->second;
        }

        uint32_t index;
        if (!freeIndices.empty()) {
            index = freeIndices.back();
            freeIndices.pop_back();
        }
        else {
            if (nextTextureIndex >= effectiveMaxTextures) {
                // Whoever got no slot asks again every frame.
                if (!tableFullLogged)
                    vfLogError("BindlessTextureManager: Maximum texture count ({}) exceeded", effectiveMaxTextures);
                tableFullLogged = true;
                return INVALID_TEXTURE_INDEX;
            }
            index = nextTextureIndex++;
        }
        texturePathToIndex[path] = index;

        updateDescriptor(index, imageView, sampler);

        vfLogDebug("BindlessTextureManager: Registered texture '{}' at index {}", path, index);
        return index;
    }

    void BindlessTextureManager::updateTexture(uint32_t index, vk::ImageView imageView, vk::Sampler sampler)
    {
        if (!initialized || index == INVALID_TEXTURE_INDEX) {
            return;
        }

        std::lock_guard lock(textureMutex);
        updateDescriptor(index, imageView, sampler);
    }

    void BindlessTextureManager::unregisterTexture(const std::string& path)
    {
        if (!initialized) {
            return;
        }

        std::lock_guard lock(textureMutex);

        auto it = texturePathToIndex.find(path);
        if (it == texturePathToIndex.end()) {
            vfLogWarning("BindlessTextureManager: Texture '{}' not found for unregister", path);
            return;
        }

        uint32_t index = it->second;

        if (index == 0) {
            vfLogWarning("BindlessTextureManager: Cannot unregister default texture (index 0)");
            return;
        }

        if (defaultTextureSet) {
            updateDescriptor(index, defaultImageView, defaultSampler);
        }

        freeIndices.push_back(index);
        texturePathToIndex.erase(it);
        tableFullLogged = false;

        vfLogDebug("BindlessTextureManager: Unregistered texture '{}' at index {} (free slots: {})",
                  path, index, freeIndices.size());
    }

    void BindlessTextureManager::releaseTexture(const std::string& path)
    {
        if (!initialized) {
            return;
        }

        std::lock_guard lock(textureMutex);

        auto it = texturePathToIndex.find(path);
        if (it == texturePathToIndex.end()) {
            return;
        }

        releasedSlots.hold(it->second);
        texturePathToIndex.erase(it);
    }

    void BindlessTextureManager::onSceneUpdate()
    {
        if (!initialized) {
            return;
        }

        std::lock_guard lock(textureMutex);

        releasedSlots.onSceneUpdate([this](uint32_t index)
        {
            if (defaultTextureSet) {
                updateDescriptor(index, defaultImageView, defaultSampler);
            }
            freeIndices.push_back(index);
            tableFullLogged = false;
        });
    }

    uint32_t BindlessTextureManager::getTextureIndex(const std::string& path) const
    {
        std::lock_guard lock(textureMutex);

        auto it = texturePathToIndex.find(path);
        if (it != texturePathToIndex.end()) {
            return it->second;
        }
        return INVALID_TEXTURE_INDEX;
    }

    void BindlessTextureManager::updateDescriptor(uint32_t index, vk::ImageView imageView, vk::Sampler sampler)
    {
        vk::Device vkDevice = device.getLogicalDevice();

        vk::DescriptorImageInfo imageInfo{};
        imageInfo.imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
        imageInfo.imageView = imageView;
        imageInfo.sampler = sampler;

        vk::WriteDescriptorSet descriptorWrite{};
        descriptorWrite.dstSet = descriptorSet;
        descriptorWrite.dstBinding = 0;
        descriptorWrite.dstArrayElement = index;
        descriptorWrite.descriptorType = vk::DescriptorType::eCombinedImageSampler;
        descriptorWrite.descriptorCount = 1;
        descriptorWrite.pImageInfo = &imageInfo;

        vkDevice.updateDescriptorSets(1, &descriptorWrite, 0, nullptr);
    }

}
