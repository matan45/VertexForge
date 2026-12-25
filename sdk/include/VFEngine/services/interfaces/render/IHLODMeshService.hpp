#pragma once

namespace services
{
    class IHLODMeshService
    {
    public:
        virtual ~IHLODMeshService() = default;
        virtual void registerEventHandlers() = 0;
    };
}
