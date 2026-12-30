#pragma once

#include "EntityHandle.hpp"

#include <future>
#include <optional>
#include <string>

namespace services
{
    // The save of a terrain that an editor window starts: prepared on the main thread, written by a worker. The terrain
    // stays locked until a poll() finds the end, so the window polls in every frame, also in those that do not draw it.
    class TerrainSaveJob
    {
    private:
        std::future<bool> written;

    public:
        // False when another save or a load runs, or when the terrain cannot be prepared. Nothing is written then.
        bool start(EntityHandle terrain, const std::string& path);

        [[nodiscard]] bool isRunning() const { return written.valid(); }

        // Once after the end of the save: whether everything was written. Empty before and afterwards.
        std::optional<bool> poll();
    };
}
