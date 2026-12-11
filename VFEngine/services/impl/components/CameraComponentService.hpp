#pragma once
#include "../../data/EntityHandle.hpp"
#include "../../data/DTOs.hpp"
#include <atomic>
#include <memory>
#include <optional>

namespace scene {
    class SceneGraphSystem;
}

namespace events {
    class EventDispatcher;
}

namespace services {

    class CameraComponentService {
    private:
        std::shared_ptr<scene::SceneGraphSystem> sceneGraph;

        // VK-1724: per-frame callers (weather, world streaming, the runtime picker) ask for the
        // primary camera every frame, and an Edit-mode scene with only the editor camera has none.
        // The "fell through" warning is logged once per such stretch, not per call; finding a camera
        // re-arms it. Atomic: the query is answered on worker threads too.
        mutable std::atomic<bool> missingPrimaryCameraLogged{false};

    public:
        explicit CameraComponentService(std::shared_ptr<scene::SceneGraphSystem> sceneGraph);

        void registerEventHandlers(events::EventDispatcher& dispatcher);

        // Camera Operations
        std::optional<CameraData> getCameraData(EntityHandle entity) const;
        bool setCameraData(EntityHandle entity, const CameraData& camera);
        std::optional<EntityHandle> getPrimaryCamera() const;
        bool addCameraComponent(EntityHandle entity);
        bool removeCameraComponent(EntityHandle entity);
        bool hasCameraComponent(EntityHandle entity) const;

    };

}
