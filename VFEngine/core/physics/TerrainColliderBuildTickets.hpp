#pragma once

#include <cstdint>
#include <unordered_map>

// Which async terrain collider build of a tile is still wanted. Header-only and free of Jolt so the
// Tests project can pin it (test_terrain_collider_build_tickets.cpp).
namespace core::physics
{
    // VK-1745: every submit supersedes the tile's earlier builds. Cancelling used to erase the tile
    // from a key set, and the next submit put the same key back, so when the OLDER build finished
    // first it still found its key, installed its stale shape and consumed the key, and the newer
    // build was then thrown away. A ticket names one build; only the newest one can complete.
    class TerrainColliderBuildTickets
    {
    public:
        using TileKey = uint64_t;

        // A new build of this tile; any earlier one of the same tile stops counting.
        uint64_t issue(TileKey key)
        {
            const uint64_t ticket = ++lastTicket;
            liveTickets[key] = ticket;
            return ticket;
        }

        // No build of this tile is wanted any more (tile streamed out, collider removed).
        void cancel(TileKey key) { liveTickets.erase(key); }

        [[nodiscard]] bool isPending(TileKey key) const { return liveTickets.find(key) != liveTickets.end(); }

        // A build finished: true when it is still the tile's newest, and then the tile has no pending
        // build left. False for a superseded or cancelled build, whose result must be dropped.
        bool complete(TileKey key, uint64_t ticket)
        {
            auto it = liveTickets.find(key);
            if (it == liveTickets.end() || it->second != ticket)
                return false;
            liveTickets.erase(it);
            return true;
        }

        void clear() { liveTickets.clear(); }

    private:
        std::unordered_map<TileKey, uint64_t> liveTickets;
        uint64_t lastTicket = 0; // never reset: a ticket is never reused, not even after clear()
    };
}
