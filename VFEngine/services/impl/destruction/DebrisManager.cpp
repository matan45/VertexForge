#include "DebrisManager.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/scene/ComponentMediaEvents.hpp"
#include "../../events/render/MaterialEvents.hpp"
#include "../../events/physics/PhysicsEvents.hpp"
#include "../../interfaces/physics/IPhysicsService.hpp"
#include <scene/EntityRegistry.hpp>
#include <scene/Entity.hpp>
#include <components/Components.hpp>
#include <math/TransformUtils.hpp>
#include "DestructionHelpers.hpp"
#include <print/Log.hpp>
#include <algorithm>

namespace services
{
    using namespace services::destruction_internal;

    DebrisManager::DebrisManager(DebrisConfig config)
        : config(config)
        , pool(maxPooledFragments)
    {
    }

    void DebrisManager::requestSpawn(std::vector<FragmentSpawnRequest> fragments)
    {
        uint32_t dropped = 0;
        uint64_t droppedSource = ~0ULL;
        for (auto& frag : fragments)
        {
            if (spawnQueue.size() < config.maxSpawnQueueSize)
            {
                spawnQueue.push_back(std::move(frag));
            }
            else
            {
                ++dropped;
                droppedSource = frag.sourceEntityId;
            }
        }

        if (dropped > 0)
        {
            droppedSpawns += dropped;
            vfLogWarning("Destruction: the spawn queue is full ({} pieces); {} piece(s) of entity {} are dropped",
                         config.maxSpawnQueueSize, dropped, droppedSource);
        }
    }

    void DebrisManager::update(float deltaTime, uint32_t frameNumber, const std::optional<glm::vec3>& cameraPosition)
    {
        processPendingSpawns(frameNumber);
        updateLifecycles(deltaTime, cameraPosition);
        enforceBudget();
        updateFadeOuts(deltaTime);
    }

    void DebrisManager::reset()
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = ::events::EventDispatcher::instance();

        // Delete all active fragments. Listed first: a script below one may delete others in its onDestroy.
        auto view = registry.view<components::FragmentComponent>();
        for (auto entity : std::vector<entt::entity>(view.begin(), view.end()))
        {
            EntityHandle handle;
            handle.id = static_cast<uint64_t>(static_cast<uint32_t>(entity));

            ::events::scene::DeleteEntityCommand deleteCmd;
            deleteCmd.entity = handle;
            dispatcher.execute(deleteCmd);
        }

        // Drain and delete pooled entities
        auto pooled = pool.drainAll();
        for (uint64_t id : pooled)
        {
            EntityHandle handle;
            handle.id = id;

            ::events::scene::DeleteEntityCommand deleteCmd;
            deleteCmd.entity = handle;
            dispatcher.execute(deleteCmd);
        }

        spawnQueue.clear();
        activeCount = 0;
        droppedSpawns = 0;
    }

    void DebrisManager::forgetSceneEntities()
    {
        pool.clear();
        spawnQueue.clear();
        activeCount = 0;
        droppedSpawns = 0;
    }

    uint32_t DebrisManager::getActiveCount() const
    {
        return activeCount;
    }

    void DebrisManager::processPendingSpawns(uint32_t frameNumber)
    {
        uint32_t spawned = 0;
        while (!spawnQueue.empty() && spawned < config.maxSpawnsPerFrame)
        {
            // Check budget before spawning
            if (activeCount >= config.maxActiveFragments)
            {
                break;
            }

            auto request = std::move(spawnQueue.front());
            spawnQueue.pop_front();

            spawnSingleFragment(request, frameNumber);
            ++spawned;
        }
    }

    void DebrisManager::initFragmentComponent(components::FragmentComponent& fragment,
                                              const FragmentSpawnRequest& request, uint32_t frameNumber) const
    {
        // VK-1833: the reuse path missed collisionAudioRef (a fragment reused for another destructible sharing the
        // fracture asset played the first one's sound) and fadeOutDuration; one initializer keeps both paths
        // identical. It starts from a default component, so what it does not name (distanceToCamera, which
        // updateLifecycles recomputes before anything reads it) is reset as for a new entity too.
        fragment = components::FragmentComponent{};
        fragment.sourceEntityId = request.sourceEntityId;
        fragment.fragmentIndex = request.fragmentIndex;
        fragment.lifetime = request.lifetime;
        fragment.elapsed = 0.0f;
        fragment.state = components::FragmentState::Active;
        fragment.sleepTime = 0.0f;
        fragment.fadeOutDuration = config.fadeOutDuration;
        fragment.fadeProgress = 0.0f;
        fragment.spawnFrame = frameNumber;
        fragment.spawnScale = request.scale;
        fragment.collisionAudioRef = request.collisionAudioRef;
    }

    EntityHandle DebrisManager::createFragmentEntity(const FragmentSpawnRequest& request, uint32_t frameNumber)
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        ::events::scene::CreateEntityCommand createCmd;
        createCmd.name = "fragment_" + std::to_string(request.fragmentIndex);
        auto fragmentHandle = dispatcher.execute(createCmd);

        if (!fragmentHandle.isValid())
        {
            return fragmentHandle;
        }

        ::events::scene::SetEntityStaticCommand staticCmd;
        staticCmd.entity = fragmentHandle;
        staticCmd.isStatic = false;
        dispatcher.execute(staticCmd);

        ::events::scene::SetTransformCommand transformCmd;
        transformCmd.entity = fragmentHandle;
        transformCmd.transform.position = request.position;
        transformCmd.transform.rotation = request.rotation;
        transformCmd.transform.scale = request.scale;
        dispatcher.execute(transformCmd);

        ::events::scene::AddMeshComponentCommand meshCmd;
        meshCmd.entity = fragmentHandle;
        dispatcher.execute(meshCmd);

        ::events::scene::SetMeshDataCommand meshDataCmd;
        meshDataCmd.entity = fragmentHandle;
        meshDataCmd.meshData.meshRef = request.fractureAssetRef;
        meshDataCmd.meshData.submeshIndex = static_cast<int32_t>(request.fragmentIndex);
        dispatcher.execute(meshDataCmd);

        ::events::material::SetMaterialDataCommand matCmd;
        matCmd.entity = fragmentHandle;
        matCmd.materialData = request.sourceMaterial;
        dispatcher.execute(matCmd);

        scene::Entity fragEntity(fromHandle(fragmentHandle));
        initFragmentComponent(fragEntity.addComponent<components::FragmentComponent>(), request, frameNumber);

        return fragmentHandle;
    }

    void DebrisManager::spawnSingleFragment(const FragmentSpawnRequest& request, uint32_t frameNumber)
    {
        const uint64_t assetKey = request.fractureAssetRef.getGUID().getValue();
        uint64_t pooledId = pool.acquire(assetKey);

        // VK-1828: a pooled id outlives its entity when something else destroys it (a sector unload). Skip such ids,
        // and ids whose entity lost its FragmentComponent, instead of reading a dead entity; with none left, a new
        // fragment is created below.
        auto& registry = scene::EntityRegistry::getRegistry();
        while (pooledId != ~0ULL)
        {
            EntityHandle candidate;
            candidate.id = pooledId;
            if (isValidHandle(candidate, registry) &&
                registry.all_of<components::FragmentComponent>(fromHandle(candidate)))
            {
                break;
            }
            pooledId = pool.acquire(assetKey);
        }

        EntityHandle fragmentHandle;

        if (pooledId != ~0ULL)
        {
            fragmentHandle.id = pooledId;
            auto& dispatcher = ::events::EventDispatcher::instance();

            ::events::scene::SetTransformCommand transformCmd;
            transformCmd.entity = fragmentHandle;
            transformCmd.transform.position = request.position;
            transformCmd.transform.rotation = request.rotation;
            transformCmd.transform.scale = request.scale;
            dispatcher.execute(transformCmd);

            ::events::scene::SetEntityActiveCommand activateCmd;
            activateCmd.entity = fragmentHandle;
            activateCmd.isActive = true;
            dispatcher.execute(activateCmd);

            // VK-1828: the pool is keyed by the fracture asset only, so a reused entity still draws the piece and the
            // material of its first spawn; give it this request's piece (the collider below uses it too) and material,
            // as createFragmentEntity does for a new one.
            ::events::scene::SetMeshDataCommand meshDataCmd;
            meshDataCmd.entity = fragmentHandle;
            meshDataCmd.meshData.meshRef = request.fractureAssetRef;
            meshDataCmd.meshData.submeshIndex = static_cast<int32_t>(request.fragmentIndex);
            dispatcher.execute(meshDataCmd);

            ::events::material::SetMaterialDataCommand matCmd;
            matCmd.entity = fragmentHandle;
            matCmd.materialData = request.sourceMaterial;
            dispatcher.execute(matCmd);

            scene::Entity fragEntity(fromHandle(fragmentHandle));
            initFragmentComponent(fragEntity.getComponent<components::FragmentComponent>(), request, frameNumber);
        }
        else
        {
            fragmentHandle = createFragmentEntity(request, frameNumber);
        }
        if (!fragmentHandle.isValid())
        {
            return;
        }

        auto& dispatcher = ::events::EventDispatcher::instance();

        scene::Entity fragEntity(fromHandle(fragmentHandle));

        // VK-1833: a reused pooled fragment still has the collider and body of its first spawn.
        auto& colliderComp = fragEntity.addOrReplaceComponent<components::ColliderComponent>();
        colliderComp.shape = components::ColliderShape::ConvexMesh;
        colliderComp.meshRef = request.fractureAssetRef;
        colliderComp.submeshIndex = static_cast<int32_t>(request.fragmentIndex);
        colliderComp.collisionLayer = 1;

        auto& rbComp = fragEntity.addOrReplaceComponent<components::RigidBodyComponent>();
        rbComp.type = components::RigidBodyType::Dynamic;
        rbComp.mass = request.mass;
        rbComp.linearDamping = 0.5f;
        rbComp.angularDamping = 0.5f;

        ::events::physics::AddRigidBodyCommand rbCmd;
        rbCmd.entity = fragmentHandle;
        rbCmd.rigidBody.type = types::RigidBodyType::Dynamic;
        rbCmd.rigidBody.mass = request.mass;
        rbCmd.rigidBody.linearDamping = 0.5f;
        rbCmd.rigidBody.angularDamping = 0.5f;
        rbCmd.rigidBody.activateOnAdd = true;
        rbCmd.collider.shape = types::ColliderShape::ConvexMesh;
        rbCmd.collider.meshPath = request.fractureAssetRef.resolve();
        rbCmd.collider.submeshIndex = static_cast<int32_t>(request.fragmentIndex);
        rbCmd.collider.collisionLayer = 1;
        dispatcher.execute(rbCmd);

        // Sync physics body position/rotation with entity transform
        ::events::physics::SetPhysicsPositionCommand posCmd;
        posCmd.entity = fragmentHandle;
        posCmd.position = request.position;
        dispatcher.execute(posCmd);

        ::events::physics::SetPhysicsRotationCommand rotCmd;
        rotCmd.entity = fragmentHandle;
        rotCmd.rotation = math::quatFromEulerDegrees(request.rotation);
        dispatcher.execute(rotCmd);

        if (glm::length(request.impulse) > 0.001f)
        {
            ::events::physics::ApplyImpulseCommand impulseCmd;
            impulseCmd.entity = fragmentHandle;
            impulseCmd.impulse = request.impulse;
            dispatcher.execute(impulseCmd);
        }

        ++activeCount;
    }

    void DebrisManager::updateLifecycles(float deltaTime, const std::optional<glm::vec3>& cameraPosition)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = ::events::EventDispatcher::instance();

        activeCount = 0;

        auto view = registry.view<components::FragmentComponent>();
        for (auto entity : view)
        {
            auto& fragment = view.get<components::FragmentComponent>(entity);

            if (fragment.state == components::FragmentState::Pooled)
            {
                continue;
            }

            ++activeCount;

            // VK-1849: from the camera; it was the distance from the world origin. A fragment is a root child whose
            // position physics writes, so its local position is its world position.
            const auto* transform = registry.try_get<components::TransformComponent>(entity);
            fragment.distanceToCamera =
                transform && cameraPosition ? glm::distance(transform->position, *cameraPosition) : 0.0f;

            fragment.elapsed += deltaTime;

            EntityHandle handle;
            handle.id = static_cast<uint64_t>(static_cast<uint32_t>(entity));

            if (fragment.state == components::FragmentState::Active)
            {
                // Check if body went to sleep
                ::events::physics::IsBodySleepingQuery sleepQuery;
                sleepQuery.entity = handle;
                bool sleeping = dispatcher.query(sleepQuery);

                if (sleeping)
                {
                    fragment.state = components::FragmentState::Sleeping;
                    fragment.sleepTime = 0.0f;
                }
                else if (fragment.elapsed >= config.maxMovingTime + fragment.lifetime)
                {
                    fragment.state = components::FragmentState::FadingOut;
                    fragment.fadeProgress = 0.0f;
                }
            }
            else if (fragment.state == components::FragmentState::Sleeping)
            {
                fragment.sleepTime += deltaTime;

                if (fragment.sleepTime >= fragment.lifetime)
                {
                    fragment.state = components::FragmentState::FadingOut;
                    fragment.fadeProgress = 0.0f;
                }
            }
        }
    }

    std::vector<DebrisManager::EvictionCandidate> DebrisManager::collectEvictionCandidates() const
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        std::vector<EvictionCandidate> candidates;

        auto view = registry.view<components::FragmentComponent>();
        for (auto entity : view)
        {
            const auto& fragment = view.get<components::FragmentComponent>(entity);
            const bool moving = fragment.state == components::FragmentState::Active;
            if (moving || fragment.state == components::FragmentState::Sleeping)
            {
                candidates.push_back({entity, moving, fragment.distanceToCamera, fragment.spawnFrame});
            }
        }

        // Resting before moving (VK-1952), then farthest from the camera, then oldest
        std::sort(candidates.begin(), candidates.end(),
            [](const EvictionCandidate& a, const EvictionCandidate& b)
            {
                if (a.moving != b.moving)
                    return !a.moving;
                if (a.distanceToCamera != b.distanceToCamera)
                    return a.distanceToCamera > b.distanceToCamera;
                return a.spawnFrame < b.spawnFrame;
            });

        return candidates;
    }

    void DebrisManager::enforceBudget()
    {
        // VK-1849: queued spawns count too. processPendingSpawns() stops at the budget, so the active count alone never
        // passes it: nothing was ever evicted, and new debris waited until old debris expired by itself.
        const size_t wanted = activeCount + spawnQueue.size();
        if (wanted <= config.maxActiveFragments)
        {
            return;
        }

        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = ::events::EventDispatcher::instance();

        // A fading fragment still counts as active but frees its slot soon: without this, every frame of a fade would
        // evict another batch.
        size_t fading = 0;
        auto view = registry.view<components::FragmentComponent>();
        for (auto entity : view)
        {
            if (view.get<components::FragmentComponent>(entity).state == components::FragmentState::FadingOut)
                ++fading;
        }

        const size_t excess = wanted - config.maxActiveFragments;
        if (excess <= fading)
        {
            return;
        }
        const size_t toEvict = excess - fading;

        // Only a real overflow is cut at once; making room for queued spawns always fades.
        const uint32_t overflow =
            activeCount > config.maxActiveFragments ? activeCount - config.maxActiveFragments : 0;
        const bool deleteAtOnce = overflow > config.maxActiveFragments / 10;

        const auto candidates = collectEvictionCandidates();
        size_t removed = 0;

        for (const auto& candidate : candidates)
        {
            if (removed >= toEvict) break;
            if (!registry.valid(candidate.entity)) // gone with one before it, by a script's onDestroy
            {
                ++removed;
                continue;
            }

            auto& fragment = registry.get<components::FragmentComponent>(candidate.entity);

            if (deleteAtOnce && removed < overflow)
            {
                EntityHandle handle;
                handle.id = static_cast<uint64_t>(static_cast<uint32_t>(candidate.entity));

                ::events::scene::DeleteEntityCommand deleteCmd;
                deleteCmd.entity = handle;
                dispatcher.execute(deleteCmd);
                --activeCount;
            }
            else
            {
                fragment.state = components::FragmentState::FadingOut;
                fragment.fadeProgress = 0.0f;
            }

            ++removed;
        }
    }

    void DebrisManager::updateFadeOuts(float deltaTime)
    {
        auto& registry = scene::EntityRegistry::getRegistry();
        auto& dispatcher = ::events::EventDispatcher::instance();

        std::vector<entt::entity> toRemove;

        auto view = registry.view<components::FragmentComponent, components::TransformComponent>();
        for (auto entity : view)
        {
            auto& fragment = view.get<components::FragmentComponent>(entity);
            if (fragment.state != components::FragmentState::FadingOut)
            {
                continue;
            }

            fragment.fadeProgress += deltaTime / fragment.fadeOutDuration;

            if (fragment.fadeProgress >= 1.0f)
            {
                toRemove.push_back(entity);
                continue;
            }

            // Scale down as fade effect, from the scale it spawned with (VK-1873)
            auto& transform = view.get<components::TransformComponent>(entity);
            EntityHandle handle;
            handle.id = static_cast<uint64_t>(static_cast<uint32_t>(entity));

            ::events::scene::SetTransformCommand transformCmd;
            transformCmd.entity = handle;
            transformCmd.transform.position = transform.position;
            transformCmd.transform.rotation = transform.rotation;
            transformCmd.transform.scale = fragment.spawnScale * (1.0f - fragment.fadeProgress);
            dispatcher.execute(transformCmd);
        }

        for (auto entity : toRemove)
        {
            if (!registry.valid(entity)) continue;
            EntityHandle handle = toHandle(entity);

            // Try to pool the entity for reuse
            auto* meshComp = registry.try_get<components::MeshComponent>(entity);
            if (meshComp && meshComp->meshRef.isValid())
            {
                const uint64_t assetKey = meshComp->meshRef.getGUID().getValue();

                ::events::physics::RemoveRigidBodyCommand removeRbCmd;
                removeRbCmd.entity = handle;
                dispatcher.execute(removeRbCmd);

                ::events::scene::SetEntityActiveCommand deactivateCmd;
                deactivateCmd.entity = handle;
                deactivateCmd.isActive = false;
                dispatcher.execute(deactivateCmd);

                if (pool.release(handle.id, assetKey))
                {
                    // VK-1828: left FadingOut, a pooled fragment was released again every frame (the pool does not
                    // dedupe) until it filled with copies of its id. Reuse sets it Active again.
                    registry.get<components::FragmentComponent>(entity).state = components::FragmentState::Pooled;
                    --activeCount;
                    continue;
                }
            }

            ::events::scene::DeleteEntityCommand deleteCmd;
            deleteCmd.entity = handle;
            dispatcher.execute(deleteCmd);
            --activeCount;
        }
    }
}
