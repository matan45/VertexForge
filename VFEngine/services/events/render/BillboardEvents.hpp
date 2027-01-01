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

    struct GetBillboardStatsQuery : IQuery<services::BillboardRenderStats>
    {
        std::string_view getName() const override { return "GetBillboardStatsQuery"; }
    };

}
