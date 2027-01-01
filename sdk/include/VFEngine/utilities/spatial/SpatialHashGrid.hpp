#pragma once

// Shared per-tile spatial hash used by both vegetation::VegetationSpatialGrid and
// foliage::FoliageSpatialGrid. Both bucket entries into integer cells (floor(position / cellSize))
// and answer radius / nearest-neighbour queries; they differ ONLY in the entry payload (billboard
// paletteEntryIndex vs foliage typeIndex), captured by the EntryT / PayloadT template parameters.
//
// EntryT must be an aggregate laid out as { uint32_t instanceIndex; glm::vec3 position; <payload>; }
// — entries are built by POSITIONAL aggregate init {index, position, payload}, so the payload field
// may be named differently (and be a different width) in each EntryT. queryRadius returns the caller's
// own EntryT, so existing call sites keep reading .typeIndex / .paletteEntryIndex unchanged.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <glm/glm.hpp>

namespace spatial
{
    template <typename EntryT, typename PayloadT>
    class SpatialHashGrid
    {
    protected:
        // True on the first entry within minDist for which pred(entry) is true. Payload-aware predicates
        // (e.g. layer avoidance) live in the derived class, which knows EntryT's payload field name.
        template <typename Pred>
        bool hasNeighborMatching(const glm::vec3& position, float minDist, Pred pred) const
        {
            return visitNear(position, minDist, pred);
        }

    public:
        void setCellSize(float size)
        {
            cellSize = std::max(size, 0.1f);
            if (!entries.empty())
                rebucket(buckets.size());
        }

        void clear()
        {
            entries.clear();
            nextInBucket.clear();
            std::ranges::fill(buckets, NONE);
        }

        // Before a fill whose size is known.
        void reserve(size_t count)
        {
            entries.reserve(count);
            nextInBucket.reserve(count);
            if (count > buckets.size())
                rebucket(std::bit_ceil(count));
        }

        void insert(uint32_t index, const glm::vec3& position, PayloadT payload = PayloadT{})
        {
            if (entries.size() >= buckets.size())
                rebucket(std::max<size_t>(64, 2 * buckets.size()));

            entries.push_back(EntryT{index, position, payload});
            nextInBucket.push_back(NONE);
            link(static_cast<uint32_t>(entries.size() - 1));
        }

        // In no particular order.
        std::vector<EntryT> queryRadius(const glm::vec3& center, float radius) const
        {
            std::vector<EntryT> result;
            visitNear(center, radius, [&result](const EntryT& entry)
            {
                result.push_back(entry);
                return false;
            });
            return result;
        }

        bool hasNeighborWithin(const glm::vec3& position, float minDist) const
        {
            return hasNeighborMatching(position, minDist, [](const EntryT&) { return true; });
        }

        // Count neighbours within radius (for density-target painting).
        uint32_t countWithin(const glm::vec3& position, float radius) const
        {
            uint32_t count = 0;
            visitNear(position, radius, [&count](const EntryT&)
            {
                ++count;
                return false;
            });
            return count;
        }

    private:
        static constexpr uint32_t NONE = 0xFFFFFFFFu;

        float cellSize = 1.0f;
        // One array for all entries. Each bucket is a chain through it, so a fill allocates only a few times. With a
        // vector per cell the first dab of a brush stroke took 69 ms beside 80000 plants.
        std::vector<EntryT> entries;
        std::vector<uint32_t> nextInBucket; // per entry: the one before it in the same bucket, or NONE
        std::vector<uint32_t> buckets;      // the newest entry of each bucket, or NONE; the size is a power of two

        glm::ivec2 toCell(const glm::vec3& pos) const
        {
            return {static_cast<int>(std::floor(pos.x / cellSize)),
                    static_cast<int>(std::floor(pos.z / cellSize))};
        }


        size_t bucketIndex(const glm::ivec2& cell) const
        {
            uint32_t hash = static_cast<uint32_t>(cell.x) * 73856093u ^ static_cast<uint32_t>(cell.y) * 19349663u;
            hash ^= hash >> 16;
            return hash & (buckets.size() - 1);
        }

        void link(uint32_t entry)
        {
            uint32_t& newest = buckets[bucketIndex(toCell(entries[entry].position))];
            nextInBucket[entry] = newest;
            newest = entry;
        }

        void rebucket(size_t count)
        {
            buckets.assign(count, NONE);
            for (uint32_t entry = 0; entry < static_cast<uint32_t>(entries.size()); ++entry)
                link(entry);
        }

        // Calls stopAt(entry) for the entries within radius (XZ distance), until it returns true. Returns whether it did.
        template <typename F>
        bool visitNear(const glm::vec3& center, float radius, F&& stopAt) const
        {
            if (entries.empty() || radius < 0.0f)
                return false;

            const auto isNear = [&center, radiusSq = radius * radius](const EntryT& entry)
            {
                const float dx = entry.position.x - center.x;
                const float dz = entry.position.z - center.z;
                return dx * dx + dz * dz <= radiusSq;
            };

            const glm::ivec2 from = toCell(center - glm::vec3(radius));
            const glm::ivec2 to = toCell(center + glm::vec3(radius));
            const uint64_t cellCount = static_cast<uint64_t>(int64_t{to.x} - from.x + 1) *
                                       static_cast<uint64_t>(int64_t{to.y} - from.y + 1);
            if (cellCount > entries.size()) // a big circle over small cells
            {
                return std::ranges::any_of(entries, [&](const EntryT& entry) { return isNear(entry) && stopAt(entry); });
            }

            for (int z = from.y; z <= to.y; ++z)
            {
                for (int x = from.x; x <= to.x; ++x)
                {
                    const glm::ivec2 cell{x, z};
                    for (uint32_t i = buckets[bucketIndex(cell)]; i != NONE; i = nextInBucket[i])
                    {
                        const EntryT& entry = entries[i];
                        // Several cells can share a bucket.
                        if (isNear(entry) && toCell(entry.position) == cell && stopAt(entry))
                            return true;
                    }
                }
            }
            return false;
        }
    };
}
