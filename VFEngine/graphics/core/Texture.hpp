#pragma once
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>
#include "VulkanMemoryManager.hpp"

namespace resource
{
    struct HDRData;
    struct TextureData;
}

namespace core {
	class Device;
	class DeferredDeletionQueue;

	struct ImageData
	{
		uint32_t width;
		uint32_t height;
		uint32_t numbersOfChannels;
		uint32_t mipLevels = 1;
	};

	class Texture
	{
	private:
		Device& device;
		vk::UniqueCommandPool commandPool;

		vk::Image image;
		VulkanAllocation imageAllocation;
		vk::ImageView imageView;
		ImageData imageData;
		vk::Format requestedFormat = vk::Format::eR8G8B8A8Srgb;

		vk::Sampler sampler;

		vk::DescriptorSet descriptorSet;
		vk::UniqueDescriptorPool descriptorPool;

		// Per-mip level views and descriptors for preview
		std::vector<vk::ImageView> mipImageViews;
		std::vector<vk::Sampler> mipSamplers;
		std::vector<vk::DescriptorSet> mipDescriptorSets;

		bool isEditorTexture = false;

	public:
		explicit Texture(Device& device);
		~Texture();

		bool loadTextureFromFile(std::string_view filePath, vk::Format format = vk::Format::eR8G8B8A8Srgb, bool isEditor = true);
		void loadHDRFromFile(std::string_view filePath, bool isEditor = true);
		
		void loadHDRFromData(const resource::HDRData& hdrData, bool isEditor = false);
		bool loadTextureFromData(const resource::TextureData& textureData, vk::Format format = vk::Format::eR8G8B8A8Srgb, bool isEditor = true);
		
		const vk::DescriptorSet& getDescriptorSet() const { return descriptorSet; }
		const vk::ImageView& getImageView() const { return imageView; }
		const vk::Sampler& getSampler() const { return sampler; }
		const ImageData& getImageData() const { return imageData; }
		// The format the owner asked for, before the file's compression replaced it (see resolveTextureFormat).
		vk::Format getRequestedFormat() const { return requestedFormat; }
		const std::vector<vk::DescriptorSet>& getMipDescriptorSets() const { return mipDescriptorSets; }

		// Moves Vulkan handles into the DeferredDeletionQueue and nulls them.
		// After this call, the destructor becomes a no-op for GPU resources.
		void extractResources(DeferredDeletionQueue& queue);

	private:
		void createSampler(uint32_t mipLevels);
		void createMipSampler(vk::Sampler& outSampler, uint32_t mipLevel);
		void copyBufferToImage(vk::Buffer buffer, uint32_t width, uint32_t height, uint32_t mipLevel = 0);
		void createPerMipViews(vk::Format format);
	};
}


