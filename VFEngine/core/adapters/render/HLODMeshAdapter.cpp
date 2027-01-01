#include "HLODMeshAdapter.hpp"
#include "HLODMeshView.hpp"
#include "../../controllers/OffScreen.hpp"

namespace core::adapters
{
    bool HLODMeshAdapter::registerHLODMesh(const std::string& meshKey, const ::world::HLODFileData& data)
    {
        if (!offScreen)
            return false;

        const auto mesh = viewHLODMesh(meshKey, data);
        return mesh && offScreen->registerHLODMesh(*mesh);
    }

    void HLODMeshAdapter::releaseHLODMesh(const std::string& meshKey)
    {
        if (offScreen)
        {
            offScreen->releaseHLODMesh(meshKey);
        }
    }
}
