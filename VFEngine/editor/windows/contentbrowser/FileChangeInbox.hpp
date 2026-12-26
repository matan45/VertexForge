#pragma once
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>

namespace windows
{
    // VK-1892: what the file notifications ask of the content browser. File operations publish them from a
    // JobSystem worker while draw() walks the asset list and the thumbnails, so the handlers only note the
    // change here and draw() applies it: one folder reload per frame, however many files changed.
    class FileChangeInbox
    {
    public:
        struct Changes
        {
            bool reload = false;
            bool clearSelection = false;
            bool allThumbnails = false;
            std::unordered_set<std::string> thumbnails; // files whose thumbnail is out of date
        };

        void folderChanged()
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.reload = true;
        }

        void fileSaved(const std::string& path)
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.reload = true;
            pending.thumbnails.insert(path);
        }

        // Moved or deleted.
        void fileGone(const std::string& path)
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.reload = true;
            pending.clearSelection = true;
            pending.thumbnails.insert(path);
        }

        void batchCompleted()
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.reload = true;
            pending.clearSelection = true;
            pending.allThumbnails = true;
        }

        Changes take()
        {
            std::lock_guard<std::mutex> lock(mutex);
            return std::exchange(pending, Changes{});
        }

    private:
        std::mutex mutex;
        Changes pending;
    };
}
