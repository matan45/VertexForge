#pragma once
#include "../../../services/providers/render/IHLODMeshProvider.hpp"

namespace controllers
{
    class OffScreen;
}

namespace core::adapters
{
    class HLODMeshAdapter : public services::IHLODMeshProvider
    {
    private:
        controllers::OffScreen* offScreen = nullptr;

    public:
        HLODMeshAdapter() = default;
        ~HLODMeshAdapter() override = default;

        void setOffScreenController(controllers::OffScreen* controller) { offScreen = controller; }

        bool registerHLODMesh(const std::string& meshKey, const ::world::HLODFileData& data) override;
        void releaseHLODMesh(const std::string& meshKey) override;
    };
}
