#pragma once

#include "resource/TextureStreamHandle.hpp"
#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

// Which mips of the streamed textures are resident (VK-1927). Pure, so test_texture_residency covers it without a GPU.
namespace render::gpudriven
{
    // Up to this distance a texture wants all its mips.
    inline constexpr float FULL_DETAIL_DISTANCE = 100.0f;

    // 0 below 100 m, 1 below 300 m, 2 below 700 m ...
    inline uint32_t desiredMip(float distance, uint32_t mipCount)
    {
        if (distance <= 0.0f || mipCount <= 1) return 0;
        const float mip = std::floor(std::log2(distance / FULL_DETAIL_DISTANCE + 1.0f));
        return std::min(static_cast<uint32_t>(mip), mipCount - 1);
    }

    // The distance of a draw. Instanced draws keep modelMatrix at identity, so theirs is the nearest instance's. Stops
    // at the first instance below `enough`: it wants all mips anyway.
    template <typename Instances>
    float nearestDistance(const glm::mat4& modelMatrix, const Instances& instances, const glm::vec3& camera,
                          float enough = FULL_DETAIL_DISTANCE)
    {
        if (instances.empty()) return glm::length(glm::vec3(modelMatrix[3]) - camera);

        float nearest = std::numeric_limits<float>::max();
        for (const auto& instance : instances)
        {
            nearest = std::min(nearest, glm::length(glm::vec3(instance.modelMatrix[3]) - camera));
            if (nearest < enough) break;
        }
        return nearest;
    }

    // From a point to an axis-aligned square, both on the ground. 0 inside.
    inline float distanceToSquare(const glm::vec2& point, const glm::vec2& squareMin, float size)
    {
        return glm::length(point - glm::clamp(point, squareMin, squareMin + glm::vec2(size)));
    }

    // [m] = the bytes of mip m and all coarser ones. One more entry than there are mips, and that is 0.
    inline std::vector<uint64_t> mipBytesFrom(const resource::TextureStreamHeader& header)
    {
        std::vector<uint64_t> bytesFrom(header.mipInfos.size() + 1, 0);
        for (size_t mip = header.mipInfos.size(); mip-- > 0;)
            bytesFrom[mip] = bytesFrom[mip + 1] + header.mipInfos[mip].dataSize;
        return bytesFrom;
    }

    struct ResidencyRequest
    {
        enum class Kind
        {
            Unused, // nobody draws it
            Used,
            Fixed   // always has desiredMip, whatever the budget says
        };

        Kind kind = Kind::Unused;
        const uint64_t* bytesFrom = nullptr; // mipBytesFrom of its file
        uint32_t floorMip = 0;               // the mips from here on never leave
        uint32_t residentMip = 0;
        uint32_t desiredMip = 0;
        uint64_t lastUsedUpdate = 0;
        uint64_t serial = 0;                 // breaks ties, so that the plan does not depend on hash order
    };

    // Does not depend on what is resident.
    inline uint64_t fixedBytes(std::span<const ResidencyRequest> textures)
    {
        uint64_t bytes = 0;
        for (const ResidencyRequest& texture : textures)
        {
            if (texture.kind == ResidencyRequest::Kind::Fixed) bytes += texture.bytesFrom[texture.desiredMip];
        }
        return bytes;
    }

    // The finest mip each texture may have, so that all together fit the budget. The Fixed ones cannot take more than
    // half of it from the others: a terrain with many layers would leave every mesh at its floor. A plan that was
    // carried out gives the same plan again, so nothing is read, dropped and read again.
    inline std::vector<uint32_t> planResidency(std::span<const ResidencyRequest> textures, uint64_t budgetBytes)
    {
        using enum ResidencyRequest::Kind;

        const uint64_t fixed = fixedBytes(textures);
        const uint64_t available = std::max(budgetBytes - std::min(fixed, budgetBytes), budgetBytes / 2);

        std::vector<uint32_t> target(textures.size());
        std::vector<size_t> unused;
        std::vector<size_t> used;
        uint64_t total = 0; // without the Fixed ones
        for (size_t i = 0; i < textures.size(); ++i)
        {
            const ResidencyRequest& texture = textures[i];
            switch (texture.kind)
            {
            case Fixed:
                target[i] = texture.desiredMip;
                continue;
            case Used:
                target[i] = std::min({texture.residentMip, texture.desiredMip, texture.floorMip});
                used.push_back(i);
                break;
            case Unused:
                target[i] = texture.residentMip;
                unused.push_back(i);
                break;
            }
            total += texture.bytesFrom[target[i]];
        }
        if (total <= available) return target;

        // False when the texture is that coarse already.
        const auto coarsen = [&](size_t i, uint32_t mip)
        {
            mip = std::min(mip, textures[i].floorMip);
            if (mip <= target[i]) return false;
            total -= textures[i].bytesFrom[target[i]] - textures[i].bytesFrom[mip];
            target[i] = mip;
            return true;
        };

        // 1. What nobody draws, the longest unused first.
        std::sort(unused.begin(), unused.end(), [&textures](size_t a, size_t b)
        {
            if (textures[a].lastUsedUpdate != textures[b].lastUsedUpdate)
                return textures[a].lastUsedUpdate < textures[b].lastUsedUpdate;
            return textures[a].serial < textures[b].serial;
        });
        for (const size_t i : unused)
        {
            if (total <= available) return target;
            coarsen(i, textures[i].floorMip);
        }

        // 2. What is finer than its distance needs, the farthest first.
        std::sort(used.begin(), used.end(), [&textures](size_t a, size_t b)
        {
            if (textures[a].desiredMip != textures[b].desiredMip) return textures[a].desiredMip > textures[b].desiredMip;
            return textures[a].serial < textures[b].serial;
        });
        for (const size_t i : used)
        {
            if (total <= available) return target;
            coarsen(i, textures[i].desiredMip);
        }

        // 3. Everybody one mip coarser, the farthest first, until it fits or only the floors are left.
        for (bool changed = true; changed;)
        {
            changed = false;
            for (const size_t i : used)
            {
                if (total <= available) return target;
                changed |= coarsen(i, target[i] + 1);
            }
        }
        return target;
    }

    // The first mip of one read that ends at the resident ones: as many levels as fit maxBytes, but at least one.
    // targetMip < residentMip.
    inline uint32_t nextReadMip(const uint64_t* bytesFrom, uint32_t residentMip, uint32_t targetMip, uint64_t maxBytes)
    {
        uint32_t first = residentMip - 1;
        while (first > targetMip && bytesFrom[first - 1] - bytesFrom[residentMip] <= maxBytes) --first;
        return first;
    }
}
