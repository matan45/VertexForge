#pragma once
#include "imguiHandler/ImguiWindow.hpp"
#include "print/Log.hpp"
#include "imgui.h"
#include <unordered_set>
#include <vector>

namespace windows
{
    enum class LogFilter : int
    {
        All = 0,
        Trace = 1,
        Debug = 2,
        Info = 3,
        Warning = 4,
        Error = 5
    };

    class ConsoleLog : public controllers::imguiHandler::ImguiWindow
    {
    private:
        LogFilter currentFilter = LogFilter::All;

        std::unordered_set<uint64_t> selectedEntries;
        int64_t lastClickedIndex = -1;
        int64_t anchorIndex = -1;

        std::vector<util::LogEntry> cachedBuffer;
        std::vector<const util::LogEntry*> filteredView;
        size_t lastBufferSize = 0;
        // VK-1722: the shared buffer trims its oldest entries at a cap, so its size alone can stay the
        // same while its content moves on; the newest sequence number tells.
        uint64_t lastNewestSeq = 0;
        bool hasLastNewestSeq = false;
        // VK-1722: Clear hides entries below this sequence number in this window only. The shared
        // buffer is also what MCP logs_read serves, so it is never erased here.
        uint64_t clearedBelowSeq = 0;
        LogFilter lastFilter = LogFilter::All;

    public:
        explicit ConsoleLog() = default;
        ~ConsoleLog() override = default;

        void draw() override;

    private:
        void drawToolbar();
        void drawLogEntries();
        void drawContextMenu();

        void handleSelection(size_t clickedIndex, bool ctrlHeld, bool shiftHeld);
        void selectRange(size_t from, size_t to);
        void copySelectedToClipboard();

        void rebuildFilteredView(const std::vector<util::LogEntry>& buffer);
        bool passesFilter(const util::LogEntry& entry) const;

        ImVec4 getColorForLevel(util::LogLevel level) const;
    };
}
