#pragma once
#include "../EventTypes.hpp"
#include "resource/ResourceLoadTypes.hpp"
#include <string_view>

namespace events::resource
{
	struct GetResourceSchedulerStatsQuery : IQuery<::resource::SchedulerStats>
	{
		std::string_view getName() const override { return "GetResourceSchedulerStats"; }
	};
}
