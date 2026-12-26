#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace services
{
    // VK-1819: one rule of the engine's validation filter and what it dropped.
    struct SuppressedValidationRule
    {
        std::string rule;   // the VUID or the message text it matches
        std::string kind;   // "vuid", "dlssGSemaphore" or "messageText"
        std::string reason; // why the engine drops it
        uint64_t count = 0;
        bool limitReached = false; // the layer stopped sending it: count is a minimum
        std::string sample;        // the first message dropped
    };

    struct ValidationStatus
    {
        bool compiledIn = false; // false in Release
        bool active = false;     // the layer reports to the engine
        uint64_t loggedErrors = 0;
        uint64_t loggedWarnings = 0;
        bool logSuppressed = false;
        std::vector<SuppressedValidationRule> suppressed; // every rule, also those that dropped nothing
    };
}
