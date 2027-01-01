#include "DestructionServiceImpl.hpp"
#include "DebrisManager.hpp"
#include "DestructionEffectsManager.hpp"
#include "DamagePropagationManager.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/destruction/DestructionEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/scene/ComponentMediaEvents.hpp"
#include "../../events/render/MaterialEvents.hpp"
#include "../../events/render/RenderEvents.hpp"
#include "../../events/physics/PhysicsEvents.hpp"
#include "../../interfaces/physics/IPhysicsService.hpp"
#include "../../events/scene/ComponentPhysicsLightEvents.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/lifecycle/AssetLifecycleEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../data/EditorMode.hpp"
#include "../../data/DTOs.hpp"
#include <scene/Entity.hpp>
#include <scene/EntityRegistry.hpp>
#include <components/Components.hpp>
#include <asset/AssetRef.hpp>
#include <math/TransformUtils.hpp>
#include <scene/HierarchyMatrix.hpp>
#include "DestructionHelpers.hpp"
#include <print/Log.hpp>
#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace services
{
    using namespace services::destruction_internal;

    namespace
    {
        // VK-1874: the source's world position, rotation and scale; fragments are scene-root children. Shear (a
        // rotated child of a non-uniformly scaled parent) has no place in a TransformComponent and is dropped.
        math::DecomposedTransform worldPlacementOf(const components::TransformComponent& local,
                                                   const glm::mat4& world)
        {
            math::DecomposedTransform placement;
            placement.position = glm::vec3(world[3]);
            placement.rotation = local.rotation;
            placement.scale = local.scale;
            if (world == local.getMatrix())
                return placement; // under the scene root: the authored values, exactly

            // Unit axes first: decomposeMatrix rejects a small determinant (a scale of 0.004) and then returns an
            // uninitialized rotation. A collapsed axis has no rotation to read, so the local values stay.
            glm::mat4 axes(1.0f);
            glm::vec3 lengths(0.0f);
            for (int i = 0; i < 3; ++i)
            {
                const glm::vec3 axis(world[i]);
                lengths[i] = glm::length(axis);
                if (!(lengths[i] > 1e-12f) || !std::isfinite(lengths[i]))
                    return placement;
                axes[i] = glm::vec4(axis / lengths[i], 0.0f);
            }
            if (!(std::abs(glm::determinant(axes)) > 1e-6f))
                return placement;

            const math::DecomposedTransform unit = math::decomposeMatrix(axes);
            placement.rotation = unit.rotation;
            placement.scale = unit.scale * lengths;
            return placement;
        }
    }

    DestructionServiceImpl::DestructionServiceImpl()
        : debrisManager(std::make_unique<DebrisManager>())
        , effectsManager(std::make_unique<DestructionEffectsManager>())
        , propagationManager(std::make_unique<DamagePropagationManager>())
    {
    }

    DestructionServiceImpl::~DestructionServiceImpl()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        if (collisionToken.isValid())
            dispatcher.unsubscribe(collisionToken);
        if (modeChangedToken.isValid())
            dispatcher.unsubscribe(modeChangedToken);
        if (sceneClearedToken.isValid())
            dispatcher.unsubscribe(sceneClearedToken);
        if (cameraPositionToken.isValid())
            dispatcher.unsubscribe(cameraPositionToken);
        if (assetReloadedToken.isValid())
            dispatcher.unsubscribe(assetReloadedToken);

        // VK-1828: the handlers capture this, so they must not outlive the service.
        if (handlersRegistered)
        {
            dispatcher.unregisterCommandHandler<::events::destruction::ApplyDamageCommand>();
            dispatcher.unregisterCommandHandler<::events::destruction::ExplosionDamageCommand>();
            dispatcher.unregisterCommandHandler<::events::destruction::TriggerDestructionCommand>();
            dispatcher.unregisterQueryHandler<::events::destruction::GetHealthQuery>();
            dispatcher.unregisterQueryHandler<::events::destruction::IsDestroyedQuery>();
            dispatcher.unregisterQueryHandler<::events::destruction::GetDestructionStateQuery>();
        }
    }

    void DestructionServiceImpl::registerEventHandlers()
    {
        if (handlersRegistered)
            return;
        handlersRegistered = true;

        auto& dispatcher = ::events::EventDispatcher::instance();

        dispatcher.registerCommandHandler<::events::destruction::ApplyDamageCommand>(
            [this](const ::events::destruction::ApplyDamageCommand& cmd)
            {
                applyDamage(cmd.entity, cmd.amount, cmd.damageType,
                           cmd.impactPoint, cmd.impactDirection, cmd.propagationDepth);
            });

        dispatcher.registerCommandHandler<::events::destruction::ExplosionDamageCommand>(
            [this](const ::events::destruction::ExplosionDamageCommand& cmd)
            {
                ExplosionRequest req;
                req.center = cmd.center;
                req.radius = cmd.radius;
                req.damage = cmd.damage;
                req.force = cmd.force;
                req.damageType = cmd.damageType;
                req.upwardBias = cmd.upwardBias;
                req.depth = cmd.propagationDepth;
                propagationManager->queueExplosion(req);
            });

        dispatcher.registerCommandHandler<::events::destruction::TriggerDestructionCommand>(
            [this](const ::events::destruction::TriggerDestructionCommand& cmd)
            {
                triggerDestruction(cmd.entity, cmd.impactPoint, cmd.impactDirection, cmd.force);
            });

        dispatcher.registerQueryHandler<::events::destruction::GetHealthQuery>(
            [this](const ::events::destruction::GetHealthQuery& query)
            {
                return getHealth(query.entity);
            });

        dispatcher.registerQueryHandler<::events::destruction::IsDestroyedQuery>(
            [this](const ::events::destruction::IsDestroyedQuery& query)
            {
                return isDestroyed(query.entity);
            });

        dispatcher.registerQueryHandler<::events::destruction::GetDestructionStateQuery>(
            [this](const ::events::destruction::GetDestructionStateQuery& query)
            {
                return captureState(query.includeDestructibles, query.includeFragments);
            });

        registerCollisionHandler();

        modeChangedToken = dispatcher.subscribe<::events::editor::EditorModeChangedNotification>(
            [this](const ::events::editor::EditorModeChangedNotification& n)
            {
                if (n.currentMode == services::EditorMode::Edit)
                {
                    debrisManager->reset();
                    effectsManager->reset();
                    propagationManager->reset();
                    fragmentOffsetCache.clear();
                    sourceNames.clear();
                    frameNumber = 0;
                }
            });

        // VK-1828: a scene load, clear or Play->Stop restore destroys fragments (root children) and decals without
        // telling the managers; their pooled ids then pointed at dead entities.
        sceneClearedToken = dispatcher.subscribe<::events::scene::SceneClearedNotification>(
            [this](const ::events::scene::SceneClearedNotification&)
            {
                forgetScene();
            });

        cameraPositionToken = dispatcher.subscribe<::events::render::CameraPositionUpdatedNotification>(
            [this](const ::events::render::CameraPositionUpdatedNotification& n)
            {
                cameraPosition = n.position;
            });

        // VK-1844: a mesh fractured again during Play has other pieces.
        assetReloadedToken = dispatcher.subscribe<::events::lifecycle::AssetReloadedNotification>(
            [this](const ::events::lifecycle::AssetReloadedNotification& n)
            {
                if (n.type == ::resource::AssetType::Mesh)
                    fragmentOffsetCache.clear();
            });
    }

    void DestructionServiceImpl::forgetScene()
    {
        debrisManager->forgetSceneEntities();
        propagationManager->reset();
        fragmentOffsetCache.clear();
        sourceNames.clear();
        frameNumber = 0;
        effectsManager->forgetSceneEntities();
    }

    void DestructionServiceImpl::registerCollisionHandler()
    {
        collisionToken = ::events::EventDispatcher::instance().subscribe<::events::physics::CollisionStartNotification>(
            [this](const ::events::physics::CollisionStartNotification& n)
            {
                auto& reg = scene::EntityRegistry::getRegistry();
                auto checkEntity = [&](EntityHandle handle, const glm::vec3& normal)
                {
                    if (!isValidHandle(handle, reg)) return;
                    scene::Entity e(fromHandle(handle));
                    if (!e.hasComponent<components::DestructibleComponent>()) return;
                    auto& d = e.getComponent<components::DestructibleComponent>();
                    if (d.isDestroyed) return;
                    constexpr float damagePerDepth = 100.0f;
                    constexpr float minPenetration = 0.005f;
                    if (n.penetrationDepth < minPenetration) return;
                    float damage = n.penetrationDepth * damagePerDepth;
                    if (damage > d.destructionThreshold * 0.1f)
                    {
                        ::events::destruction::ApplyDamageCommand cmd;
                        cmd.entity = handle;
                        cmd.amount = damage;
                        cmd.damageType = components::DamageType::Any;
                        cmd.impactPoint = n.contactPoint;
                        cmd.impactDirection = normal;
                        ::events::EventDispatcher::instance().execute(cmd);
                    }
                };
                checkEntity(n.entityA, n.normal);
                checkEntity(n.entityB, -n.normal);

                auto checkFragment = [&](EntityHandle handle)
                {
                    if (!isValidHandle(handle, reg)) return;
                    scene::Entity e(fromHandle(handle));
                    if (e.hasComponent<components::FragmentComponent>())
                        effectsManager->onFragmentCollision(handle, n.contactPoint, n.penetrationDepth);
                };
                checkFragment(n.entityA);
                checkFragment(n.entityB);
            });
    }

    void DestructionServiceImpl::update(float deltaTime)
    {
        debrisManager->update(deltaTime, ++frameNumber, cameraPosition);
        effectsManager->update(deltaTime);
        propagationManager->update();
    }

    void DestructionServiceImpl::applyDamage(EntityHandle entity, float amount,
                                              components::DamageType type,
                                              const glm::vec3& impactPoint,
                                              const glm::vec3& impactDir,
                                              uint32_t propagationDepth)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!isValidHandle(entity, registry)) return;

        scene::Entity sceneEntity(fromHandle(entity));
        if (!sceneEntity.hasComponent<components::DestructibleComponent>()) return;

        ::events::destruction::DamageAppliedNotification notification;
        {
            auto& destructible = sceneEntity.getComponent<components::DestructibleComponent>();
            if (destructible.isDestroyed) return;

            if (destructible.damageFilter != components::DamageType::Any &&
                type != components::DamageType::Any &&
                destructible.damageFilter != type)
                return;

            // Apply damage
            destructible.currentHealth -= amount;
            destructible.currentHealth = std::max(0.0f, destructible.currentHealth);
            notification.remainingHealth = destructible.currentHealth;
        }

        // Publish damage notification
        notification.entity = entity;
        notification.damageAmount = amount;
        notification.impactPoint = impactPoint;
        notification.impactDirection = impactDir;
        notification.damageType = type;
        ::events::EventDispatcher::instance().publish(notification);

        effectsManager->onDamageApplied(entity, amount, impactPoint, impactDir, type);

        // VK-1844: a subscriber may have deleted the entity, or removed or replaced its Destructible, so the component
        // is looked up again. The old reference could read another entity's health.
        if (!isValidHandle(entity, registry)) return;
        const auto* current = registry.try_get<components::DestructibleComponent>(fromHandle(entity));
        if (!current) return;

        vfLogDebug("Destruction: entity {} took {:.1f} damage, health: {:.1f}/{}",
                     entity.id, amount, current->currentHealth, current->maxHealth);

        // Check if destruction threshold reached
        if (current->currentHealth <= current->destructionThreshold)
        {
            triggerDestruction(entity, impactPoint, impactDir, amount, propagationDepth);
        }
    }

    void DestructionServiceImpl::triggerDestruction(EntityHandle entity,
                                                     const glm::vec3& impactPoint,
                                                     const glm::vec3& impactDir,
                                                     float force,
                                                     uint32_t propagationDepth)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!isValidHandle(entity, registry))
        {
            return;
        }

        scene::Entity sceneEntity(fromHandle(entity));
        if (!sceneEntity.hasComponent<components::DestructibleComponent>())
        {
            return;
        }

        auto& destructible = sceneEntity.getComponent<components::DestructibleComponent>();
        if (destructible.isDestroyed)
        {
            return;
        }

        // isDestroyed is not enough: a script may repair its entity in onDestroyed and damage it again.
        if (!breakingEntities.insert(entity.id).second)
        {
            return;
        }
        struct Breaking
        {
            std::unordered_set<uint64_t>& entities;
            uint64_t id;
            ~Breaking() { entities.erase(id); }
        } breaking{breakingEntities, entity.id};

        destructible.isDestroyed = true;

        vfLogInfo("Destruction: triggering destruction for entity {}", entity.id);

        spawnFragments(entity, impactPoint, impactDir, force, propagationDepth);
    }

    float DestructionServiceImpl::getHealth(EntityHandle entity) const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!isValidHandle(entity, registry))
        {
            return 0.0f;
        }

        scene::Entity sceneEntity(fromHandle(entity));
        if (!sceneEntity.hasComponent<components::DestructibleComponent>())
        {
            return 0.0f;
        }

        return sceneEntity.getComponent<components::DestructibleComponent>().currentHealth;
    }

    bool DestructionServiceImpl::isDestroyed(EntityHandle entity) const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (!isValidHandle(entity, registry))
        {
            return false;
        }

        scene::Entity sceneEntity(fromHandle(entity));
        if (!sceneEntity.hasComponent<components::DestructibleComponent>())
        {
            return false;
        }

        return sceneEntity.getComponent<components::DestructibleComponent>().isDestroyed;
    }

    glm::vec3 DestructionServiceImpl::computeFragmentImpulse(const glm::vec3& impactDir,
                                                               uint32_t fragmentIndex,
                                                               uint32_t fragmentCount,
                                                               float force)
    {
        float angle = static_cast<float>(fragmentIndex) * 6.283185f / static_cast<float>(fragmentCount);
        glm::vec3 spread(std::cos(angle) * 0.3f, 0.2f, std::sin(angle) * 0.3f);
        return (impactDir + spread) * force;
    }

    std::vector<FragmentSpawnRequest> DestructionServiceImpl::buildSpawnRequests(
        const components::DestructibleComponent& destructible,
        const components::TransformComponent& transform,
        const glm::mat4& sourceWorld,
        const MaterialData& sourceMaterial,
        EntityHandle entity,
        const glm::vec3& fragmentDir, float force)
    {
        const uint32_t requestedCount = destructible.fragmentCount > 0
            ? std::min(maxFragmentsPerEntity, destructible.fragmentCount)
            : 1;

        // Per-fragment centres of mass from the fracture mesh's .vfmeta, read through the VFS (VK-1842), cached
        // per mesh.
        const std::string meshPath = destructible.fractureAssetRef.resolve();
        // A reference that resolves to no path is keyed by its asset, so each such asset is reported once.
        const std::string cacheKey =
            meshPath.empty() ? "guid:" + destructible.fractureAssetRef.toHexString() : meshPath;
        auto cacheIt = fragmentOffsetCache.find(cacheKey);
        if (cacheIt == fragmentOffsetCache.end())
        {
            destruction_internal::FractureCentres loaded = destruction_internal::loadFractureCentres(meshPath);
            if (destruction_internal::isMissingFractureData(loaded.status))
            {
                // VK-1842: an error, so a shipped (Release) Runtime logs it too; once per mesh until the cache clears.
                vfLogError("Destruction: fracture mesh '{}' (asset {}): {}; its fragments spawn at the source's origin",
                           meshPath, destructible.fractureAssetRef.toHexString(),
                           destruction_internal::describe(loaded.status));
            }
            cacheIt = fragmentOffsetCache.emplace(cacheKey, std::move(loaded)).first;
        }
        destruction_internal::FractureCentres& centres = cacheIt->second;
        const uint32_t fragmentCount = destruction_internal::spawnableFragments(centres, requestedCount);
        if (destruction_internal::needsShortfallWarning(centres, requestedCount))
        {
            centres.shortfallReported = true;
            if (fragmentCount < requestedCount)
            {
                vfLogWarning("Destruction: fracture mesh '{}' has {} piece(s), entity {} asks for {}; only those spawn",
                             meshPath, fragmentCount, entity.id, requestedCount);
            }
            else
            {
                vfLogWarning("Destruction: fracture mesh '{}' has no fragment centres ({}); the {} fragments of entity "
                             "{} spawn at the source's origin",
                             meshPath, destruction_internal::describe(centres.status), fragmentCount, entity.id);
            }
        }

        const float massPerFragment = destructible.fragmentMassTotal / static_cast<float>(fragmentCount);
        std::vector<FragmentSpawnRequest> requests;
        requests.reserve(fragmentCount);
        const math::DecomposedTransform placement = worldPlacementOf(transform, sourceWorld); // VK-1874

        for (uint32_t i = 0; i < fragmentCount; ++i)
        {
            const glm::vec3 centre = centres.centres.empty() ? glm::vec3(0.0f) : centres.centres[i];
            glm::vec3 worldPos = glm::vec3(sourceWorld * glm::vec4(centre, 1.0f));

            FragmentSpawnRequest req;
            req.position = worldPos;
            req.rotation = placement.rotation;
            req.scale = placement.scale;
            req.fractureAssetRef = destructible.fractureAssetRef;
            req.sourceMaterial = sourceMaterial;
            req.mass = massPerFragment;
            req.lifetime = destructible.fragmentLifetime;
            req.sourceEntityId = entity.id;
            req.fragmentIndex = i;
            req.collisionAudioRef = destructible.fragmentCollisionAudio;
            req.impulse = computeFragmentImpulse(fragmentDir, i, fragmentCount, force);
            requests.push_back(std::move(req));
        }
        return requests;
    }

    void DestructionServiceImpl::rememberSourceName(EntityHandle entity)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        if (sourceNames.size() >= maxSourceNames)
        {
            std::unordered_set<uint64_t> referenced;
            auto view = registry.view<components::FragmentComponent>();
            for (auto fragment : view)
                referenced.insert(view.get<components::FragmentComponent>(fragment).sourceEntityId);
            for (const FragmentSpawnRequest& request : debrisManager->getPendingSpawns())
                referenced.insert(request.sourceEntityId);
            std::erase_if(sourceNames, [&referenced](const auto& entry) { return !referenced.contains(entry.first); });
        }

        const auto* name = registry.try_get<components::NameComponent>(fromHandle(entity));
        sourceNames[entity.id] = name ? name->name : std::string();
    }

    void DestructionServiceImpl::spawnFragments(EntityHandle entity, const glm::vec3& impactPoint,
                                                 const glm::vec3& impactDir, float force, uint32_t propagationDepth)
    {
        auto& dispatcher = ::events::EventDispatcher::instance();
        if (!isValidHandle(entity, scene::EntityRegistry::getRegistry())) return;

        scene::Entity sourceEntity(fromHandle(entity));
        const auto& destructible = sourceEntity.getComponent<components::DestructibleComponent>();
        const auto& transform = sourceEntity.getComponent<components::TransformComponent>();
        // VK-1874: composed from the local chain, so it does not wait for this frame's Transforms task.
        const glm::mat4 sourceWorld =
            scene::composeWorldMatrix(scene::EntityRegistry::getRegistry(), fromHandle(entity));
        MaterialData sourceMaterial;
        if (sourceEntity.hasComponent<components::MaterialComponent>())
        {
            const auto& mat = sourceEntity.getComponent<components::MaterialComponent>();
            sourceMaterial.defaultMaterialRef = mat.defaultMaterialRef;
            sourceMaterial.subMeshMaterials = mat.subMeshMaterials;
            sourceMaterial.parameterOverrides = mat.parameterOverrides;
            // VK-1844: a piece has one submesh, whose name none of the source's submesh materials is mapped to. With
            // no default material it drew without any.
            if (!sourceMaterial.defaultMaterialRef.isValid())
            {
                for (const auto& [submesh, materialRef] : mat.subMeshMaterials)
                {
                    if (materialRef.isValid())
                    {
                        sourceMaterial.defaultMaterialRef = materialRef;
                        break;
                    }
                }
            }
        }
        glm::vec3 fragmentDir = glm::length(impactDir) > 0.001f
            ? glm::normalize(impactDir) : glm::vec3(0.0f, 1.0f, 0.0f);
        // VK-1844: without a fracture mesh only the pieces are missing. It returned here, which left the entity in the
        // scene, solid and marked destroyed, so nothing could damage it any more.
        std::vector<FragmentSpawnRequest> requests;
        if (destructible.fractureAssetRef.isValid())
        {
            requests =
                buildSpawnRequests(destructible, transform, sourceWorld, sourceMaterial, entity, fragmentDir, force);
            rememberSourceName(entity);
        }
        else
        {
            vfLogWarning("Destruction: entity {} has no fracture mesh, so it breaks without pieces", entity.id);
        }
        uint32_t fragmentCount = static_cast<uint32_t>(requests.size());

        // VK-1844: everything the break needs of the components is read before the commands below, whose subscribers
        // may remove them.
        auto effectsSnapshot = effectsManager->captureSnapshot(entity);
        if (destructible.propagationRadius > 0.0f)
        {
            PropagationRequest propReq;
            propReq.epicenter = glm::vec3(sourceWorld[3]);
            propReq.radius = destructible.propagationRadius;
            propReq.baseDamage = destructible.propagationDamage;
            propReq.damageType = components::DamageType::Explosive;
            propReq.impactDirection = impactDir;
            propReq.depth = propagationDepth;
            propagationManager->queuePropagation(propReq);
        }

        // Hide original entity immediately to prevent visual overlap with fragments
        ::events::scene::SetEntityActiveCommand hideCmd;
        hideCmd.entity = entity;
        hideCmd.isActive = false;
        dispatcher.execute(hideCmd);

        debrisManager->requestSpawn(std::move(requests));
        // Remove physics body before deleting entity
        ::events::physics::RemoveRigidBodyCommand removeRbCmd;
        removeRbCmd.entity = entity;
        dispatcher.execute(removeRbCmd);

        // Before the notification, whose scripts may load another scene.
        effectsManager->onDestructionTriggered(effectsSnapshot, impactPoint, impactDir);

        // Before the delete, which ends the entity's scripts: their onDestroyed would never run.
        ::events::destruction::DestructionTriggeredNotification notification;
        notification.entity = entity;
        notification.impactPoint = impactPoint;
        notification.impactDirection = impactDir;
        dispatcher.publish(notification);

        if (isValidHandle(entity, scene::EntityRegistry::getRegistry()))
        {
            ::events::scene::DeleteEntityCommand deleteCmd;
            deleteCmd.entity = entity;
            dispatcher.execute(deleteCmd);
        }
        vfLogInfo("Destruction: queued {} fragments for entity {}", fragmentCount, entity.id);
    }
}
