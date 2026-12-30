#include <doctest.h>

#include <core/QueueFamilies.hpp>

#include <cstdint>
#include <optional>
#include <vector>

// VK-1922: a GPU with one graphics queue runs async compute in a compute-only family. Which queues the engine takes, which
// families share a resource and which stages a barrier may name follow from the families alone.

namespace
{
    using core::QueueFamilyIndices;
    using core::QueueFamilyTraits;
    using Bit = vk::QueueFlagBits;
    using Stage = vk::PipelineStageFlagBits;
    using Stage2 = vk::PipelineStageFlagBits2;

    const vk::QueueFlags graphicsFlags = Bit::eGraphics | Bit::eCompute | Bit::eTransfer;
    const vk::QueueFlags computeFlags = Bit::eCompute | Bit::eTransfer;

    // An RTX 5070 Laptop as vulkaninfo lists it.
    const std::vector<QueueFamilyTraits> nvidia = {
        {graphicsFlags, 16, true},
        {Bit::eTransfer, 2, false},
        {computeFlags, 8, true},
        {Bit::eTransfer | Bit::eVideoDecodeKHR, 1, false},
        {Bit::eTransfer | Bit::eVideoEncodeKHR, 1, false},
        {Bit::eTransfer | Bit::eOpticalFlowNV, 1, false},
    };
    const std::vector<QueueFamilyTraits> oneGraphicsQueue = {
        {graphicsFlags, 1, true}, {computeFlags, 4, true}, {Bit::eTransfer, 2, true}};
    const std::vector<QueueFamilyTraits> onlyTransferPresents = {
        {graphicsFlags, 1, false}, {computeFlags, 4, false}, {Bit::eTransfer, 2, true}};
    const std::vector<QueueFamilyTraits> noTransferFamily = {{graphicsFlags, 1, true}, {computeFlags, 2, true}};
    const std::vector<QueueFamilyTraits> oneQueue = {{graphicsFlags, 1, true}};
    const std::vector<QueueFamilyTraits> twoGraphicsQueues = {{graphicsFlags, 2, true}};

    void checkFamilies(const QueueFamilyIndices& indices, uint32_t graphics, uint32_t transfer,
                       std::optional<uint32_t> async, std::optional<uint32_t> present)
    {
        CHECK((indices.graphicsAndComputeFamily == std::optional<uint32_t>(graphics)));
        CHECK((indices.transferFamily == std::optional<uint32_t>(transfer)));
        CHECK((indices.asyncComputeFamily == async));
        CHECK((indices.presentFamily == present));
    }

    QueueFamilyIndices indicesOf(uint32_t graphics, uint32_t transfer, std::optional<uint32_t> async)
    {
        QueueFamilyIndices indices;
        indices.graphicsAndComputeFamily = graphics;
        indices.transferFamily = transfer;
        indices.asyncComputeFamily = async;
        return indices;
    }
}

TEST_SUITE("QueueFamilies")
{
    TEST_CASE("VK-1922: a second graphics queue runs async compute, and nothing changes there")
    {
        const QueueFamilyIndices indices = core::selectQueueFamilies(nvidia, false);
        checkFamilies(indices, 0, 1, 0, 2);
        CHECK(indices.asyncComputeUsesSecondQueue);
        CHECK_FALSE(indices.hasDedicatedComputeFamily());
        CHECK(indices.hasDedicatedTransferQueue());
    }

    TEST_CASE("VK-1922: the developer switch takes the compute-only family, if there is one")
    {
        const QueueFamilyIndices forced = core::selectQueueFamilies(nvidia, true);
        checkFamilies(forced, 0, 1, 2, 0); // presenting on family 2 would hold up its own async work
        CHECK_FALSE(forced.asyncComputeUsesSecondQueue);
        CHECK(forced.hasDedicatedComputeFamily());

        const QueueFamilyIndices none = core::selectQueueFamilies(twoGraphicsQueues, true);
        checkFamilies(none, 0, 0, 0, 0);
        CHECK(none.asyncComputeUsesSecondQueue);
    }

    TEST_CASE("VK-1922: one graphics queue uses the compute-only family")
    {
        const QueueFamilyIndices indices = core::selectQueueFamilies(oneGraphicsQueue, false);
        checkFamilies(indices, 0, 2, 1, 0);
        CHECK_FALSE(indices.asyncComputeUsesSecondQueue);
        CHECK(indices.hasDedicatedComputeFamily());

        // The compute family can transfer too, but its queue already belongs to async compute.
        const QueueFamilyIndices shared = core::selectQueueFamilies(noTransferFamily, false);
        checkFamilies(shared, 0, 0, 1, 0);
        CHECK_FALSE(shared.hasDedicatedTransferQueue());
    }

    TEST_CASE("VK-1922: one queue does everything")
    {
        const QueueFamilyIndices indices = core::selectQueueFamilies(oneQueue, false);
        checkFamilies(indices, 0, 0, std::nullopt, 0);
        CHECK_FALSE(indices.hasAsyncComputeQueue());
    }

    TEST_CASE("VK-1922: presenting takes a family in use only when no other presents")
    {
        std::vector<QueueFamilyTraits> families = oneGraphicsQueue;
        families[0].presents = false;
        families[2].presents = false;
        checkFamilies(core::selectQueueFamilies(families, false), 0, 2, 1, 1);

        // Presenting locks the graphics mutex, so transfers leave that queue and use the graphics queue.
        const QueueFamilyIndices transferPresents = core::selectQueueFamilies(onlyTransferPresents, false);
        checkFamilies(transferPresents, 0, 0, 1, 2);
        CHECK_FALSE(transferPresents.hasDedicatedTransferQueue());

        for (QueueFamilyTraits& family : families) family.presents = false;
        const QueueFamilyIndices headless = core::selectQueueFamilies(families, false);
        checkFamilies(headless, 0, 2, 1, std::nullopt);
        CHECK(headless.isCompleteHeadless());
        CHECK_FALSE(headless.isComplete());

        CHECK_FALSE(core::selectQueueFamilies({}, false).isCompleteHeadless());
    }

    TEST_CASE("VK-1922: the transfer queue has a mutex of its own, so no other work may share it")
    {
        for (const auto* families : {&nvidia, &oneGraphicsQueue, &onlyTransferPresents, &noTransferFamily, &oneQueue,
                                     &twoGraphicsQueues})
        {
            for (const bool force : {false, true})
            {
                CAPTURE(families->size());
                CAPTURE(force);
                const QueueFamilyIndices indices = core::selectQueueFamilies(*families, force);
                REQUIRE(indices.isComplete());
                if (!indices.hasDedicatedTransferQueue()) continue;
                CHECK((indices.transferFamily != indices.asyncComputeFamily));
                CHECK((indices.transferFamily != indices.presentFamily));
            }
        }
    }

    TEST_CASE("VK-1922: a buffer is shared by every family that may use it, an image by graphics and async compute")
    {
        const core::QueueSharing single = core::bufferSharing(indicesOf(0, 0, 0));
        CHECK(single.count == 1);
        vk::BufferCreateInfo exclusive{};
        single.applyTo(exclusive);
        CHECK((exclusive.sharingMode == vk::SharingMode::eExclusive));
        CHECK(exclusive.queueFamilyIndexCount == 0);
        CHECK((exclusive.pQueueFamilyIndices == nullptr));

        const core::QueueSharing three = core::bufferSharing(indicesOf(0, 2, 1));
        vk::BufferCreateInfo buffer{};
        three.applyTo(buffer);
        CHECK((buffer.sharingMode == vk::SharingMode::eConcurrent));
        REQUIRE(buffer.queueFamilyIndexCount == 3);
        CHECK(buffer.pQueueFamilyIndices[0] == 0);
        CHECK(buffer.pQueueFamilyIndices[1] == 2);
        CHECK(buffer.pQueueFamilyIndices[2] == 1);

        // The second graphics queue is the same family.
        CHECK(core::bufferSharing(indicesOf(0, 1, 0)).count == 2);
        CHECK(core::asyncImageSharing(indicesOf(0, 1, 0)).count == 1);
        CHECK(core::asyncImageSharing(indicesOf(0, 1, std::nullopt)).count == 1);

        const core::QueueSharing two = core::asyncImageSharing(indicesOf(0, 2, 1));
        vk::ImageCreateInfo image{};
        two.applyTo(image);
        CHECK((image.sharingMode == vk::SharingMode::eConcurrent));
        REQUIRE(image.queueFamilyIndexCount == 2);
        CHECK(image.pQueueFamilyIndices[0] == 0);
        CHECK(image.pQueueFamilyIndices[1] == 1);
    }

    TEST_CASE("VK-1922: a barrier for a compute-only family names no graphics stage")
    {
        const vk::PipelineStageFlags stages = Stage::eComputeShader | Stage::eFragmentShader;
        const vk::PipelineStageFlags2 stages2 = Stage2::eComputeShader | Stage2::eFragmentShader;

        const QueueFamilyIndices sameFamily = indicesOf(0, 1, 0);
        CHECK((core::sharedStages(sameFamily, stages) == stages));
        CHECK((core::sharedStages(sameFamily, stages2) == stages2));
        CHECK((core::sharedStages(indicesOf(0, 0, std::nullopt), stages) == stages));

        const QueueFamilyIndices otherFamily = indicesOf(0, 2, 1);
        CHECK((core::sharedStages(otherFamily, stages) == vk::PipelineStageFlags{Stage::eAllCommands}));
        CHECK((core::sharedStages(otherFamily, stages2) == vk::PipelineStageFlags2{Stage2::eAllCommands}));
    }
}
