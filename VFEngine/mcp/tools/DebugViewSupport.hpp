#pragma once

#include "events/EventDispatcher.hpp"

#include <nlohmann/json.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

// VK-1815: the debug views a person switches in the Debug menu, on the viewport toolbar, in the Render window and in
// the World Sectors window. One table drives debug_view_get, debug_view_set and their test. Every view is session
// state of the editor: not saved, not undoable.
namespace mcp::tools::debugview
{
    struct ViewDesc
    {
        std::string_view key;
        std::string_view help; // the property's description in the schema of debug_view_set
        // true: Play mode keeps the flag but draws nothing for it until Stop. Only set where the renderer was read.
        bool editOnly;
        // Main thread only. Both throw what the dispatcher throws (no handler, or the handler's own error).
        bool (*read)(events::EventDispatcher& dispatcher);
        void (*write)(events::EventDispatcher& dispatcher, bool value);
    };

    // In the order of the writes.
    std::span<const ViewDesc> views();

    // nullptr for a key that is no view.
    const ViewDesc* findView(std::string_view key);

    struct Request
    {
        const ViewDesc* view;
        bool value;
    };

    // The views `args` names, in table order. Throws ArgError when args is not an object, names a key that is no
    // view, holds a value that is no boolean, or names no view at all. It reads and writes nothing, so a refused
    // call changes nothing.
    std::vector<Request> parseRequests(const nlohmann::json& args, std::string_view toolName);

    // {key: bool} of every view. Main thread only.
    nlohmann::json readAll(events::EventDispatcher& dispatcher);

    struct Outcome
    {
        std::vector<std::string> changed;
        std::vector<std::string> unchanged;
        // Set when a write threw. The views written before it were then written back, the last one first.
        std::string failedKey;
        std::string failure;
        // The views that could not be written back, each with its reason; empty when the roll back was complete.
        std::vector<std::string> notRestored;

        bool failed() const { return !failedKey.empty(); }
    };

    // Reads every requested view first, then writes the ones whose value differs, in table order. A view that already
    // holds the value is NOT written: SetShowOverdrawCommand stores the view mode it replaces, so a second `true`
    // would store the overdraw mode itself, and a `false` while it is off would reset the user's view mode.
    // Main thread only. Throws only what a read throws, before anything was written.
    Outcome apply(events::EventDispatcher& dispatcher, const std::vector<Request>& requests);

    // The keys of the views that Play mode does not draw.
    std::vector<std::string> keysNotDrawnInPlay();
}
