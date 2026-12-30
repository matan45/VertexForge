#pragma once

#include "CoreTools.hpp"

#include "controllers/Import.hpp"
#include "data/DTOs.hpp"

#include <chrono>
#include <string>
#include <vector>

// What a Worker tool tells the editor about its import, exactly as the editor's own imports do: the progress window
// opens (with its Cancel button), the content browser reloads its folder, and the asset database and the asset
// lifecycle register or reload what was written. Shared by assets_import and destruction_fracture_mesh (VK-1844).
// Called on the tool's own thread.
namespace mcp::tools
{
    // ImportStartedNotification, on the main thread. Throws when the main thread does not answer in time.
    void announceImportStarted(const ToolContext& context, std::vector<std::string> sourcePaths);

    // Publishes ImportProgressNotification from the importing thread, as the editor's import dialog does;
    // ImportProgressWindow's handler is thread-safe.
    controllers::ImportProgressCallback importProgressPublisher();

    struct AnnouncedImport
    {
        std::vector<services::ImportResult> results; // one per result of the import, in its order
        // False: the main thread was too busy for it so far. The announcement keeps its place in the queue and goes
        // out when its turn comes; only a server that stops drops it.
        bool notified = true;
    };

    // ImportCompletedNotification, on the main thread (VK-1892). Call it after every announceImportStarted, a failed
    // import included, or the progress window never closes. Logs each failed file for the Console, where the progress
    // window sends the user: Import.dll's own log does not reach it. Waits up to `patience` for the main thread and
    // never throws for a busy one.
    AnnouncedImport announceImportCompleted(const ToolContext& context, const controllers::ImportResult& result,
                                            std::chrono::milliseconds patience = std::chrono::milliseconds(10000));

    // The warning a reply carries when `notified` is false.
    inline constexpr const char* lateRefreshWarning =
        "the editor's main thread is busy: the asset browser and the scene take up the new files when it is free";
}
