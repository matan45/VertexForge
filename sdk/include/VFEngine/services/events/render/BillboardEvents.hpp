#pragma once

#include "../EventTypes.hpp"
#include "../../providers/render/IBillboardRenderProvider.hpp"

namespace events::render
{
    // World markers only; plain billboards and editor icons are not affected.
    struct SetBillboardRenderingEnabledCommand : ICommand<>
    {
        bool enabled = true;
        std::string_view getName() const override { return "SetBillboardRenderingEnabledCommand"; }
    };

    struct SetBillboardMaxDistanceCommand : ICommand<>
    {
        float distance = 500.0f;
        std::string_view getName() const override { return "SetBillboardMaxDistanceCommand"; }
    };

    struct GetBillboardStatsQuery : IQuery<services::BillboardRenderStats>
    {
        std::string_view getName() const override { return "GetBillboardStatsQuery"; }
    };

}
