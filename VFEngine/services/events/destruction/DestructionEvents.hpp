#pragma once

#include "../EventTypes.hpp"
#include "../../data/DestructionStateData.hpp"
#include "../../data/EntityHandle.hpp"
#include <components/DestructionComponents.hpp>
#include <glm/glm.hpp>
#include <vector>
#include <cstdint>

namespace events::destruction {

    struct DamageParams
    {
        float amount = 0.0f;
        components::DamageType damageType = components::DamageType::Any;
        glm::vec3 impactPoint{0.0f};
        glm::vec3 impactDirection{0.0f};
        uint32_t propagationDepth = 0;
    };

    // ============================================
    // Commands
    // ============================================

    struct ApplyDamageCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        float amount = 0.0f;
        components::DamageType damageType = components::DamageType::Any;
        glm::vec3 impactPoint{0.0f};
        glm::vec3 impactDirection{0.0f};
        uint32_t propagationDepth = 0;

        std::string_view getName() const override { return "ApplyDamage"; }
    };

    struct TriggerDestructionCommand : ::events::ICommand<void> {
        services::EntityHandle entity;
        glm::vec3 impactPoint{0.0f};
        glm::vec3 impactDirection{0.0f};
        float force = 10.0f;

        std::string_view getName() const override { return "TriggerDestruction"; }
    };

    struct ExplosionDamageCommand : ::events::ICommand<void> {
        glm::vec3 center{0.0f};
        float radius = 5.0f;
        float damage = 100.0f;
        float force = 20.0f;
        components::DamageType damageType = components::DamageType::Explosive;
        float upwardBias = 0.3f;
        uint32_t propagationDepth = 0;

        std::string_view getName() const override { return "ExplosionDamage"; }
    };

    // ============================================
    // Queries
    // ============================================

    struct GetHealthQuery : ::events::IQuery<float> {
        services::EntityHandle entity;

        std::string_view getName() const override { return "GetHealth"; }
    };

    struct IsDestroyedQuery : ::events::IQuery<bool> {
        services::EntityHandle entity;

        std::string_view getName() const override { return "IsDestroyed"; }
    };

    // VK-1844: the destructibles, their debris, the queues and the budgets. Main thread only; walks the scene, so not
    // for every frame. The counts and queues are always filled, the two lists only when asked for.
    struct GetDestructionStateQuery : ::events::IQuery<services::DestructionStateData> {
        bool includeDestructibles = true;
        bool includeFragments = true;

        std::string_view getName() const override { return "GetDestructionState"; }
    };

    // ============================================
    // Notifications
    // ============================================

    struct DamageAppliedNotification : ::events::INotification {
        services::EntityHandle entity;
        float damageAmount = 0.0f;
        float remainingHealth = 0.0f;
        glm::vec3 impactPoint{0.0f};
        glm::vec3 impactDirection{0.0f};
        components::DamageType damageType = components::DamageType::Any;

        std::string_view getName() const override { return "DamageApplied"; }
    };

    struct DestructionTriggeredNotification : ::events::INotification {
        services::EntityHandle entity;
        glm::vec3 impactPoint{0.0f};
        glm::vec3 impactDirection{0.0f};
        std::vector<services::EntityHandle> fragmentEntities;

        std::string_view getName() const override { return "DestructionTriggered"; }
    };

    struct FragmentDetachedNotification : ::events::INotification {
        services::EntityHandle sourceEntity;
        services::EntityHandle fragmentEntity;
        uint32_t fragmentIndex = 0;

        std::string_view getName() const override { return "FragmentDetached"; }
    };

    struct ExplosionOccurredNotification : ::events::INotification {
        glm::vec3 center{0.0f};
        float radius = 0.0f;
        float damage = 0.0f;
        float force = 0.0f;

        std::string_view getName() const override { return "ExplosionOccurred"; }
    };
}
