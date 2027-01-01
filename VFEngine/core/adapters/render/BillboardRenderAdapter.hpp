#pragma once

#include "../../../services/providers/render/IBillboardRenderProvider.hpp"

namespace controllers
{
    class OffScreen;
}

namespace core::adapters
{
    class BillboardRenderAdapter : public services::IBillboardRenderProvider
    {
    private:
        controllers::OffScreen* offScreen = nullptr;
        bool billboardEnabled = true;
    public:
        explicit BillboardRenderAdapter() = default;
        ~BillboardRenderAdapter() override = default;

        void setOffScreenController(controllers::OffScreen* controller)
        {
            offScreen = controller;
        }

        void setBillboardRenderingEnabled(bool enabled) override;
        bool isBillboardRenderingEnabled() const override;

        services::BillboardRenderStats getBillboardStats() const override;
   
    };
}
