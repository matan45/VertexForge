#pragma once

#include "StreamableTexture.hpp"
#include "SceneUpdateDelay.hpp"
#include "../GPUDrivenTypes.hpp"
#include "../../../core/RetryTable.hpp"
#include "../../../core/TextureKey.hpp"
#include "resource/Types.hpp"
#include "resource/TextureStreamHandle.hpp"
#include "memory/VramAssetSnapshot.hpp"
#include <vulkan/vulkan.hpp>
#include <chrono>
#include <future>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace core
{
    class Device;
    class DeferredDeletionQueue;
    class TextureFileMatch;
}

namespace render::gpudriven
{
    class BindlessTextureManager;

    enum class TextureResidency
    {
        TailOnly, // the mips up to 128 px, as the fallback of an SVT-paged texture (VK-1480)
        Full,     // streams by distance, within the budget
        Pinned    // every mip, read at once and never evicted: terrain layers are baked into RVT pages
    };

    struct TextureStreamConfig
    {
        uint64_t vramBudgetBytes = 1024ull * 1024 * 1024; // when Pinned ones take more than half, all may take more
        uint64_t maxBytesPerFrame = 8 * 1024 * 1024;
        uint32_t maxUploadsPerFrame = 16;
        uint32_t maxReadsInFlight = 8; // read, or read and waiting for their upload
    };

    struct TextureStreamStats
    {
        uint32_t totalRegistered = 0;
        uint32_t fullyLoaded = 0;
        uint32_t partiallyLoaded = 0;
        uint32_t pendingReads = 0;
        uint32_t pendingUploads = 0;
        uint32_t uploadsThisFrame = 0;
        size_t bytesUploadedThisFrame = 0;
        size_t vramUsedBytes = 0;
        size_t vramBudgetBytes = 0;
        uint32_t evictionsThisFrame = 0;
        uint32_t tailOnlyCount = 0;        // VK-1480: textures kept as tiny SVT fallbacks
        size_t tailOnlyBytesSaved = 0;     // VK-1480: full-pyramid bytes NOT held for tail-only textures
    };

    // The .vfImage textures of the scene's bindless table (VK-1923, VK-1926, VK-1927). An image holds only its resident
    // mips, and planResidency alone decides which those are. A texture keeps its slot for as long as it is registered:
    // a streaming step gives the slot another image, right after a wait for the graphics queue. Main thread with the
    // render thread idle, or the render thread.
    class TextureStreamManager
    {
    private:
        using TimePoint = std::chrono::steady_clock::time_point;

        // An empty result is a failed read. The key stays out of the future: it has no default constructor.
        struct PendingRead
        {
            core::TextureKey key;
            uint64_t serial = 0;
            uint32_t firstMip = 0;
            std::future<std::vector<resource::MipLevelData>> mips;
        };

        struct MipRead
        {
            core::TextureKey key;
            uint64_t serial = 0;
            uint32_t firstMip = 0;
            std::vector<resource::MipLevelData> mips;
        };

        // texture's image starts at firstMip afterwards. newMips are the levels that are not resident yet, so none when
        // the image only gets smaller.
        struct ImageStep
        {
            const core::TextureKey* key = nullptr;
            StreamableTexture* texture = nullptr;
            uint32_t firstMip = 0;
            std::vector<resource::MipLevelData> newMips;
        };

        core::Device& device;
        BindlessTextureManager& bindlessTextures;
        core::DeferredDeletionQueue* deletionQueue = nullptr;

        TextureStreamConfig config;
        TextureStreamStats stats;

        std::unordered_map<core::TextureKey, StreamableTexture> textures;
        core::RetryTable<core::TextureKey> retries;      // the file could not be read
        core::RetryTable<core::TextureKey> failedImages; // a step of applyPlan found no memory
        SceneUpdateDelay<StreamImage> releasedImages; // as long as their slots are held back

        std::vector<PendingRead> pendingReads;
        std::vector<MipRead> completedReads; // waiting for their upload

        vk::Buffer stagingBuffer;
        core::VulkanAllocation stagingAllocation;
        void* stagingMapped = nullptr;
        size_t stagingBufferSize = 0;

        vk::CommandPool commandPool;
        vk::Sampler sampler; // one for all: an image starts at its first resident mip, so no clamp is needed

        uint64_t updateCount = 0;
        uint64_t lastSerial = 0;
        bool pinnedOverHalf = false; // of the budget, and logged

    public:
        TextureStreamManager(core::Device& device, BindlessTextureManager& bindlessMgr);
        ~TextureStreamManager();

        TextureStreamManager(const TextureStreamManager&) = delete;
        TextureStreamManager& operator=(const TextureStreamManager&) = delete;

        void init();
        void cleanup();

        void setDeletionQueue(core::DeferredDeletionQueue* queue) { deletionQueue = queue; }

        // The slot of the texture, or INVALID_TEXTURE_INDEX. A higher residency than before is honoured, a lower one is
        // ignored. A file that failed is not opened again before its retry time, so this may be asked every frame.
        uint32_t registerTexture(const core::TextureKey& key, TextureResidency residency = TextureResidency::Full);

        // Frames in flight may still sample it: the slot and the image go back some scene updates later. False when it
        // was not registered.
        bool releaseTexture(const core::TextureKey& key);

        // VK-1900: the file was rewritten. Builds the image again from it, with the same residency on the SAME slot. A
        // file that cannot be read changes nothing on screen, and update() tries it again.
        bool reloadTexture(const core::TextureKey& key);

        // Every Pinned texture streams by distance from now on.
        void unpinAll();

        // Somebody draws the texture at this distance. Counts until the end of the next update().
        void reportUse(const core::TextureKey& key, float distance);

        // Once per scene update, after the reports. True when the image of a pinned texture changed, so whatever was
        // baked from it is old.
        bool update();

        uint32_t getTextureIndex(const core::TextureKey& key) const;
        bool isRegistered(const core::TextureKey& key) const;
        bool isPinned(const core::TextureKey& key) const;

        // The registered keys of the file, in both colour spaces: materials spell one file in more than one way.
        std::vector<core::TextureKey> keysOf(const core::TextureFileMatch& file) const;
        // Also a file that could not be loaded.
        bool usesTexture(const std::string& path) const;
        // The file may be readable now.
        void forgetFailed(const std::string& path);

        const TextureStreamStats& getStats() const { return stats; }

        // VK-1539 memory profiler: one row per file with the bytes of its resident mips, both colour spaces together,
        // and in texTotal their sum of the last update (what the Culling Stats window shows). Walks textures, so only
        // on the render thread.
        void appendVramRows(std::vector<memory::VramAssetRow>& out, uint64_t& texTotal) const;

    private:
        void createStagingBuffer(size_t size);
        void createSampler();

        // Opens the file and builds an image with the mips from firstMip, or the floor when that is finer. False, and
        // no image, when it cannot be read.
        bool loadTexture(const core::TextureKey& key, uint32_t firstMip, StreamableTexture& out);
        // Reads the mips that texture lacks, here and now.
        bool loadAllMips(const core::TextureKey& key, StreamableTexture& texture);
        // Each mip has the size that the handle's header says. May throw.
        static bool readMips(resource::TextureStreamHandle& handle, uint32_t firstMip, uint32_t lastMip,
                             std::vector<resource::MipLevelData>& mips);

        // The only function that makes images: one submit and one wait for all steps. False when it failed, and then no
        // texture changed.
        bool buildImages(std::span<const ImageStep> steps);
        StreamImage createImage(const StreamableTexture& texture, uint32_t firstMip);
        // The copies of one step. stagingOffset moves on.
        void recordStep(vk::CommandBuffer cmd, const ImageStep& step, vk::Image target, size_t& stagingOffset);
        void destroyImage(StreamImage& image);
        // Frees the image once no frame in flight uses it.
        void retireImage(StreamImage& image);

        // The steps of update(), in this order.
        void collectReads(TimePoint now);
        bool reopenFiles(TimePoint now);
        void planMips();
        bool applyPlan(TimePoint now);
        void startReads(TimePoint now);
        void updateStats();
    };
}
