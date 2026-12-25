#pragma once

#include "../GPUDrivenTypes.hpp"
#include "../../../core/GraphicsConstants.hpp"
#include "rendertexture/RenderTextureTypes.hpp"
#include <vulkan/vulkan.hpp>
#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace render::gpudriven
{
    // The bindless slots mesh materials sample render textures through (VK-1418): one per image of a render texture.
    // A slot keeps its image until the texture is released. A render-texture pre-pass samples the slots of the frame
    // before it, and the next frame does not wait for that pre-pass, so repointing a slot could change it under the
    // GPU (VK-1899).
    class RenderTextureSlots
    {
    private:
        struct Slot
        {
            vk::ImageView view;
            uint32_t index = INVALID_TEXTURE_INDEX;
            std::string key;
        };

        struct Entry
        {
            std::vector<Slot> slots;
            uint32_t latest = INVALID_TEXTURE_INDEX;
        };

        struct ReleasedSlot
        {
            std::string key;
            uint64_t freeAt = 0;
        };

        std::unordered_map<rendertexture::RenderTextureId, Entry> entries;
        std::deque<ReleasedSlot> released; // oldest first
        uint64_t sceneUpdates = 0;
        uint64_t nextKey = 0;

        // Never the same key twice: a released slot keeps its key in the bindless table until it is freed.
        std::string newKey(rendertexture::RenderTextureId id)
        {
            return rendertexture::textureKey(id) + "#" + std::to_string(nextKey++);
        }

    public:
        // The texture shows `view` from now on. registerSlot(key) returns the slot of an image not seen before. With a
        // full table that is none, and the texture keeps the last image that has one.
        template <typename RegisterSlot>
        void show(rendertexture::RenderTextureId id, vk::ImageView view, const RegisterSlot& registerSlot)
        {
            Entry& entry = entries[id];
            auto slot = std::find_if(entry.slots.begin(), entry.slots.end(),
                                     [view](const Slot& known) { return known.view == view; });
            if (slot == entry.slots.end())
            {
                std::string key = newKey(id);
                const uint32_t index = registerSlot(key);
                slot = entry.slots.insert(slot, Slot{view, index, std::move(key)});
            }
            if (slot->index != INVALID_TEXTURE_INDEX) entry.latest = slot->index;
        }

        // The slot of the image the texture shows, or INVALID_TEXTURE_INDEX before its first one.
        uint32_t find(rendertexture::RenderTextureId id) const
        {
            const auto entry = entries.find(id);
            return entry != entries.end() ? entry->second.latest : INVALID_TEXTURE_INDEX;
        }

        // Only after a wait for the GPU. hideSlot(index) takes the image, which is gone, out of a slot. The slot stays
        // taken: the next pre-pass still draws the last object list, and that may name it.
        template <typename HideSlot>
        void release(rendertexture::RenderTextureId id, const HideSlot& hideSlot)
        {
            const auto entry = entries.find(id);
            if (entry == entries.end()) return;

            for (Slot& slot : entry->second.slots)
            {
                if (slot.index == INVALID_TEXTURE_INDEX) continue;
                hideSlot(slot.index);
                released.push_back({std::move(slot.key), sceneUpdates + ::core::MAX_FRAMES_IN_FLIGHT + 1});
            }
            entries.erase(entry);
        }

        // At the top of every scene update. The first one after a release replaces the object list, and the pre-pass
        // that drew the old one belongs to the same frame. MAX_FRAMES_IN_FLIGHT frames later that frame was waited for,
        // and freeSlot(key) gives the slot back.
        template <typename FreeSlot>
        void onSceneUpdate(const FreeSlot& freeSlot)
        {
            ++sceneUpdates;
            while (!released.empty() && released.front().freeAt <= sceneUpdates)
            {
                freeSlot(released.front().key);
                released.pop_front();
            }
        }

        // With the bindless table itself.
        void clear()
        {
            entries.clear();
            released.clear();
        }
    };
}
