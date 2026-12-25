#include "HLODMeshServiceImpl.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/render/HLODMeshEvents.hpp"
#include "../../providers/render/IHLODMeshProvider.hpp"

namespace services
{
    HLODMeshServiceImpl::HLODMeshServiceImpl(IHLODMeshProvider* provider)
        : provider(provider)
    {
    }

    HLODMeshServiceImpl::~HLODMeshServiceImpl() = default;

    void HLODMeshServiceImpl::registerEventHandlers()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        // VK-1594: cmd.data is borrowed for the duration of this synchronous dispatch only.
        dispatcher.registerCommandHandler<events::render::hlodmesh::RegisterHLODMeshCommand>(
            [this](const events::render::hlodmesh::RegisterHLODMeshCommand& cmd) -> bool
            {
                if (!cmd.data || cmd.meshKey.empty())
                    return false;
                return provider->registerHLODMesh(cmd.meshKey, *cmd.data);
            }
        );

        dispatcher.registerCommandHandler<events::render::hlodmesh::ReleaseHLODMeshCommand>(
            [this](const events::render::hlodmesh::ReleaseHLODMeshCommand& cmd)
            {
                provider->releaseHLODMesh(cmd.meshKey);
            }
        );
    }
}
