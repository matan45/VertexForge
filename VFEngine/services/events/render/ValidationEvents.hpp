#pragma once
#include "../EventTypes.hpp"
#include "../../data/ValidationData.hpp"

// VK-1819: what the Vulkan validation layer reported, the messages the engine drops included. Editor only.
namespace events::render
{
    struct GetValidationStatusQuery : IQuery<services::ValidationStatus>
    {
        std::string_view getName() const override { return "GetValidationStatus"; }
    };

    // While on, the messages the engine drops are logged too. Session only. Returns the previous value.
    struct SetLogSuppressedValidationCommand : ICommand<bool>
    {
        bool enabled = false;

        std::string_view getName() const override { return "SetLogSuppressedValidation"; }
    };
}
