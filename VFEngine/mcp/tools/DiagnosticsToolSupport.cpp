#include "DiagnosticsToolSupport.hpp"
#include "SettingsTable.hpp"
#include "../protocol/ArgReader.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace mcp::tools::diagnostics
{
    namespace
    {
        // The upper limit depends on the monitor, so SetMainWindowCommand checks it.
        uint32_t requireSize(const ArgReader& reader, const char* name, uint32_t minimum)
        {
            const int64_t value = reader.requireInt(name);
            if (value < static_cast<int64_t>(minimum))
            {
                throw ArgError(std::string("argument '") + name + "' must be at least " + std::to_string(minimum) +
                               " (got " + std::to_string(value) + ")");
            }
            constexpr int64_t largest = (std::numeric_limits<uint32_t>::max)();
            return static_cast<uint32_t>((std::min)(value, largest));
        }

        std::string sizeText(uint32_t width, uint32_t height)
        {
            return std::to_string(width) + "x" + std::to_string(height);
        }
    }

    events::application::SetMainWindowCommand parseWindowChange(const nlohmann::json& args)
    {
        const ArgReader reader(args);
        const bool hasWidth = reader.has("width");
        const bool hasHeight = reader.has("height");
        const bool hasMaximized = reader.has("maximized");
        if (hasWidth != hasHeight || hasWidth == hasMaximized)
        {
            throw ArgError("pass either width and height, or maximized");
        }

        events::application::SetMainWindowCommand command;
        if (hasMaximized)
        {
            command.maximized = reader.requireBool("maximized");
        }
        else
        {
            const uint32_t width = requireSize(reader, "width", services::minMainWindowWidth);
            const uint32_t height = requireSize(reader, "height", services::minMainWindowHeight);
            command.size = std::pair{width, height};
        }
        return command;
    }

    nlohmann::json windowToJson(const WindowSnapshot& snapshot)
    {
        const services::MainWindowState& window = snapshot.window;
        nlohmann::json viewport = nullptr;
        if (snapshot.viewport.has_value())
        {
            viewport = {
                {"displayWidth", snapshot.viewport->displayWidth},
                {"displayHeight", snapshot.viewport->displayHeight},
                {"renderWidth", snapshot.viewport->renderWidth},
                {"renderHeight", snapshot.viewport->renderHeight}
            };
        }
        return {
            {"width", window.width},
            {"height", window.height},
            {"contentScale", env::floatJson(window.contentScale)},
            {"maximized", window.maximized},
            {"minimized", window.minimized},
            {"focused", window.focused},
            {"limits", {
                {"minWidth", window.minWidth},
                {"minHeight", window.minHeight},
                {"maxWidth", window.maxWidth},
                {"maxHeight", window.maxHeight}
            }},
            {"viewport", std::move(viewport)}
        };
    }

    bool viewportFollowsWindow(const WindowSnapshot& snapshot)
    {
        return snapshot.viewport.has_value() && snapshot.window.width != 0 && snapshot.window.height != 0 &&
            snapshot.viewport->displayWidth == snapshot.window.width &&
            snapshot.viewport->displayHeight == snapshot.window.height;
    }

    std::optional<std::string> refusalOf(const services::MainWindowChange& change)
    {
        using Status = services::MainWindowChange::Status;
        switch (change.status)
        {
        case Status::Minimized:
            return "the editor window is minimized; restore it first";
        case Status::OutOfRange:
            return "the size must be between " + sizeText(change.before.minWidth, change.before.minHeight) + " and " +
                sizeText(change.before.maxWidth, change.before.maxHeight) +
                " on this monitor (use maximized:true for the largest window)";
        case Status::Applied:
        case Status::Unchanged:
            break;
        }
        return std::nullopt;
    }

    std::string validationNote(const services::ValidationStatus& status)
    {
        if (!status.compiledIn)
        {
            return "Validation is compiled out of Release builds; use a Debug or Development editor.";
        }
        if (!status.active)
        {
            return "The validation layer is not installed or the debug messenger could not be created; see logs_read.";
        }
        return {};
    }

    nlohmann::json validationToJson(const services::ValidationStatus& status)
    {
        uint64_t total = 0;
        nlohmann::json suppressed = nlohmann::json::array();
        for (const services::SuppressedValidationRule& rule : status.suppressed)
        {
            if (rule.count == 0)
            {
                continue;
            }
            total += rule.count;
            suppressed.push_back({
                {"rule", rule.rule},
                {"kind", rule.kind},
                {"reason", rule.reason},
                {"count", rule.count},
                {"limitReached", rule.limitReached},
                {"sample", rule.sample}
            });
        }
        return {
            {"compiledIn", status.compiledIn},
            {"active", status.active},
            {"note", validationNote(status)},
            {"logged", {{"errors", status.loggedErrors}, {"warnings", status.loggedWarnings}}},
            {"suppressedTotal", total},
            {"logSuppressed", status.logSuppressed},
            {"suppressed", std::move(suppressed)}
        };
    }
}
