#pragma once

#include "TextureResidencyPlan.hpp"
#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

// Which mips a view besides the main one asks for (VK-1962). Pure, so test_texture_residency covers it without a GPU.
namespace render::gpudriven
{
    // The focal length in pixels that FULL_DETAIL_DISTANCE is meant for: 1080 pixels high, 90 degrees.
    inline constexpr float REFERENCE_FOCAL_PIXELS = 540.0f;

    // The main view asks with the plain distance.
    struct TextureView
    {
        glm::vec3 position{0.0f};
        float detailScale = 1.0f; // times the distance: above 1 for a small or wide view, below 1 for a zoomed one
        uint32_t cullingMask = 0xFFFFFFFFu;
        bool orthographic = false; // every object is equally large, however far it is
    };

    inline TextureView textureView(const glm::mat4& projection, const glm::vec3& position, uint32_t heightPixels,
                                   uint32_t cullingMask)
    {
        // Pixels per metre at one metre, or for an orthographic view at every distance.
        const float focalPixels = static_cast<float>(heightPixels) * std::abs(projection[1][1]) / 2.0f;
        return {position, REFERENCE_FOCAL_PIXELS / std::max(focalPixels, 0.001f), cullingMask,
                projection[3][3] == 1.0f};
    }

    inline bool drawsLayer(const TextureView& view, uint32_t renderLayer)
    {
        return ((view.cullingMask >> (renderLayer & 31u)) & 1u) != 0;
    }

    // The distance at which the main view needs the same mips.
    inline float detailDistance(const TextureView& view, float distance)
    {
        return view.orthographic ? view.detailScale : distance * view.detailScale;
    }

    // nearestDistance over the main camera and the other views that draw the layer.
    template <typename Instances>
    float nearestDetailDistance(const glm::mat4& modelMatrix, const Instances& instances, uint32_t renderLayer,
                                const glm::vec3& camera, std::span<const TextureView> otherViews)
    {
        float distance = nearestDistance(modelMatrix, instances, camera);
        for (const TextureView& view : otherViews)
        {
            if (distance < FULL_DETAIL_DISTANCE) break; // all mips already
            if (!drawsLayer(view, renderLayer)) continue;
            const float metres = view.orthographic
                ? 0.0f
                : nearestDistance(modelMatrix, instances, view.position, FULL_DETAIL_DISTANCE / view.detailScale);
            distance = std::min(distance, detailDistance(view, metres));
        }
        return distance;
    }
}
