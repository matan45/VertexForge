#pragma once

#include "../common/FrameReadback.hpp"
#include "../../core/VulkanMemoryManager.hpp"
#include <vulkan/vulkan.hpp>
#include <vector>
#include <cstdint>

namespace core
{
    class Device;
}

// ============================================================================
// Virtual Texturing (VK-1209) — GPU->CPU page-request feedback. A device-local
// bitmask buffer (one BIT per page-table entry, 32 entries per uint) that consuming
// FRAGMENT shaders atomicOr into at their sample point (UV + mip are known there),
// copied to a host-visible buffer and read back once that frame has finished. Like
// VSM's feedback (VSMFeedbackPipeline) without the compute generator — VSM
// reconstructs requests from depth in a compute pass; a texture VT gets exact
// requests inline for free.
//
// (VK-1480) The bitmap is bit-packed at 32 entries per uint — the buffers are sized
// vtFeedbackWordCount(totalEntries) words, and readback() returns those words. A
// page request is idempotent, so a shared bit loses nothing while shrinking the
// every-frame fill/copy/readback/scan ~32x. The staging buffer prefers HOST_CACHED
// memory so the render-thread memcpy reads at cached (not uncached write-combined)
// speed. The GLSL write site lives in vt_sampling.glsl::vtWriteFeedback and the CPU
// mirror of the packing lives in VTFeedbackWords.hpp — keep them in lockstep.
// ============================================================================

namespace render::vt
{
    class VTFeedbackReadback
    {
    public:
        explicit VTFeedbackReadback(core::Device& device);
        ~VTFeedbackReadback();

        VTFeedbackReadback(const VTFeedbackReadback&) = delete;
        VTFeedbackReadback& operator=(const VTFeedbackReadback&) = delete;

        void init(uint32_t totalEntries);
        void cleanup();

        // Record: zero the buffer, barrier transfer-write -> fragment read/write.
        void clear(vk::CommandBuffer cmd);
        // Record: barrier fragment-write -> transfer-read, copy device buffer to staging.
        void copyToStaging(vk::CommandBuffer cmd);
        // Reads the bitmask WORDS of the newest finished copy; size == getWordCount(), one
        // bit per page-table entry, 32 entries per uint. Empty when no copy is waiting. Call it
        // once per frame, before copyToStaging. Decode
        // set bits with vt::vtForEachSetEntry (VTFeedbackWords.hpp). Returns a reference to a
        // reused member buffer (finding #14 — avoids a per-frame ~128-175 KB heap alloc on the
        // render thread); valid until the next readback() call. Both callers consume it immediately.
        [[nodiscard]] const std::vector<uint32_t>& readback();

        [[nodiscard]] vk::Buffer getBuffer() const { return feedbackBuffer; }
        [[nodiscard]] uint32_t getTotalEntries() const { return totalEntries; }
        // Number of packed uint words backing the bitmap (== vtFeedbackWordCount(totalEntries)).
        [[nodiscard]] uint32_t getWordCount() const { return wordCount; }
        [[nodiscard]] bool isInitialized() const { return initialized; }

    private:
        void createBuffers();

        core::Device& device;

        vk::Buffer feedbackBuffer;
        core::VulkanAllocation feedbackAllocation;

        common::FrameReadback staging;

        uint32_t totalEntries = 0;
        uint32_t wordCount = 0;
        bool initialized = false;

        // Reused across frames so readback() fills in place instead of heap-allocating each call.
        std::vector<uint32_t> resultsBuffer;
    };
}
