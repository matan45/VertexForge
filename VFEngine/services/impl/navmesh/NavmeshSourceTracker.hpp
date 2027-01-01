#pragma once
#include <glm/glm.hpp>
#include <array>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace services
{
    struct NavmeshArea
    {
        glm::vec3 min{0.0f};
        glm::vec3 max{0.0f};
    };

    // What one off-mesh link, area volume or carving obstacle adds to the navmesh.
    struct NavmeshFootprint
    {
        NavmeshArea area;                // where it changes the navmesh, without the border of the tiles
        glm::vec3 position{0.0f};        // a change of these two counts when it is larger than `tolerance`
        std::array<glm::vec3, 3> axes{}; // how far and in which directions it reaches from there
        float tolerance = 0.0f;
        glm::vec3 authoredSize{0.0f};    // any change of these counts
        glm::vec3 authoredOffset{0.0f};
        float radius = 0.0f;
        uint32_t kind = 0;               // shape, type, area type, direction, flags
    };

    inline bool isSameFootprint(const NavmeshFootprint& baked, const NavmeshFootprint& now)
    {
        if (baked.kind != now.kind || baked.radius != now.radius || baked.authoredSize != now.authoredSize ||
            baked.authoredOffset != now.authoredOffset)
            return false;

        const auto isNear = [&](const glm::vec3& a, const glm::vec3& b)
        {
            return glm::distance(a, b) <= now.tolerance;
        };
        return isNear(baked.position, now.position) && isNear(baked.axes[0], now.axes[0]) &&
               isNear(baked.axes[1], now.axes[1]) && isNear(baked.axes[2], now.axes[2]);
    }

    // Remembers what the navmesh holds of each entity, and finds the areas that have to be built again (VK-1969).
    class NavmeshSourceTracker
    {
    public:
        // `now` is empty for an entity that adds nothing at the moment: it is switched off, or it does not carve.
        // `added`: an edit or gameplay brought it, so the navmesh lacks it. One that came with a loaded scene or sector is
        // in the navmesh already.
        void observe(uint64_t id, const std::optional<NavmeshFootprint>& now, bool added,
                     std::vector<NavmeshArea>& changed)
        {
            const auto [it, firstSeen] = entries.try_emplace(id, Entry{now, pass});
            Entry& entry = it->second;
            entry.pass = pass;

            // Inside the tolerance the entry keeps its first position, so slow steps add up.
            const bool same = entry.baked.has_value() == now.has_value() && (!now || isSameFootprint(*entry.baked, *now));
            if (same && !added)
                return;

            if (!firstSeen && entry.baked)
                changed.push_back(entry.baked->area);
            if (now)
                changed.push_back(now->area);
            entry.baked = now;
        }

        // After every entity was observed. `wasRemoved(id)` is asked for each one that is missing: true when it was taken
        // out of the scene, false when it only left the memory with its scene or sector.
        template <typename WasRemoved>
        void endPass(WasRemoved&& wasRemoved, std::vector<NavmeshArea>& changed)
        {
            std::erase_if(entries, [&](const auto& item)
            {
                const auto& [id, entry] = item;
                if (entry.pass == pass)
                    return false;
                if (entry.baked && wasRemoved(id))
                    changed.push_back(entry.baked->area);
                return true;
            });
            ++pass;
        }

        void clear() { entries.clear(); }

    private:
        struct Entry
        {
            std::optional<NavmeshFootprint> baked;
            uint64_t pass = 0;
        };

        std::unordered_map<uint64_t, Entry> entries;
        uint64_t pass = 1;
    };
}
