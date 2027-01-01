#include "ImportAnnouncer.hpp"

#include "events/EventDispatcher.hpp"
#include "events/project/ResourceEvents.hpp"
#include "print/Log.hpp"

#include <cstdint>
#include <exception>
#include <future>
#include <string_view>
#include <utility>

namespace mcp::tools
{
    void announceImportStarted(const ToolContext& context, std::vector<std::string> sourcePaths)
    {
        context.runOnMain([sourcePaths = std::move(sourcePaths)]() -> nlohmann::json
        {
            events::resource::ImportStartedNotification notification;
            notification.files = sourcePaths;
            events::EventDispatcher::instance().publish(notification);
            return nullptr;
        });
    }

    controllers::ImportProgressCallback importProgressPublisher()
    {
        return [](std::string_view currentFile, uint32_t, uint32_t, float fileProgress)
        {
            events::resource::ImportProgressNotification notification;
            notification.currentFile = std::string(currentFile);
            notification.progress = fileProgress;
            events::EventDispatcher::instance().publish(notification);
        };
    }

    AnnouncedImport announceImportCompleted(const ToolContext& context, const controllers::ImportResult& result,
                                            std::chrono::milliseconds patience)
    {
        AnnouncedImport announced;
        announced.results.reserve(result.fileResults.size());
        for (const controllers::ImportFileResult& fileResult : result.fileResults)
        {
            if (!fileResult.success && !fileResult.cancelled)
            {
                vfLogError("Import of {} failed: {}", fileResult.sourcePath, fileResult.errorMessage);
            }

            services::ImportResult res;
            res.sourcePath = fileResult.sourcePath;
            res.outputPath = fileResult.outputPath;
            // The importer types each output itself: a model's extracted clips are Animation, not Mesh.
            res.assetType = fileResult.assetType;
            res.success = fileResult.success;
            res.errorMessage = fileResult.errorMessage;
            announced.results.push_back(std::move(res));
        }

        // Posted, because runOnMain() takes a task back when the wait ends, and the files are written already.
        std::future<nlohmann::json> published = context.queue.post([completed = announced.results]() -> nlohmann::json
        {
            events::resource::ImportCompletedNotification notification;
            notification.results = completed;
            events::EventDispatcher::instance().publish(notification);
            return nullptr;
        });
        announced.notified = published.wait_for(patience) == std::future_status::ready;
        if (announced.notified)
        {
            try
            {
                published.get();
            }
            catch (const std::exception&)
            {
                announced.notified = false; // the editor closes
            }
        }
        return announced;
    }
}
