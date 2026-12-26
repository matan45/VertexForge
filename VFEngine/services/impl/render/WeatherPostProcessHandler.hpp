#pragma once
#include "../../events/EventDispatcher.hpp"
#include "../../events/render/PostProcessEvents.hpp"
#include "../../providers/render/IPostProcessProvider.hpp"

namespace services
{
    // VK-1804: the ApplyWeatherPostProcessCommand handler, shared by EditorRenderServiceImpl and
    // RuntimeRenderServiceImpl so that the Runtime cannot be forgotten. The Weather service runs in
    // both, and without a handler its per-frame write would throw (weather swallows it) and the fog
    // and rain droplets would silently stop following the weather.
    //
    // The provider pointer is captured by value: both services get it in their constructor and never
    // replace it. A null provider is tolerated, like the other post-process handlers.
    // The handler is intentionally never unregistered, like the other post-process handlers of the
    // render services: it stays in the dispatcher and holds only the provider, never the service.
    inline void registerWeatherPostProcessHandler(::events::EventDispatcher& dispatcher,
                                                  IPostProcessProvider* provider)
    {
        dispatcher.registerCommandHandler<::events::postprocess::ApplyWeatherPostProcessCommand>(
            [provider](const ::events::postprocess::ApplyWeatherPostProcessCommand& cmd)
            {
                if (provider)
                {
                    provider->applyWeatherPostProcess(cmd.state);
                }
            });
    }
}
