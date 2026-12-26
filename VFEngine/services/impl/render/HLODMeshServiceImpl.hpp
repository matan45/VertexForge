#pragma once
#include "../../interfaces/render/IHLODMeshService.hpp"

namespace events
{
    class EventDispatcher;
}

namespace services
{
    class IHLODMeshProvider;

    class HLODMeshServiceImpl : public IHLODMeshService
    {
    private:
        IHLODMeshProvider* provider;

    public:
        explicit HLODMeshServiceImpl(IHLODMeshProvider* provider);
        ~HLODMeshServiceImpl() override;

        void registerEventHandlers() override;
    };
}
