#include "ValidationDiagnosticsAdapter.hpp"
#include "../../services/events/EventDispatcher.hpp"
#include "../../services/events/render/ValidationEvents.hpp"
#include "../../graphics/core/VulkanContext.hpp"

#include <cstddef>
#include <string>
#include <utility>

namespace core
{
    namespace
    {
        services::ValidationStatus validationStatus()
        {
            services::ValidationStatus status;
            const Device* device = VulkanContext::getDeviceRaw();
            if (device == nullptr)
            {
                return status;
            }

            ValidationReport report = device->validationReport();
            status.compiledIn = report.compiledIn;
            status.active = report.active;
            status.loggedErrors = report.messages.loggedErrors;
            status.loggedWarnings = report.messages.loggedWarnings;
            status.logSuppressed = report.messages.logSuppressed;

            status.suppressed.reserve(validationmessages::rules.size());
            for (std::size_t i = 0; i < validationmessages::rules.size(); ++i)
            {
                const validationmessages::Rule& rule = validationmessages::rules[i];
                validationmessages::RuleCount& counted = report.messages.suppressed[i];

                services::SuppressedValidationRule entry;
                entry.rule = std::string(rule.pattern);
                entry.kind = std::string(validationmessages::ruleKindName(rule.kind));
                entry.reason = std::string(rule.reason);
                entry.count = counted.count;
                entry.limitReached = counted.limitReached;
                entry.sample = std::move(counted.sample);
                status.suppressed.push_back(std::move(entry));
            }
            return status;
        }

        bool setLogSuppressed(bool enabled)
        {
            Device* device = VulkanContext::getDeviceRaw();
            return device != nullptr && device->setLogSuppressedValidation(enabled);
        }
    }

    ValidationDiagnosticsAdapter::~ValidationDiagnosticsAdapter()
    {
        cleanUp();
    }

    void ValidationDiagnosticsAdapter::init()
    {
        if (handlersRegistered)
        {
            return;
        }
        handlersRegistered = true;

        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.registerQueryHandler<events::render::GetValidationStatusQuery>(
            [](const events::render::GetValidationStatusQuery&) { return validationStatus(); });
        dispatcher.registerCommandHandler<events::render::SetLogSuppressedValidationCommand>(
            [](const events::render::SetLogSuppressedValidationCommand& cmd) { return setLogSuppressed(cmd.enabled); });
    }

    void ValidationDiagnosticsAdapter::cleanUp()
    {
        if (!handlersRegistered)
        {
            return;
        }
        handlersRegistered = false;

        auto& dispatcher = events::EventDispatcher::instance();
        dispatcher.unregisterQueryHandler<events::render::GetValidationStatusQuery>();
        dispatcher.unregisterCommandHandler<events::render::SetLogSuppressedValidationCommand>();
    }
}
