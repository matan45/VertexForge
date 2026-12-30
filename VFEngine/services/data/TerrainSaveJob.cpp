#include "TerrainSaveJob.hpp"

#include "TerrainData.hpp"
#include "../events/EventDispatcher.hpp"
#include "../events/terrain/TerrainAuthoringEvents.hpp"
#include "../events/terrain/TerrainEvents.hpp"
#include "print/Log.hpp"
#include "threading/JobSystem.hpp"

#include <chrono>
#include <exception>
#include <filesystem>
#include <system_error>

namespace services
{
    namespace
    {
        void setLocked(bool locked)
        {
            events::terrain::SetTerrainSaveLockCommand command;
            command.locked = locked;
            events::EventDispatcher::instance().execute(command);
        }

        // An exception counts as a failure. It must not get past the unlocking.
        template <typename Step>
        bool succeeds(const char* failure, Step&& step)
        {
            try
            {
                return step();
            }
            catch (const std::exception& e)
            {
                vfLogError("{}: {}", failure, e.what());
            }
            catch (...)
            {
                vfLogError("{}: unknown error", failure);
            }
            return false;
        }

        // VK-1648. The worker parked what belongs to the main thread. It is applied before anybody else can change the
        // terrain.
        void finish()
        {
            succeeds("The result of the terrain save could not be applied", []
            {
                events::EventDispatcher::instance().execute(events::terrain::FlushTerrainSaveResultsCommand{});
                return true;
            });
            setLocked(false);
        }
    }

    bool TerrainSaveJob::start(EntityHandle terrain, const std::string& path)
    {
        auto& dispatcher = events::EventDispatcher::instance();
        if (isRunning() || dispatcher.query(events::terrainAuthoring::IsTerrainSaveLockedQuery{}))
        {
            vfLogWarning("The terrain was not saved, because another terrain save or load is running");
            return false;
        }

        setLocked(true);
        const bool started = succeeds("The preparation of the terrain save failed", [&]
        {
            // Incremental only into the terrain's own file. Another file has its tiles at other places, and the plants of
            // tiles that are not loaded would not come along.
            events::terrain::GetTerrainDataQuery terrainQuery;
            terrainQuery.entity = terrain;
            const auto data = dispatcher.query(terrainQuery);
            std::error_code ec;
            const bool incremental = data && std::filesystem::equivalent(path, data->savePath, ec);

            events::terrain::PrepareTerrainSaveCommand prepare;
            prepare.terrainEntity = terrain;
            prepare.incremental = incremental;
            if (!dispatcher.execute(prepare))
                return false; // writing it anyway could drop the tiles that are not loaded

            events::terrain::SaveTerrainCommand save;
            save.terrainEntity = terrain;
            save.path = path;
            save.incremental = incremental;
            written = threading::JobSystem::instance().submit(
                [save] { return events::EventDispatcher::instance().execute(save); }, threading::JobPriority::LOW);
            return true;
        });
        if (!started)
        {
            vfLogError("Nothing was saved to {}", path);
            finish();
        }
        return started;
    }

    std::optional<bool> TerrainSaveJob::poll()
    {
        if (!isRunning() || written.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return std::nullopt;

        const bool saved = succeeds("The terrain save ended with an error", [this] { return written.get(); });
        finish();
        return saved;
    }
}
