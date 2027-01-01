#include "WorldSectorServiceImpl.hpp"
#include "SectorAnimationSubtree.hpp"
#include "SectorPhysicsSubtree.hpp"
#include "../SceneSubtreeUtils.hpp"
#include "../physics/PhysicsBodyBuilder.hpp"
#include "scene/SceneGraphSystem.hpp"
#include "scene/Entity.hpp"
#include "scene/EntityRegistry.hpp"
#include "components/Components.hpp"
#include "math/TransformUtils.hpp"
#include "../../events/EventDispatcher.hpp"
#include "../../events/world/WorldSectorEvents.hpp"
#include "../../events/scene/ComponentMediaEvents.hpp"
#include "../../events/scene/EntityTransformEvents.hpp"
#include "../../events/scene/ScenePersistenceEvents.hpp"
#include "../../events/editor/EditorModeEvents.hpp"
#include "../../events/render/RenderEvents.hpp"
#include "../../events/physics/PhysicsEvents.hpp"
#include "../../data/EditorMode.hpp"
#include "../../events/terrain/TerrainEvents.hpp"
#include "../../events/vfx/VFXSnapshotEvents.hpp"
#include "../../events/audio/AudioSnapshotEvents.hpp"
#include "../../events/world/HLODEvents.hpp"
#include "world/HLODGenerator.hpp"
#include "world/HLODCellPlanner.hpp"
#include "world/SectorAssignment.hpp"
#include "world/WorldDefinitionSerialization.hpp"
#include "../../data/EntityConversion.hpp"
#include "resource/AssetLifecycleManager.hpp"
#include "resource/AssetLifecycleHelpers.hpp"
#include "resource/VirtualFileSystem.hpp"
#include "../common/ProjectPaths.hpp"
#include "print/Log.hpp"
#include <glm/gtc/quaternion.hpp>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <utility>

namespace services
{
    WorldSectorServiceImpl::WorldSectorServiceImpl(std::shared_ptr<scene::SceneGraphSystem> sceneGraph)
        : sceneGraph(std::move(sceneGraph))
    {
        // VK-1599: `grids` must be non-empty from construction - every accessor indexes it, and
        // handlers can be queried before any world is opened. worldDefinition starts with exactly
        // one default grid, so this produces exactly one runtime.
        rebuildGridRuntimes();

        // VK-1594: the baker generates on workers but publishes here, on the main-thread-pinned
        // update(), so recordHLODBake is the only writer of worldDefinition.hlodCells.
        hlodBaker.setCellBakedCallback(
            [this](const world::HLODCellCoord& cell, const std::string& outputPath)
            {
                const bool recorded = recordHLODBake(cell, outputPath);

                ::events::world::hlod::HLODGenerationCompleteNotification notif;
                notif.coord = cell;
                notif.success = recorded;
                ::events::EventDispatcher::instance().publish(notif);
                return recorded;
            });

        entityLoader.setOnEntityLoaded([this](uint64_t uuid, uint8_t gridIndex,
                                              const world::SectorCoord& coord)
        {
            // VK-1599: the entity came out of THIS grid's sector file, so it goes back into this
            // grid's manager - and the fallback position below has to be derived against this
            // grid's own cell size, not the primary grid's.
            auto& manager = gridRuntime(gridIndex).manager;
            const float sectorSize = manager.getConfig().sectorWorldSize;

            // Look up the entity's actual deserialized position for correct sector assignment
            glm::vec3 assignPos(
                (static_cast<float>(coord.x) + 0.5f) * sectorSize,
                0.0f,
                (static_cast<float>(coord.z) + 0.5f) * sectorSize
            );

            auto entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity != entt::null)
            {
                scene::Entity sceneEntity(entity);

                // VK-1597: a .vfsector written before the entity was pinned still lists it. Spawn
                // it (the payload is the only copy of its data) but do NOT re-capture it into the
                // sector, or the very next unload would destroy it again. The next Save World
                // rewrites the file without it - see reconcileAlwaysLoadedEntities.
                // VK-1845: the same for one that became a camera or a UI canvas.
                if (world::neverStreams(world::readEntityStreamingTraits(sceneEntity)))
                    return;

                if (sceneEntity.hasComponent<components::TransformComponent>())
                {
                    assignPos = sceneEntity.getComponent<components::TransformComponent>().position;
                }
            }

            // VK-1598: finalizeSectorLoad already pushed this UUID into `coord`'s entityUUIDs
            // straight from the file's JSON, and assignEntityToSector pushes unconditionally — so
            // without this drop, every loaded sector ends up holding each UUID TWICE. That is not
            // cosmetic: buildSectorJson iterates entityUUIDs, so the next Save World of a dirty
            // loaded sector wrote every entity twice into the .vfsector, and the count compounded
            // on each load/save cycle. removeEntityFromSector uses std::remove, so a file already
            // doubled by the old behaviour collapses back to one entry on its next load.
            //
            // The neverStreams early-return above deliberately runs BEFORE this, leaving those
            // UUIDs in the parse-time list for reconcileAlwaysLoadedEntities to strip and count.
            //
            // Entity was loaded from file, so nothing needs a save and the dirty flags stay as they
            // were. VK-1866: kept, not cleared - an unsaved data layer, or a live entity that left
            // this sector during the same load, may have set this sector's flag.
            const world::SectorCoord target = manager.worldPositionToSectorCoord(assignPos);
            if (gameplaySession)
            {
                moveSectorEntryKeepingDirty(manager, coord, manager, target, uuid);
                return;
            }

            // VK-1845: straight from the file, so this is its saved content.
            if (!playRestorePending)
                rememberSavedEntity(gridIndex, coord, uuid);

            // If assignPos resolved to a DIFFERENT sector the entity genuinely moved, and both sectors
            // are dirty on purpose. VK-1845: only into a sector that the next save can write, as in
            // adoptLiveEntity. Otherwise it stays in the sector whose file has it: listed in the other
            // one, the next save of this sector would drop it, and no file would have it.
            if (target != coord && canReceiveEntity(gridIndex, target))
            {
                manager.removeEntityFromSector(uuid, coord);
                assignToResidentSector(gridIndex, target, uuid);
                return;
            }
            moveSectorEntryKeepingDirty(manager, coord, manager, coord, uuid);
        });

        // VK-1845: what exists of the entity is only a part of what the file holds. In the scene it would be saved as
        // if it were whole: by Save Scene now, and into the sector once that adopts it.
        entityLoader.setOnEntityLoadFailed([this](uint64_t uuid, uint8_t gridIndex, const world::SectorCoord& coord,
                                                  const std::string& entityName, const std::string& error)
        {
            if (gameplaySession)
                return;
            vfLogError("[WorldSector] Entity '{}' (uuid {}) of sector ({},{}) on grid {} could not be read: {}. Repair the "
                       "sector's file, then unload the sector and load it again. Until then it cannot be saved.",
                       entityName, uuid, coord.x, coord.z, static_cast<int>(gridIndex), error);
            incompleteSectors.insert(world::sectorRegistrationId(gridIndex, coord));
            if (scene::Entity part(scene::EntityRegistry::findByUUID(uuid)); part.isAlive())
                this->sceneGraph->removeEntity(part);
        });

        entityLoader.setOnBeforeSpawn([this](uint8_t gridIndex, const world::SectorCoord& coord, nlohmann::json& rootJson)
        {
            if (!gameplaySession && !playRestorePending)
                dropLivingChildren(gridIndex, coord, rootJson);
        });

        // VK-1866: the loader skips a root that is already alive, but the sector lists it by now.
        entityLoader.setOnEntityAlreadyAlive([this](uint64_t uuid, uint8_t gridIndex,
                                                    const world::SectorCoord& coord,
                                                    const nlohmann::json& fileContent)
        {
            adoptLiveEntity(uuid, gridIndex, coord);
            if (gameplaySession || playRestorePending)
                return;

            // VK-1845: the live entity may differ from the file, so it is the file that counts as saved.
            rememberFileContent(gridIndex, coord, uuid, fileContent);

            // Not for one that moved to another sector: this one no longer has it.
            const auto& manager = gridRuntime(gridIndex).manager;
            const auto saved = savedEntities.find(uuid);
            if (!manager.hasEntitySector(uuid) || manager.getEntitySector(uuid) != coord ||
                saved == savedEntities.end() || !saved->second.content)
                return;
            const entt::entity entity = scene::EntityRegistry::findByUUID(uuid);
            if (world::WorldSectorSerialization::entityContentDiffers(entity, *saved->second.content))
            {
                vfLogWarning("[WorldSector] '{}' (uuid {}) in the scene differs from its copy in the file of sector ({},{}) "
                             "on grid {}. The scene's version is kept, and the next save writes it into that file. To take "
                             "the file's version, unload the sector without saving and load it again.",
                             scene::Entity(entity).getName(), uuid, coord.x, coord.z, static_cast<int>(gridIndex));
            }
        });

        entityLoader.setOnEntityUnloaded([this](uint64_t uuid, uint8_t gridIndex,
                                                const world::SectorCoord& coord)
        {
            // VK-1846: removeEntityFromSector dirties the sector, but an unload edits nothing. Left
            // dirty, the sector had an emptied entity list and the next Save World wrote that over
            // its .vfsector.
            auto& manager = gridRuntime(gridIndex).manager;
            const auto* before = manager.getSector(coord);
            const bool wasDirty = before && before->dirty;
            manager.removeEntityFromSector(uuid, coord);
            if (auto* sector = manager.getSector(coord))
                sector->dirty = wasDirty;
        });

        entityLoader.setOnEntityPostLoad([this](uint64_t uuid, const std::string& meshPath, const std::string& animatorPath)
        {
            auto entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity != entt::null)
            {
                scene::Entity sceneEntity(entity);
                auto& lifecycle = resource::AssetLifecycleManager::instance();

                // The assets of the whole subtree: each entity releases its own when it goes.
                // VK-1590: register this entity's outgoing cross-sector references. The subtree
                // walk is required because sector payloads nest their children in the entity
                // JSON, while this callback fires only for the payload root.
                {
                    auto& registry = scene::EntityRegistry::getRegistry();
                    auto registerSubtree = [&](auto&& self, entt::entity ent) -> void
                    {
                        if (ent == entt::null || !registry.valid(ent)) return;

                        resource::acquireEntityAssets(scene::Entity(ent), lifecycle);

                        if (const auto* uuidComp = registry.try_get<components::UUIDComponent>(ent))
                        {
                            world::SectorRefFieldRegistry::registerEntityReferences(
                                registry, ent, uuidComp->id.getValue(),
                                referenceResolver, refTargetProbeQueue);
                        }

                        if (const auto* childrenComp = registry.try_get<components::ChildrenComponent>(ent))
                        {
                            for (auto child : childrenComp->children)
                            {
                                self(self, child);
                            }
                        }
                    };
                    registerSubtree(registerSubtree, entity);
                }

                if (!meshPath.empty())
                {
                    ::events::scene::MeshDataChangedNotification meshNotif;
                    meshNotif.entity = internal::toHandle(entity);
                    meshNotif.meshPath = meshPath;
                    meshNotif.animatorPath = animatorPath;
                    ::events::EventDispatcher::instance().publish(meshNotif);
                }

                // Create physics bodies for entities with physics components (for play-mode streaming).
                // VK-1746: the root AND every descendant with a RigidBody or a Collider -- this
                // callback fires for the payload root only, so a root-only body left child colliders
                // (a streamed road's chunks) without collision. Each body is then placed at its
                // entity's transform, as PhysicsPlayModeHandler::enterPlayMode places the Play-entry
                // bodies: Add*Command alone creates the body at the world origin.
                auto& physicsRegistry = scene::EntityRegistry::getRegistry();
                auto& physicsDispatcher = ::events::EventDispatcher::instance();
                for (const entt::entity bodyEntity : collectSectorPhysicsBodyEntities(physicsRegistry, entity))
                {
                    if (!physicsRegistry.all_of<components::TransformComponent>(bodyEntity))
                        continue;

                    scene::Entity bodySceneEntity(bodyEntity);
                    // Copies: the commands below run handlers that may touch the registry.
                    const components::TransformComponent transform =
                        bodySceneEntity.getComponent<components::TransformComponent>();
                    const services::EntityHandle bodyHandle = internal::toHandle(bodyEntity);

                    // The collider's mesh fallback is the entity's OWN mesh. For the root this is the
                    // meshPath the loader passed (it resolves the same MeshComponent).
                    std::string bodyMeshPath;
                    if (bodySceneEntity.hasComponent<components::MeshComponent>())
                        bodyMeshPath = bodySceneEntity.getComponent<components::MeshComponent>().meshRef.resolve();

                    auto fillCollider = [&](services::ColliderData& out, const components::ColliderComponent& collider)
                    {
                        switch (collider.shape)
                        {
                        case components::ColliderShape::Box:          out.shape = services::ColliderData::Shape::Box; break;
                        case components::ColliderShape::Sphere:       out.shape = services::ColliderData::Shape::Sphere; break;
                        case components::ColliderShape::Capsule:      out.shape = services::ColliderData::Shape::Capsule; break;
                        case components::ColliderShape::ConvexMesh:   out.shape = services::ColliderData::Shape::ConvexMesh; break;
                        case components::ColliderShape::TriangleMesh: out.shape = services::ColliderData::Shape::TriangleMesh; break;
                        }
                        out.size = collider.size * glm::abs(transform.scale);
                        out.height = collider.height;
                        out.isTrigger = collider.isTrigger;
                        out.offset = collider.offset;
                        out.collisionLayer = collider.collisionLayer;
                        out.submeshIndex = collider.submeshIndex;
                        if (collider.meshRef.isValid())
                            out.meshPath = collider.meshRef.resolve();
                        else if (!bodyMeshPath.empty())
                            out.meshPath = bodyMeshPath;
                    };

                    if (bodySceneEntity.hasComponent<components::RigidBodyComponent>())
                    {
                        const auto& rigidBody = bodySceneEntity.getComponent<components::RigidBodyComponent>();

                        ::events::physics::AddRigidBodyCommand cmd;
                        cmd.entity = bodyHandle;

                        switch (rigidBody.type)
                        {
                        case components::RigidBodyType::Static:   cmd.rigidBody.type = services::RigidBodyData::Type::Static; break;
                        case components::RigidBodyType::Kinematic: cmd.rigidBody.type = services::RigidBodyData::Type::Kinematic; break;
                        default:                                   cmd.rigidBody.type = services::RigidBodyData::Type::Dynamic; break;
                        }
                        cmd.rigidBody.mass = rigidBody.mass;
                        cmd.rigidBody.linearDamping = rigidBody.linearDamping;
                        cmd.rigidBody.angularDamping = rigidBody.angularDamping;

                        // Restore velocity and sleep state from snapshot if available
                        if (const auto* bodyUuid = physicsRegistry.try_get<components::UUIDComponent>(bodyEntity))
                        {
                            auto snapIt = physicsSnapshots.find(bodyUuid->id.getValue());
                            if (snapIt != physicsSnapshots.end())
                            {
                                cmd.rigidBody.linearVelocity = snapIt->second.linearVelocity;
                                cmd.rigidBody.angularVelocity = snapIt->second.angularVelocity;
                                cmd.rigidBody.activateOnAdd = !snapIt->second.wasSleeping;
                                physicsSnapshots.erase(snapIt);
                            }
                        }

                        if (bodySceneEntity.hasComponent<components::ColliderComponent>())
                        {
                            fillCollider(cmd.collider, bodySceneEntity.getComponent<components::ColliderComponent>());
                        }
                        else
                        {
                            cmd.collider.shape = services::ColliderData::Shape::Box;
                            cmd.collider.size = glm::abs(transform.scale);
                        }

                        physicsDispatcher.execute(cmd);
                    }
                    else // a ColliderComponent alone: a static body
                    {
                        ::events::physics::AddColliderCommand cmd;
                        cmd.entity = bodyHandle;
                        fillCollider(cmd.collider, bodySceneEntity.getComponent<components::ColliderComponent>());
                        physicsDispatcher.execute(cmd);
                    }

                    ::events::physics::SetPhysicsPositionCommand positionCmd;
                    positionCmd.entity = bodyHandle;
                    positionCmd.position = transform.position;
                    physicsDispatcher.execute(positionCmd);

                    ::events::physics::SetPhysicsRotationCommand rotationCmd;
                    rotationCmd.entity = bodyHandle;
                    rotationCmd.rotation = math::quatFromEulerDegrees(transform.rotation);
                    physicsDispatcher.execute(rotationCmd);
                }

                // Queue animation state restores (applied after animator init in RuntimeAnimatorSystem).
                // VK-1836: the root and every animated descendant, as captured at unload.
                {
                    auto& animRegistry = scene::EntityRegistry::getRegistry();
                    for (const entt::entity animEntity : collectSectorAnimatedEntities(animRegistry, entity))
                    {
                        const auto* animUuidComp = animRegistry.try_get<components::UUIDComponent>(animEntity);
                        if (!animUuidComp)
                            continue;

                        auto animSnapIt = animationSnapshots.find(animUuidComp->id.getValue());
                        if (animSnapIt == animationSnapshots.end())
                            continue;

                        ::events::animation::snapshot::RestoreAnimationSnapshotCommand animCmd;
                        animCmd.entity = internal::toHandle(animEntity);
                        animCmd.snapshot = std::move(animSnapIt->second);
                        animationSnapshots.erase(animSnapIt);
                        ::events::EventDispatcher::instance().execute(animCmd);
                    }
                }

                // Restore audio playback state from snapshot
                auto audioSnapIt = audioSnapshots.find(uuid);
                if (audioSnapIt != audioSnapshots.end())
                {
                    const auto& snap = audioSnapIt->second;
                    if (snap.wasPlaying && snap.loop && !snap.audioPath.empty())
                    {
                        auto& disp = ::events::EventDispatcher::instance();
                        uint64_t newHandle = 0;

                        if (snap.is3D && sceneEntity.hasComponent<components::AudioSource3DComponent>())
                        {
                            auto& audioComp = sceneEntity.getComponent<components::AudioSource3DComponent>();
                            const auto& transform = sceneEntity.getComponent<components::TransformComponent>();

                            ::events::audio::snapshot::PlayRestoredAudio3DCommand playCmd;
                            playCmd.path = snap.audioPath;
                            playCmd.position = transform.position;
                            playCmd.volume = snap.volume;
                            playCmd.pitch = snap.pitch;
                            playCmd.loop = snap.loop;
                            playCmd.minDistance = audioComp.minDistance;
                            playCmd.maxDistance = audioComp.maxDistance;
                            playCmd.busName = snap.busName;
                            // VK-1513: sourced from the live component, like the distances
                            // above — the component outlives the sector's audio playback.
                            playCmd.priority = audioComp.priority;
                            newHandle = disp.execute(playCmd);

                            audioComp.activeHandle = newHandle;
                            audioComp.isPlaying = true;
                        }
                        else if (!snap.is3D && sceneEntity.hasComponent<components::AudioSource2DComponent>())
                        {
                            auto& audioComp = sceneEntity.getComponent<components::AudioSource2DComponent>();

                            ::events::audio::snapshot::PlayRestoredAudio2DCommand playCmd;
                            playCmd.path = snap.audioPath;
                            playCmd.volume = snap.volume;
                            playCmd.pitch = snap.pitch;
                            playCmd.loop = snap.loop;
                            playCmd.busName = snap.busName;
                            newHandle = disp.execute(playCmd);

                            audioComp.activeHandle = newHandle;
                            audioComp.isPlaying = true;
                        }

                        if (newHandle != 0 && snap.playbackPosition > 0.0f)
                        {
                            ::events::audio::snapshot::SeekAudioCommand seekCmd;
                            seekCmd.handleId = newHandle;
                            seekCmd.seconds = snap.playbackPosition;
                            ::events::EventDispatcher::instance().execute(seekCmd);
                        }
                    }
                    audioSnapshots.erase(audioSnapIt);
                }
            }
        });

        // Publish EntityDeletedNotification before entity is destroyed so
        // AssetLifecycleServiceImpl releases all asset types (mesh, material, audio, VFX, animator).
        // SceneGraphSystem::removeEntity() doesn't publish this — only HierarchyService does.
        // Also remove physics bodies for streamed entities.
        entityLoader.setOnEntityPreDestroy([this](uint64_t entityHandleId)
        {
            services::EntityHandle handle{ entityHandleId };
            auto& dispatcher = ::events::EventDispatcher::instance();

            if (!gameplaySession)
                releaseArrivals(internal::fromHandle(handle));

            internal::detachScripts(internal::collectSubtreeHandles(scene::Entity(internal::fromHandle(handle))));
            // An onDestroy can delete the entity itself.
            if (!internal::isValidHandle(handle, scene::EntityRegistry::getRegistry()))
                return;

            // VK-1746: the payload's descendants got bodies at load too (see the post-load
            // callback), and only the root reaches this callback, so the whole subtree is visited.
            {
                auto& registry = scene::EntityRegistry::getRegistry();
                const auto root = static_cast<entt::entity>(static_cast<uint32_t>(entityHandleId));
                std::vector<entt::entity> bodyEntities = collectSectorPhysicsBodyEntities(registry, root);
                // The root is always asked, components or not, as before VK-1746 (pre-order puts
                // it first when it qualifies).
                if (bodyEntities.empty() || bodyEntities.front() != root)
                    bodyEntities.insert(bodyEntities.begin(), root);
                for (const entt::entity ent : bodyEntities)
                {
                    const services::EntityHandle bodyHandle = internal::toHandle(ent);

                    ::events::physics::HasRigidBodyQuery hasBodyQuery;
                    hasBodyQuery.entity = bodyHandle;
                    if (!dispatcher.query(hasBodyQuery))
                        continue;

                    // Capture velocity and sleep state for dynamic bodies before removal
                    if (registry.valid(ent) && registry.any_of<components::RigidBodyComponent>(ent))
                    {
                        const auto& rb = registry.get<components::RigidBodyComponent>(ent);
                        if (rb.type == components::RigidBodyType::Dynamic)
                        {
                            auto* uuidComp = registry.try_get<components::UUIDComponent>(ent);
                            if (uuidComp)
                            {
                                PhysicsSnapshot snap;

                                ::events::physics::GetLinearVelocityQuery linVelQuery;
                                linVelQuery.entity = bodyHandle;
                                snap.linearVelocity = dispatcher.query(linVelQuery);

                                ::events::physics::GetAngularVelocityQuery angVelQuery;
                                angVelQuery.entity = bodyHandle;
                                snap.angularVelocity = dispatcher.query(angVelQuery);

                                ::events::physics::IsBodySleepingQuery sleepQuery;
                                sleepQuery.entity = bodyHandle;
                                snap.wasSleeping = dispatcher.query(sleepQuery);

                                physicsSnapshots[uuidComp->id.getValue()] = snap;
                            }
                        }
                    }

                    ::events::physics::RemoveRigidBodyCommand removeCmd;
                    removeCmd.entity = bodyHandle;
                    dispatcher.execute(removeCmd);
                }
            }

            // Capture animation state before entity destruction. VK-1836: the root and every
            // animated descendant, keyed by each one's UUID (the restore walks the same subtree).
            {
                auto& reg = scene::EntityRegistry::getRegistry();
                const auto root = static_cast<entt::entity>(static_cast<uint32_t>(entityHandleId));
                for (const entt::entity animEntity : collectSectorAnimatedEntities(reg, root))
                {
                    const auto* uc = reg.try_get<components::UUIDComponent>(animEntity);
                    if (!uc)
                        continue;
                    const uint64_t animUuid = uc->id.getValue();

                    ::events::animation::snapshot::CaptureAnimationSnapshotQuery animQuery;
                    animQuery.entity = internal::toHandle(animEntity);
                    auto animSnap = dispatcher.query(animQuery);
                    if (animSnap.has_value())
                        animationSnapshots[animUuid] = std::move(*animSnap);
                }
            }

            // Capture VFX playback state before entity destruction
            {
                auto ent3 = static_cast<entt::entity>(static_cast<uint32_t>(entityHandleId));
                auto& reg = scene::EntityRegistry::getRegistry();
                if (reg.valid(ent3) && reg.any_of<components::VFXComponent>(ent3))
                {
                    const auto& vfxComp = reg.get<components::VFXComponent>(ent3);
                    if (vfxComp.runtimeInstanceId != 0)
                    {
                        ::events::vfx::snapshot::CaptureVFXSnapshotQuery vfxQuery;
                        vfxQuery.instanceId = vfxComp.runtimeInstanceId;
                        auto vfxSnap = dispatcher.query(vfxQuery);
                        if (vfxSnap.has_value())
                        {
                            auto* uc = reg.try_get<components::UUIDComponent>(ent3);
                            if (uc)
                                vfxSnapshots[uc->id.getValue()] = {
                                    vfxSnap->emissionTime, vfxSnap->spawnAccumulator,
                                    vfxSnap->wasPlaying, vfxSnap->wasActive};
                        }
                    }
                }
            }

            // Capture audio state and fade-out before entity destruction, of every entity of the subtree
            const std::vector<EntityHandle> leavingEntities =
                internal::collectSubtreeHandles(scene::Entity(internal::fromHandle(handle)));
            for (const EntityHandle source : leavingEntities)
            {
                const entt::entity ent4 = internal::fromHandle(source);
                auto& reg4 = scene::EntityRegistry::getRegistry();

                auto captureAudio = [&](auto& audioComp, bool is3D)
                {
                    if (audioComp.activeHandle == 0)
                        return;
                    auto* uc4 = reg4.try_get<components::UUIDComponent>(ent4);
                    if (!uc4)
                        return;

                    AudioSnapshot snap;
                    snap.is3D = is3D;
                    // VK-1520: this captures the AUTHORED pitch/clip, not the variant
                    // and jitter the voice is actually playing. Restoring is gated on
                    // `wasPlaying && loop` below, and variation containers target
                    // one-shots (loop == false), so it is unreachable in practice —
                    // a looped Random container would resume on variant 0 at the
                    // authored pitch after a sector reload.
                    snap.volume = audioComp.volume;
                    snap.pitch = audioComp.pitch;
                    snap.loop = audioComp.loop;
                    snap.busName = audioComp.busName;
                    if (audioComp.audioRef.isValid())
                        snap.audioPath = audioComp.audioRef.resolve();

                    ::events::audio::snapshot::GetAudioPlaybackPositionQuery posQuery;
                    posQuery.handleId = audioComp.activeHandle;
                    snap.playbackPosition = dispatcher.query(posQuery);

                    ::events::audio::snapshot::IsAudioPlayingQuery playQuery;
                    playQuery.handleId = audioComp.activeHandle;
                    snap.wasPlaying = dispatcher.query(playQuery);

                    audioSnapshots[uc4->id.getValue()] = std::move(snap);

                    // Fade-out instead of hard stop
                    ::events::audio::snapshot::FadeOutAudioCommand fadeCmd;
                    fadeCmd.handleId = audioComp.activeHandle;
                    fadeCmd.fadeDurationMs = 300.0f;
                    dispatcher.execute(fadeCmd);

                    audioComp.activeHandle = 0;
                    audioComp.isPlaying = false;
                };

                if (reg4.valid(ent4))
                {
                    if (reg4.all_of<components::AudioSource3DComponent>(ent4))
                        captureAudio(reg4.get<components::AudioSource3DComponent>(ent4), true);
                    if (reg4.all_of<components::AudioSource2DComponent>(ent4))
                        captureAudio(reg4.get<components::AudioSource2DComponent>(ent4), false);
                }
            }

            // For every entity below the root too, as HierarchyService does for a delete.
            // VK-1846: a streamed-out entity is still part of its sector - only a user's delete is
            // an edit of the file.
            for (const EntityHandle leaving : leavingEntities)
            {
                if (!internal::isValidHandle(leaving, scene::EntityRegistry::getRegistry()))
                    continue;
                ::events::scene::EntityDeletedNotification notif;
                notif.entity = leaving;
                notif.streamedOut = true;
                dispatcher.publish(notif);
            }
        });
    }

    void WorldSectorServiceImpl::rebuildGridRuntimes()
    {
        // VK-1599: the runtimes are rebuilt from scratch rather than reconciled. Every caller is a
        // world open/close, where carrying anything over - a tracked sector set, a pending read, a
        // cached blob - would attribute the previous world's state to the new one. That is the same
        // argument drainSectorLoads and clearStreamingResidency already make coord by coord.
        //
        // VK-1845: the same for a running bake, whose results would be recorded in the next world.
        hlodBaker.cancel();

        grids.clear();
        grids.reserve(worldDefinition.grids.size());
        for (const auto& definition : worldDefinition.grids)
        {
            auto runtime = std::make_unique<GridRuntime>();
            runtime->manager.setConfig(definition.sectorConfig);
            runtime->streamer.setConfig(definition.streamingConfig);
            grids.push_back(std::move(runtime));
        }

        // worldDefinition.grids is never empty, but a hand-edited .vfworld reaching load() through
        // some future path must not be able to leave this empty - every accessor indexes grids[0].
        if (grids.empty())
            grids.push_back(std::make_unique<GridRuntime>());

        perGridActions.assign(grids.size(), {});
    }

    void WorldSectorServiceImpl::applyEffectiveStreamingConfig()
    {
        for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
            gridRuntime(gridIndex).streamer.setConfig(getEffectiveStreamingConfig(gridIndex));

        // Take the config back off the PRIMARY streamer: setConfig normalizes, and the HLOD
        // streamer must see the same resolved radii the grid it is bound to is running.
        hlodStreamer.setConfig(primaryRuntime().streamer.getConfig(), worldDefinition.hlodConfig);

        // VK-1600: the config just changed, so the budget-vs-ring verdict may have too.
        prefetchBudgetWarned = false;
        warnIfPrefetchBudgetUndersized();
        restartSettling();
    }

    void WorldSectorServiceImpl::warnIfPrefetchBudgetUndersized()
    {
        // Latched, and evaluated only from applyEffectiveStreamingConfig - i.e. on world load and
        // on any config or session-override edit. Doing this per frame would spam the console for
        // as long as the world stayed open.
        if (prefetchBudgetWarned)
            return;

        const uint64_t budget = aggregateGridBudget(&world::SectorStreamingConfig::maxPrefetchBytes);
        if (budget == 0)
            return; // unlimited: nothing to be undersized against

        // Estimated ring bytes = the annulus between the load and prefetch radii, in sectors,
        // times the mean .vfsector size. Both come from data already in memory, so this costs no
        // file IO. Only the primary grid is measured: it is the one with real content, and a
        // clutter grid's tiny sectors would drag the mean down and hide a genuine shortfall.
        const auto& config = primaryRuntime().streamer.getConfig();
        const float prefetchRadius = world::effectivePrefetchRadius(config);
        const float ringSectors = std::max(
            0.0f, 3.14159265f * (prefetchRadius * prefetchRadius - config.loadRadius * config.loadRadius));
        if (ringSectors < 1.0f)
            return; // no prefetch ring configured, so the budget cannot be too small for it

        uint64_t totalBytes = 0;
        uint64_t sectorCount = 0;
        primaryRuntime().manager.forEachSector([&](const world::WorldSector& sector)
        {
            totalBytes += sector.metadata.estimatedMemory;
            ++sectorCount;
        });
        if (sectorCount == 0 || totalBytes == 0)
            return; // an unbaked or empty world tells us nothing

        const uint64_t meanBytes = totalBytes / sectorCount;
        const uint64_t ringEstimate = static_cast<uint64_t>(ringSectors) * meanBytes;
        if (budget >= ringEstimate)
            return;

        prefetchBudgetWarned = true;
        vfLogWarning(
            "Prefetch budget ({} KB) is below the estimated prefetch ring ({} KB over ~{} sectors). "
            "The pool will refuse the farther half of the ring rather than thrash it, so those "
            "sectors still activate correctly - but they pay a cold file read. Raise "
            "maxPrefetchBytes or shrink prefetchRadius.",
            budget / 1024, ringEstimate / 1024, static_cast<uint64_t>(ringSectors));
    }

    void WorldSectorServiceImpl::resetStreamingSessionState()
    {
        // Every grid: an override belongs to the world it was tuned against, and a streamer left
        // paused across a world change reads as "streaming is broken" whichever grid it is on.
        for (auto& grid : grids)
        {
            grid->streamingConfigOverride.reset();
            grid->streamer.setPaused(false);
        }
        testStreamingCentre.reset(); // VK-1845: a point of the world it was set in
        restartSettling();
    }

    ::events::world::StreamingOverlaySnapshot
    WorldSectorServiceImpl::buildOverlaySnapshot(uint8_t gridIndex, int32_t maxRadius,
                                                 std::vector<::events::world::StreamingOverlayCell>& cells,
                                                 std::vector<::events::world::StreamingOverlaySource>& sources)
    {
        ::events::world::StreamingOverlaySnapshot snapshot;
        if (!worldMode)
            return snapshot; // valid == false; the overlay draws a "no world" line instead

        gridIndex = worldDefinition.clampGridIndex(gridIndex);
        auto& runtime = gridRuntime(gridIndex);
        snapshot.gridIndex = gridIndex;
        snapshot.gridCount = gridCount();
        snapshot.gridName = worldDefinition.grid(gridIndex).name;

        // The STREAMER's copy, not getEffectiveStreamingConfig(). Both name the same config, but
        // only this one has been through normalizeConfig: worldDefinition.streamingConfig is
        // whatever loadWorld read off disk (nothing validates a .vfworld) or whatever a script
        // handed CreateWorldCommand. A world whose file says unloadRadius 5 with loadRadius 8
        // actually evicts at 9, and drawing the raw 5 would put the red unload ring INSIDE the
        // green load ring and size the grid too small to contain the band where eviction really
        // happens - the panel would be wrong about the one thing it exists to show.
        //
        // Deliberately NOT fixed by normalizing worldDefinition.streamingConfig instead: that
        // member is what Save World writes, and resolving it would bake VK-1591's prefetchRadius
        // 0 sentinel into loadRadius on disk.
        const auto& config = runtime.streamer.getConfig();
        const float sectorSize = runtime.manager.getConfig().sectorWorldSize;
        if (!(sectorSize > 0.0f))
            return snapshot;

        // The ticket's ring: unloadRadius + 2, so the band the streamer is about to evict is
        // visible rather than clipped off the edge of the panel.
        //
        // Sanitize in FLOAT first. unloadRadius is only slider-bounded in the editor - a script or
        // plugin SetStreamingConfigCommand can put anything in it, and casting a NaN or an
        // out-of-int32 float is UB rather than a large number. Likewise cap maxRadius below the
        // half-window, or the clamp bounds below invert (std::clamp is UB when lo > hi).
        constexpr int32_t kMaxOverlayRadius = 64;
        const float safeUnload = std::isfinite(config.unloadRadius)
            ? std::clamp(config.unloadRadius, 0.0f, static_cast<float>(kMaxOverlayRadius))
            : 0.0f;
        const int32_t wanted = static_cast<int32_t>(std::ceil(safeUnload)) + 2;
        const int32_t cap = std::clamp(maxRadius, 1, kMaxOverlayRadius);
        const int32_t radius = std::clamp(wanted, 1, cap);

        // lastStreamingOrigin is only written on frames the streaming gate was open. With the gate
        // shut (edit mode without editModeStreaming) the streamer never ran, so fall back to the
        // editor viewport camera - the same position the Sector Grid tab centres on.
        const glm::vec3 origin = (gameplaySession || config.editModeStreaming)
                                     ? lastStreamingOrigin
                                     : cachedCameraPos;

        snapshot.valid = true;
        // Clamp into the addressable sector window before the loop below adds +/- radius to it:
        // a NaN or wildly out-of-range camera position would otherwise overflow the loop bounds.
        {
            const world::SectorCoord raw = runtime.manager.worldPositionToSectorCoord(origin);
            snapshot.center = world::SectorCoord(
                std::clamp(raw.x, world::kMinSectorCoord + radius, world::kMaxSectorCoord - radius),
                std::clamp(raw.z, world::kMinSectorCoord + radius, world::kMaxSectorCoord - radius));
        }
        snapshot.radius = radius;
        snapshot.radiusClamped = wanted > cap;
        snapshot.sectorWorldSize = sectorSize;
        snapshot.loadRadius = config.loadRadius;
        snapshot.prefetchRadius = world::effectivePrefetchRadius(config);
        snapshot.unloadRadius = config.unloadRadius;
        snapshot.overrideActive = runtime.streamingConfigOverride.has_value();
        snapshot.paused = runtime.streamer.isPaused();
        snapshot.burstFramesRemaining = runtime.streamer.getBurstFramesRemaining();

        // clear() keeps capacity, so after the first fill this whole loop allocates nothing.
        cells.clear();
        sources.clear();

        const auto& tiers = worldDefinition.hlodConfig.tiers;
        // VK-1599: HLOD is bound to the primary grid, so a non-primary grid's cells never carry a
        // proxy - reporting one would draw HLOD coverage on a grid that has none.
        const bool hlodEnabled = worldDefinition.hlodConfig.enabled && !tiers.empty() &&
                                 gridIndex == world::kPrimaryGridIndex;

        // z descending so the first row drawn is the northernmost, matching the Sector Grid tab.
        for (int32_t z = snapshot.center.z + radius; z >= snapshot.center.z - radius; --z)
        {
            for (int32_t x = snapshot.center.x - radius; x <= snapshot.center.x + radius; ++x)
            {
                ::events::world::StreamingOverlayCell cell;
                cell.coord = world::SectorCoord(x, z);

                if (const world::WorldSector* sector = runtime.manager.getSector(cell.coord))
                {
                    cell.exists = true;
                    cell.state = sector->state;
                    cell.dirty = sector->dirty;
                }

                if (hlodEnabled)
                {
                    // At most three hash lookups per cell. Deliberately not
                    // world::cellsContainingSector, which returns a freshly allocated vector.
                    for (const auto& tier : tiers)
                    {
                        const auto* proxy =
                            hlodProxyManager.getProxy(world::sectorToCell(cell.coord, tier));
                        if (proxy && (proxy->state == world::HLODProxyState::Loaded ||
                                      proxy->state == world::HLODProxyState::FadingIn))
                        {
                            cell.hlodVisible = true;
                            cell.hlodTier = tier.tier;
                            break;
                        }
                    }
                }

                cells.push_back(cell);
            }
        }

        // Source 0 is the camera the service contributes itself; it is not in streamingSources.
        {
            ::events::world::StreamingOverlaySource cameraSource;
            cameraSource.position = origin;
            cameraSource.isCamera = true;
            sources.push_back(cameraSource);
        }
        {
            std::lock_guard lock(streamingSourcesMutex);
            for (const auto& [id, src] : streamingSources)
            {
                ::events::world::StreamingOverlaySource source;
                source.position = src.position;
                source.radiusMultiplier = src.radiusMultiplier;
                source.priority = src.priority;
                source.targetState = src.targetState;
                sources.push_back(source);
            }
        }

        snapshot.cells = cells.data();
        snapshot.cellCount = static_cast<uint32_t>(cells.size());
        snapshot.sources = sources.data();
        snapshot.sourceCount = static_cast<uint32_t>(sources.size());
        return snapshot;
    }

    void WorldSectorServiceImpl::registerEventHandlers()
    {
        auto& dispatcher = ::events::EventDispatcher::instance();

        dispatcher.registerCommandHandler<::events::world::CreateWorldCommand>(
            [this](const ::events::world::CreateWorldCommand& cmd)
            {
                // VK-1950: the entities of the open world would join the sectors of the new one.
                if (worldMode && !gameplaySession)
                {
                    vfLogError("Cannot create the world '{}': the world '{}' is open. Close it first.", cmd.filePath,
                               currentWorldPath);
                    return false;
                }
                if (!createWorld(cmd.name, cmd.filePath, cmd.sectorConfig, cmd.streamingConfig))
                    return false;
                // VK-1950: the scene file still has every entity that a sector file has now, as it was at the last save.
                if (const std::string scenePath = openScenePath(); !scenePath.empty() && !saveSceneFile(scenePath))
                    vfLogWarning("The world '{}' was created, but the scene file '{}' could not be written. It still has the "
                                 "entities as they were at its last save, and it does not name the new world. Save the "
                                 "scene again.", currentWorldPath, scenePath);
                return true;
            });

        dispatcher.registerCommandHandler<::events::world::SaveWorldCommand>(
            [this](const ::events::world::SaveWorldCommand&) { return saveWorldAndScene(); });

        dispatcher.registerCommandHandler<::events::world::PrepareSceneFileCommand>(
            [this](const ::events::world::PrepareSceneFileCommand&) { return prepareSceneFile(); });

        dispatcher.registerCommandHandler<::events::world::WriteWorldFilesCommand>(
            [this](const ::events::world::WriteWorldFilesCommand&)
            {
                ::events::world::WorldFilesResult result;
                if (!worldMode)
                    return result;
                result.saved = saveWorld(true);
                result.leftOutRoots = prepareSceneFile();
                return result;
            });

        dispatcher.registerCommandHandler<::events::world::LoadWorldCommand>(
            [this](const ::events::world::LoadWorldCommand& cmd)
            {
                // VK-1950: the entities of the open world would join the sectors of the new one.
                if (worldMode && !gameplaySession)
                {
                    vfLogError("Cannot open the world '{}': the world '{}' is open. Close it first.", cmd.filePath,
                               currentWorldPath);
                    return false;
                }
                return loadWorld(cmd.filePath);
            });

        dispatcher.registerCommandHandler<::events::world::LoadSectorCommand>(
            [this](const ::events::world::LoadSectorCommand& cmd)
            {
                return loadSector(cmd.gridIndex, cmd.coord);
            });

        dispatcher.registerCommandHandler<::events::world::UnloadSectorCommand>(
            [this](const ::events::world::UnloadSectorCommand& cmd)
            {
                return unloadSector(cmd.gridIndex, cmd.coord);
            });

        dispatcher.registerCommandHandler<::events::world::ClearWorldCommand>(
            [this](const ::events::world::ClearWorldCommand&)
            {
                if (!worldMode || gameplaySession)
                {
                    clearWorld();
                    return;
                }

                const WorldFileStatus status = worldFileStatus(false);
                const bool sectorsChanged = std::ranges::any_of(
                    status.dirtySectors, [](const auto& coords) { return !coords.empty(); });
                if (sectorsChanged || status.settingsEdited)
                    vfLogWarning("The world '{}' was closed with changes that its files do not have. Its entities in "
                                 "memory stay in the scene with their edits. Deleted entities and changed world "
                                 "settings are back when it opens again.", status.filePath);
                clearWorld();
                closedWorldPath = status.filePath;
            });

        // ---- VK-1599: named runtime grids ----
        dispatcher.registerQueryHandler<::events::world::GetWorldGridsQuery>(
            [this](const ::events::world::GetWorldGridsQuery&)
            {
                std::vector<::events::world::WorldGridInfo> out;
                out.reserve(worldDefinition.grids.size());

                for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
                {
                    ::events::world::WorldGridInfo info;
                    info.gridIndex = gridIndex;
                    info.name = worldDefinition.grid(gridIndex).name;
                    info.sectorConfig = worldDefinition.grid(gridIndex).sectorConfig;
                    info.drivesWorldSystems = (gridIndex == world::kPrimaryGridIndex);

                    gridRuntime(gridIndex).manager.forEachSector([&info](const world::WorldSector& sector)
                    {
                        ++info.sectorCount;
                        if (sector.state == world::SectorState::Loaded)
                            ++info.loadedSectorCount;
                    });

                    out.push_back(std::move(info));
                }
                return out;
            });

        dispatcher.registerCommandHandler<::events::world::AddWorldGridCommand>(
            [this](const ::events::world::AddWorldGridCommand& cmd) -> uint8_t
            {
                if (!worldMode)
                    return world::kMaxGrids;
                return addGrid(cmd.name, cmd.sectorConfig, cmd.streamingConfig);
            });

        dispatcher.registerCommandHandler<::events::world::RemoveWorldGridCommand>(
            [this](const ::events::world::RemoveWorldGridCommand& cmd) -> std::string
            {
                if (!worldMode)
                    return "No world is open.";
                return removeGrid(cmd.gridIndex);
            });

        dispatcher.registerCommandHandler<::events::world::SetWorldGridCommand>(
            [this](const ::events::world::SetWorldGridCommand& cmd) -> bool
            {
                if (!worldMode || cmd.gridIndex >= gridCount())
                    return false;

                auto& definition = worldDefinition.grid(cmd.gridIndex);
                world::SectorConfig requested = cmd.sectorConfig;
                world::sanitizeSectorConfig(requested);

                const bool sizeChanged =
                    std::abs(requested.sectorWorldSize - definition.sectorConfig.sectorWorldSize) >= 0.001f ||
                    requested.tilesPerSector != definition.sectorConfig.tilesPerSector;

                if (sizeChanged)
                {
                    if (const std::string refusal = resizeRefusal(cmd.gridIndex); !refusal.empty())
                    {
                        vfLogError("The cell size of world grid {} cannot change: {}.",
                                   static_cast<int>(cmd.gridIndex), refusal);
                        return false;
                    }
                }

                if (!cmd.name.empty())
                    definition.name = cmd.name;
                worldSettingsEdited = true;

                if (sizeChanged)
                {
                    resizeGrid(cmd.gridIndex, requested);
                    drainPendingSectorAssignments(); // the caller may ask for the sectors next
                    if (cmd.gridIndex == world::kPrimaryGridIndex)
                        announceResizedGrid();
                    return true;
                }

                definition.sectorConfig = requested;
                // The manager owns the live copy; the streamer reads the size through it, so this
                // is the only push needed.
                gridRuntime(cmd.gridIndex).manager.setConfig(definition.sectorConfig);
                restartSettling();
                return true;
            });

        // VK-1598
        dispatcher.registerQueryHandler<::events::world::PreviewRepartitionQuery>(
            [this](const ::events::world::PreviewRepartitionQuery& q)
            {
                return previewRepartition(q.gridIndex, q.sectorConfig);
            });

        dispatcher.registerCommandHandler<::events::world::ApplyRepartitionCommand>(
            [this](const ::events::world::ApplyRepartitionCommand& cmd)
            {
                return applyRepartition(cmd.gridIndex, cmd.sectorConfig);
            });

        dispatcher.registerCommandHandler<::events::world::ConvertWorldToFlatCommand>(
            [this](const ::events::world::ConvertWorldToFlatCommand&)
            {
                return convertWorldToFlat();
            });

        dispatcher.registerCommandHandler<::events::world::UpdateWorldStreamingCommand>(
            [this](const ::events::world::UpdateWorldStreamingCommand&)
            {
                update();
            });

        dispatcher.registerQueryHandler<::events::world::GetSectorAtPositionQuery>(
            [this](const ::events::world::GetSectorAtPositionQuery& q)
                -> std::optional<world::SectorCoord>
            {
                if (!worldMode) return std::nullopt;
                return gridRuntime(q.gridIndex).manager.worldPositionToSectorCoord(q.position);
            });

        dispatcher.registerQueryHandler<::events::world::GetSectorStateQuery>(
            [this](const ::events::world::GetSectorStateQuery& q) -> world::SectorState
            {
                const auto* sector = gridRuntime(q.gridIndex).manager.getSector(q.coord);
                if (!sector) return world::SectorState::Unloaded;
                return sector->state;
            });

        dispatcher.registerQueryHandler<::events::world::DoesSectorExistQuery>(
            [this](const ::events::world::DoesSectorExistQuery& q)
            {
                const auto* sector = gridRuntime(q.gridIndex).manager.getSector(q.coord);
                return sector != nullptr && !sector->filePath.empty();
            });

        dispatcher.registerQueryHandler<::events::world::IsWorldModeQuery>(
            [this](const ::events::world::IsWorldModeQuery&) -> bool
            {
                // Explicit -> bool: without it the deduced return type is std::atomic<bool>,
                // which is not copyable.
                return worldMode;
            });

        // The EFFECTIVE config - what the streamer is actually running, session override included.
        // VK-1595: the editor's persistent sliders must NOT seed from this, or an active override
        // would be copied into worldDefinition on the next drag. They use
        // GetPersistedStreamingConfigQuery below.
        dispatcher.registerQueryHandler<::events::world::GetWorldStreamingStatsQuery>(
            [this](const ::events::world::GetWorldStreamingStatsQuery& q)
            {
                return gridRuntime(q.gridIndex).streamer.getConfig();
            });

        // VK-1595: the world's own config, i.e. exactly what Save World will write.
        dispatcher.registerQueryHandler<::events::world::GetPersistedStreamingConfigQuery>(
            [this](const ::events::world::GetPersistedStreamingConfigQuery& q)
            {
                return worldDefinition.grid(q.gridIndex).streamingConfig;
            });

        // VK-1591: prefetch-ring residency for the streaming overlay. `bytes` is EXACT (the raw
        // .vfsector bytes held), unlike SectorMetadata::estimatedMemory, which is the on-disk
        // header figure.
        dispatcher.registerQueryHandler<::events::world::GetSectorPrefetchStatsQuery>(
            [this](const ::events::world::GetSectorPrefetchStatsQuery&)
            {
                // VK-1599: aggregated across every grid. The prefetch ring is a memory readout
                // and memory is a whole-process resource, so a per-grid figure would understate
                // what the world is actually holding.
                //
                // VK-1600 review: byteCap goes through aggregateGridBudget, NOT a plain sum. Since
                // VK-1600 the cap is enforced by one shared pool whose capacity is exactly what
                // aggregateGridBudget returns - and that function short-circuits to 0 (unlimited)
                // the moment ANY grid declares 0, because a grid that opted out of a bound cannot
                // be bounded by its neighbours' numbers. Summing here reported a finite ceiling
                // that nothing was enforcing: the panel drew a bar filling toward "cap reached"
                // while prefetchPoolCap, read from the pool three lines below, said unlimited.
                ::events::world::SectorPrefetchStats stats;
                stats.byteCap = aggregateGridBudget(&world::SectorStreamingConfig::maxPrefetchBytes);
                for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
                {
                    const auto& runtime = gridRuntime(gridIndex);
                    stats.bytes += runtime.prefetchedBytes;
                    stats.burstFramesRemaining = std::max(
                        stats.burstFramesRemaining, runtime.streamer.getBurstFramesRemaining()); // VK-1593
                    runtime.manager.forEachSector([&stats](const world::WorldSector& sector)
                    {
                        if (sector.state == world::SectorState::Prefetched)
                            ++stats.prefetchedSectors;
                        else if (sector.state == world::SectorState::Prefetching)
                            ++stats.prefetchingSectors;
                    });
                }

                // VK-1600: the pools are shared across every grid, so these are read once
                // OUTSIDE the loop - summing them per grid would multiply a whole-world figure
                // by the grid count.
                stats.prefetchPoolBytes = prefetchPool.residentCost();
                stats.prefetchPoolCap = prefetchPool.capacity();
                stats.prefetchEvictions = prefetchPool.evictionCount();
                stats.hlodProxyBytes = hlodProxyPool.residentCost();
                stats.hlodProxyCap = hlodProxyPool.capacity();
                stats.hlodEvictions = hlodProxyPool.evictionCount();
                stats.loadedSectors = static_cast<uint32_t>(loadedSectorPool.residentCost());
                stats.loadedSectorCap = static_cast<uint32_t>(loadedSectorPool.capacity());
                stats.loadedSectorEvictions = loadedSectorPool.evictionCount();
                return stats;
            });

        dispatcher.registerQueryHandler<::events::world::GetSectorConfigQuery>(
            [this](const ::events::world::GetSectorConfigQuery& q)
            {
                return gridRuntime(q.gridIndex).manager.getConfig();
            });

        dispatcher.registerQueryHandler<::events::world::GetLoadedSectorCoordsQuery>(
            [this](const ::events::world::GetLoadedSectorCoordsQuery& q)
            {
                std::vector<world::SectorCoord> result;
                gridRuntime(q.gridIndex).manager.forEachSector([&](const world::WorldSector& sector)
                {
                    // VK-1591: deliberately NOT extended to Prefetching/Prefetched. Callers of
                    // this query expect sectors whose entities exist or are about to.
                    if (sector.state == world::SectorState::Loaded ||
                        sector.state == world::SectorState::Loading)
                    {
                        result.push_back(sector.coord);
                    }
                });
                return result;
            });

        dispatcher.registerQueryHandler<::events::world::GetAllSectorCoordsQuery>(
            [this](const ::events::world::GetAllSectorCoordsQuery& q)
            {
                std::vector<world::SectorCoord> result;
                gridRuntime(q.gridIndex).manager.forEachSector([&](const world::WorldSector& sector)
                {
                    result.push_back(sector.coord);
                });
                return result;
            });

        dispatcher.registerCommandHandler<::events::world::SetSectorDataLayerCommand>(
            [this](const ::events::world::SetSectorDataLayerCommand& cmd) -> bool
            {
                if (!worldMode || cmd.layerName.empty()) return false;
                auto* sector = gridRuntime(cmd.gridIndex).manager.getSector(cmd.coord);
                if (!sector) return false;
                if (!world::canMutateDataLayers(*sector)) return false;

                sector->dataLayers[cmd.layerName] = cmd.data;
                // Edit-mode only dirty: a dirty sector is never auto-unloaded by the streamer, so
                // dirtying in play mode would pin it forever.
                //
                // VK-1596: the old note here claimed play-mode writes "live in memory until an
                // editor-mode save". They do not. Leaving play runs sectorManager.clear() (see the
                // EditorModeChangedNotification handler below), which destroys every WorldSector
                // and every dataLayers map with it - so a play-mode write is lost at Stop, not
                // merely unsaved. The editor blocks layer editing in play mode for that reason.
                if (!gameplaySession)
                    sector->dirty = true;
                return true;
            });

        dispatcher.registerCommandHandler<::events::world::RemoveSectorDataLayerCommand>(
            [this](const ::events::world::RemoveSectorDataLayerCommand& cmd) -> bool
            {
                if (!worldMode) return false;
                auto* sector = gridRuntime(cmd.gridIndex).manager.getSector(cmd.coord);
                if (!sector) return false;
                if (!world::canMutateDataLayers(*sector)) return false;

                if (sector->dataLayers.erase(cmd.layerName) == 0)
                    return false;
                if (!gameplaySession)
                    sector->dirty = true;
                return true;
            });

        dispatcher.registerQueryHandler<::events::world::GetSectorDataLayerQuery>(
            [this](const ::events::world::GetSectorDataLayerQuery& q)
                -> std::optional<std::vector<uint8_t>>
            {
                const auto* sector = gridRuntime(q.gridIndex).manager.getSector(q.coord);
                if (!sector) return std::nullopt;

                auto it = sector->dataLayers.find(q.layerName);
                if (it == sector->dataLayers.end()) return std::nullopt;
                return it->second;
            });

        // VK-1596: everything the editor's Data Layers tab shows, in one poll. Built by value -
        // see the note on the query - and only over Loaded sectors.
        dispatcher.registerQueryHandler<::events::world::GetDataLayersSummaryQuery>(
            [this](const ::events::world::GetDataLayersSummaryQuery& q)
            {
                // VK-1599: ONE grid - see the note on the query. The editor's grid selector picks
                // it, and every write the Data Layers tab makes carries the same index, so the
                // coords in `loadedSectors` and the sectors those writes reach are the same set.
                world::DataLayerInventory inventory;
                if (worldMode)
                    world::summarizeDataLayers(gridRuntime(q.gridIndex).manager, inventory);
                return inventory;
            });

        dispatcher.registerQueryHandler<::events::world::GetSectorReadinessQuery>(
            [this](const ::events::world::GetSectorReadinessQuery& q)
                -> ::events::world::SectorReadiness
            {
                ::events::world::SectorReadiness readiness;
                const auto* sector = gridRuntime(q.gridIndex).manager.getSector(q.coord);
                if (!sector)
                    return readiness;

                readiness.state = sector->state;
                readiness.fileLoadPending = gridRuntime(q.gridIndex).pendingAsyncLoads.contains(q.coord);
                readiness.entitySpawnsPending = entityLoader.hasPendingLoadsForSector(q.gridIndex, q.coord);
                readiness.entityCount = static_cast<uint32_t>(sector->entityUUIDs.size());
                return readiness;
            });

        dispatcher.registerCommandHandler<::events::world::SetSectorDebugDrawCommand>(
            [this](const ::events::world::SetSectorDebugDrawCommand& cmd)
            {
                debugDrawSectors = cmd.enabled;
            });

        dispatcher.registerQueryHandler<::events::world::GetSectorDebugDrawQuery>(
            [this](const ::events::world::GetSectorDebugDrawQuery&)
            {
                return debugDrawSectors;
            });

        // The PERSISTED config - this is the one Save World writes.
        // VK-1595: it no longer borrows the streamer as its validator, because with a session
        // override installed the streamer is running something else entirely.
        //
        // SANITIZE, never normalize. normalizeStreamingConfig RESOLVES the prefetchRadius == 0
        // sentinel into a literal loadRadius, and this object is the one that gets serialized - so
        // normalizing here wrote the resolved value into the .vfworld and permanently detached the
        // prefetch ring from later loadRadius edits, which is exactly what writeStreamingConfig
        // round-trips the sentinel verbatim to prevent. Dragging any unrelated slider was enough to
        // trigger it. The streamer still normalizes its own copy in setConfig, so what actually
        // runs is unchanged.
        dispatcher.registerCommandHandler<::events::world::SetStreamingConfigCommand>(
            [this](const ::events::world::SetStreamingConfigCommand& cmd)
            {
                if (!worldMode) return;
                auto& persisted = worldDefinition.grid(cmd.gridIndex).streamingConfig;
                persisted = cmd.config;
                world::sanitizeStreamingConfig(persisted);
                worldSettingsEdited = true;
                applyEffectiveStreamingConfig(); // an active override still wins
            });

        // ---- VK-1595: session override (never persisted) ----
        dispatcher.registerCommandHandler<::events::world::SetStreamingConfigOverrideCommand>(
            [this](const ::events::world::SetStreamingConfigOverrideCommand& cmd)
            {
                if (!worldMode) return;
                world::SectorStreamingConfig normalized = cmd.config;
                world::sanitizeStreamingConfig(normalized); // VK-1845: as a persisted config; normalize clamps radii only
                world::normalizeStreamingConfig(normalized);
                gridRuntime(cmd.gridIndex).streamingConfigOverride = normalized;
                applyEffectiveStreamingConfig();
            });

        dispatcher.registerCommandHandler<::events::world::ClearStreamingConfigOverrideCommand>(
            [this](const ::events::world::ClearStreamingConfigOverrideCommand& cmd)
            {
                auto& sessionOverride = gridRuntime(cmd.gridIndex).streamingConfigOverride;
                if (!sessionOverride.has_value()) return;
                sessionOverride.reset();
                // Snap the streamers back onto the world's own config in the same frame, so
                // "clear" is observable immediately rather than at the next config edit.
                applyEffectiveStreamingConfig();
            });

        dispatcher.registerQueryHandler<::events::world::GetStreamingConfigOverrideQuery>(
            [this](const ::events::world::GetStreamingConfigOverrideQuery& q)
            {
                return gridRuntime(q.gridIndex).streamingConfigOverride;
            });

        // ---- VK-1595: freeze / single-step ----
        dispatcher.registerCommandHandler<::events::world::SetStreamingPausedCommand>(
            [this](const ::events::world::SetStreamingPausedCommand& cmd)
            {
                // VK-1599: every grid at once. The freeze exists to inspect one decision pass;
                // letting one grid run while another is frozen would show a handoff mid-flight and
                // defeat the tool.
                for (auto& grid : grids)
                    grid->streamer.setPaused(cmd.paused);
                restartSettling();
            });

        dispatcher.registerCommandHandler<::events::world::StepStreamingFrameCommand>(
            [this](const ::events::world::StepStreamingFrameCommand&)
            {
                for (auto& grid : grids)
                    grid->streamer.requestStep();
                restartSettling();
            });

        dispatcher.registerQueryHandler<::events::world::GetStreamingPausedQuery>(
            [this](const ::events::world::GetStreamingPausedQuery&)
            {
                // Pause is applied to every grid together, so the primary grid speaks for all.
                return primaryRuntime().streamer.isPaused();
            });

        // ---- VK-1595: in-viewport overlay ----
        dispatcher.registerCommandHandler<::events::world::SetStreamingOverlayVisibleCommand>(
            [this](const ::events::world::SetStreamingOverlayVisibleCommand& cmd)
            {
                streamingOverlayVisible = cmd.visible;
            });

        dispatcher.registerQueryHandler<::events::world::GetStreamingOverlayVisibleQuery>(
            [this](const ::events::world::GetStreamingOverlayVisibleQuery&)
            {
                return streamingOverlayVisible;
            });

        dispatcher.registerQueryHandler<::events::world::GetStreamingOverlaySnapshotQuery>(
            [this](const ::events::world::GetStreamingOverlaySnapshotQuery& query)
            {
                return buildOverlaySnapshot(query.gridIndex, query.maxRadius, overlayCells, overlaySources);
            });

        // VK-1818: the same ring for a caller that keeps the result, so it owns its cells and sources.
        dispatcher.registerQueryHandler<::events::world::GetStreamingRingQuery>(
            [this](const ::events::world::GetStreamingRingQuery& query)
            {
                ::events::world::StreamingRing ring;
                ring.summary = buildOverlaySnapshot(query.gridIndex, query.maxRadius, ring.cells, ring.sources);
                ring.summary.cells = nullptr;
                ring.summary.sources = nullptr;
                return ring;
            });

        dispatcher.registerCommandHandler<::events::world::MarkEntitySectorDirtyCommand>(
            [this](const ::events::world::MarkEntitySectorDirtyCommand& cmd)
            {
                // Edit-mode only: play-mode dirty sectors are pinned (never auto-unloaded)
                if (!worldMode || gameplaySession) return;
                // VK-1599: the entity lives on exactly one grid; resolve it rather than assuming
                // the primary, or an edit to a clutter-grid entity would silently not be saved.
                const uint8_t gridIndex = findEntityGrid(cmd.entityUUID);
                if (gridIndex >= gridCount()) return;

                auto& manager = gridRuntime(gridIndex).manager;
                const auto coord = manager.getEntitySector(cmd.entityUUID);
                if (auto* sector = manager.getSector(coord))
                    sector->dirty = true;
            });

        dispatcher.registerCommandHandler<::events::world::RegisterStreamingSourceCommand>(
            [this](const ::events::world::RegisterStreamingSourceCommand& cmd) -> uint32_t
            {
                // VK-1589: no world, no source. Registering outside world mode used to hand out a
                // live id that no cleanup path could reach (both the mode-change clear and the
                // entity-delete sweep are worldMode-gated), and it contradicted the documented
                // script contract "returns 0 if no sector world is active".
                if (!worldMode)
                    return 0;

                std::lock_guard lock(streamingSourcesMutex);
                uint32_t id = nextStreamingSourceId++;
                world::StreamingSource source;
                source.position = cmd.position;
                source.radiusMultiplier = cmd.radiusMultiplier;
                source.priority = cmd.priority;
                source.targetState = cmd.targetState; // VK-1591
                source.id = id;
                streamingSources[id] = source;
                if (cmd.ownerEntityUUID != 0)
                    streamingSourceOwners[id] = cmd.ownerEntityUUID;
                return id;
            });

        dispatcher.registerCommandHandler<::events::world::UnregisterStreamingSourceCommand>(
            [this](const ::events::world::UnregisterStreamingSourceCommand& cmd)
            {
                std::lock_guard lock(streamingSourcesMutex);
                streamingSources.erase(cmd.sourceId);
                streamingSourceOwners.erase(cmd.sourceId);
            });

        dispatcher.registerCommandHandler<::events::world::UpdateStreamingSourcePositionCommand>(
            [this](const ::events::world::UpdateStreamingSourcePositionCommand& cmd)
            {
                std::lock_guard lock(streamingSourcesMutex);
                auto it = streamingSources.find(cmd.sourceId);
                if (it != streamingSources.end())
                    it->second.position = cmd.position;
            });

        dispatcher.registerQueryHandler<::events::world::IsStreamingSourceValidQuery>(
            [this](const ::events::world::IsStreamingSourceValidQuery& query) -> bool
            {
                std::lock_guard lock(streamingSourcesMutex);
                return streamingSources.contains(query.sourceId);
            });

        // HLOD commands/queries
        dispatcher.registerCommandHandler<::events::world::hlod::GenerateHLODCommand>(
            [this](const ::events::world::hlod::GenerateHLODCommand& cmd) -> bool
            {
                return generateSectorHLOD(cmd.coord, cmd.tier);
            });

        dispatcher.registerCommandHandler<::events::world::hlod::SetHLODConfigCommand>(
            [this](const ::events::world::hlod::SetHLODConfigCommand& cmd)
            {
                if (cmd.config.enabled && !worldDefinition.hlodConfig.enabled && !gameplaySession)
                    hlodRegenQueue.assign(worldDefinition.staleHlodCells.begin(), worldDefinition.staleHlodCells.end());
                worldDefinition.hlodConfig = cmd.config;
                worldSettingsEdited = worldMode;
                applyEffectiveStreamingConfig(); // VK-1595: honour an active session override
            });

        dispatcher.registerQueryHandler<::events::world::hlod::GetHLODConfigQuery>(
            [this](const ::events::world::hlod::GetHLODConfigQuery&)
            {
                return worldDefinition.hlodConfig;
            });

        dispatcher.registerQueryHandler<::events::world::hlod::IsHLODGeneratedQuery>(
            [this](const ::events::world::hlod::IsHLODGeneratedQuery& query) -> bool
            {
                // HLOD is bound to the primary grid (see beginSectorActivation).
                const auto* sector = primaryRuntime().manager.getSector(query.coord);
                return sector && !sector->hlodFilePath.empty();
            });

        // VK-1848: status of one cell, at any tier. "No bake" (unknown cell or tier, no world open)
        // is a normal answer: the coord echoed back with generated == false.
        dispatcher.registerQueryHandler<::events::world::hlod::GetHLODStatusQuery>(
            [this](const ::events::world::hlod::GetHLODStatusQuery& query) -> world::HLODProxyInfo
            {
                world::HLODProxyInfo info;
                info.cellCoord = query.coord;

                const auto* tierConfig = findHLODTier(query.coord.tier);
                if (!tierConfig)
                    return info;

                info.hlodFilePath = resolveHLODCellPath(query.coord, *tierConfig);
                info.generated = !info.hlodFilePath.empty();
                if (!info.generated)
                    return info;
                info.stale = worldDefinition.staleHlodCells.contains(query.coord);

                // The service keeps only the path; bounds and counts live in the file's header.
                // readHeader checks the magic but not the version.
                world::HLODFileHeader header;
                if (world::HLODSerialization::readHeader(info.hlodFilePath, header) &&
                    header.version == world::HLOD_FORMAT_VERSION)
                {
                    info.bounds.min = glm::vec3(header.aabbMinX, header.aabbMinY, header.aabbMinZ);
                    info.bounds.max = glm::vec3(header.aabbMaxX, header.aabbMaxY, header.aabbMaxZ);
                    info.totalVertices = header.totalVertexCount;
                    info.totalIndices = header.totalIndexCount;
                    info.submeshCount = header.submeshCount;
                }
                return info;
            });

        dispatcher.registerQueryHandler<::events::world::hlod::GetStaleHLODCountQuery>(
            [this](const ::events::world::hlod::GetStaleHLODCountQuery&)
            {
                return worldMode ? static_cast<uint32_t>(worldDefinition.staleHlodCells.size()) : 0u;
            });

        // VK-1594: bakes every configured tier, asynchronously. Returns whether the bake STARTED.
        dispatcher.registerCommandHandler<::events::world::hlod::GenerateAllHLODCommand>(
            [this](const ::events::world::hlod::GenerateAllHLODCommand& cmd) -> bool
            {
                return beginHLODBake(cmd.missingOnly);
            });

        dispatcher.registerCommandHandler<::events::world::hlod::CancelHLODBakeCommand>(
            [this](const ::events::world::hlod::CancelHLODBakeCommand&)
            {
                hlodBaker.cancel();
            });

        dispatcher.registerQueryHandler<::events::world::hlod::GetHLODBakeProgressQuery>(
            [this](const ::events::world::hlod::GetHLODBakeProgressQuery&)
            {
                return hlodBaker.getProgress();
            });

        dispatcher.registerCommandHandler<::events::world::hlod::InvalidateHLODCommand>(
            [this](const ::events::world::hlod::InvalidateHLODCommand& cmd)
            {
                if (const char* refusal = saveRefusal()) // VK-1845: see beginHLODBake
                {
                    vfLogError("Cannot invalidate the HLOD of sector ({},{}): {}", cmd.coord.x, cmd.coord.z, refusal);
                    return;
                }
                markHLODStale(cmd.coord);
            });

        dispatcher.registerQueryHandler<::events::vfx::snapshot::GetVFXSnapshotQuery>(
            [this](const ::events::vfx::snapshot::GetVFXSnapshotQuery& query)
                -> std::optional<::events::vfx::snapshot::VFXPlaybackSnapshot>
            {
                auto it = vfxSnapshots.find(query.entityUUID);
                if (it == vfxSnapshots.end())
                    return std::nullopt;
                ::events::vfx::snapshot::VFXPlaybackSnapshot snap;
                snap.emissionTime = it->second.emissionTime;
                snap.spawnAccumulator = it->second.spawnAccumulator;
                snap.wasPlaying = it->second.wasPlaying;
                snap.wasActive = it->second.wasActive;
                vfxSnapshots.erase(it);
                return snap;
            });

        // Handle play/stop transitions — snapshot restore creates new entity handles
        editorModeChangedToken = dispatcher.subscribe<::events::editor::EditorModeChangedNotification>(
            [this](const ::events::editor::EditorModeChangedNotification& notif)
            {
                // VK-1846: before the worldMode gate - the Runtime announces Play while its scene,
                // and so its world, is still loading. VK-1865: it is the service's only play flag, so
                // a world that opens after this streams as Play, and a Stop with no world open ends it.
                gameplaySession = (notif.currentMode == services::EditorMode::Play);

                // VK-1889: also before the gate - a script may have loaded a scene without a world, and
                // Stop must still give the edited world its unsaved entities back.
                if (gameplaySession)
                {
                    writeRebakes(); // Play may end with the editor

                    // VK-1846: entities still waiting for a sector are queued again after Stop.
                    stashPendingSectorAssignments();
                    savedUnsavedSectorEntities = std::exchange(unsavedSectorEntities, {});
                    savedWorldSettingsEdited = std::exchange(worldSettingsEdited, false); // VK-1845
                    // Never the world of an earlier Play: this one may start in a scene without a world.
                    savedWorldDefinition = {};
                    savedWorldPath.clear();
                    editedSectors.clear();
                    interruptedUnloads.clear();
                    interruptedSubtrees.clear();
                    stoppedOverrides.clear();
                }
                else
                {
                    unsavedSectorEntities = std::exchange(savedUnsavedSectorEntities, {});
                    worldSettingsEdited = savedWorldSettingsEdited; // loadWorld needs the saved one again
                    playRestorePending = true; // VK-1846: the snapshot restore reloads the world
                }

                if (!worldMode) return;
                restartSettling(); // VK-1845

                if (notif.currentMode == services::EditorMode::Play)
                {
                    // VK-1594: a bake is an edit-mode authoring action. Entering play mode stops
                    // it rather than letting workers keep chewing through sector files while the
                    // game runs (and while savedWorldDefinition is swapped out underneath).
                    hlodBaker.cancel();

                    // VK-1589: start the session with no gameplay sources, symmetric with the
                    // Edit branch below. Anything registered in edit mode (a nav invoker, a
                    // leftover) must not pin sectors for the play session.
                    clearStreamingSources();

                    // VK-1845: component edits set no dirty flag, and a clean sector is read from its file below.
                    refreshDirtyFromContent();

                    // Entering play mode — simulate runtime: unload all sectors so they
                    // stream in based on camera distance (like a fresh world load)
                    savedWorldDefinition = worldDefinition;
                    savedWorldPath = currentWorldPath;
                    for (const auto& grid : grids)
                    {
                        editedSectors.push_back(grid->manager);
                        // An entity that failed to spawn is listed but was never alive, and
                        // editedWorldIsBack must not wait for it.
                        editedSectors.back().forEachSector([](world::WorldSector& sector)
                        {
                            if (sector.state != world::SectorState::Loaded)
                                return;
                            std::erase_if(sector.entityUUIDs, [](uint64_t uuid)
                                          { return scene::EntityRegistry::findByUUID(uuid) == entt::null; });
                        });
                    }
                    // VK-1591: every sector is force-reset to Unloaded below, so any cached blob
                    // would be orphaned. The drain is a correctness fix beyond the prefetch ring:
                    // a Loading future still in flight would otherwise land in a later poll and
                    // spawn the edit-mode sector's entities into the play scene.
                    // VK-1592: must go through drainSectorLoads - a request still queued in the
                    // scheduler has no worker behind it, so a bare AsyncLoadQueue::drain() would
                    // block on a promise nobody will ever satisfy. HLOD proxies deliberately
                    // survive the mode change, so their in-flight reads are left alone.
                    drainSectorLoads();
                    clearStreamingResidency();

                    // An unload that is under way ends now, and is done again after Stop: the scene from before Play
                    // has these entities.
                    for (const auto& unload : entityLoader.getPendingUnloads())
                    {
                        releaseArrivals(scene::EntityRegistry::findByUUID(unload.uuid));
                        if (interruptedUnloads.empty() || interruptedUnloads.back().gridIndex != unload.gridIndex ||
                            interruptedUnloads.back().coord != unload.coord)
                            interruptedUnloads.push_back({unload.gridIndex, unload.coord, {}});
                        interruptedUnloads.back().uuids.push_back(unload.uuid);
                    }
                    finishEntityUnloads();
                    interruptedSubtrees = std::exchange(unloadingSubtrees, {});
                    entityLoader.clear();

                    // The file lacks this sector's unsaved edits. Reading it would drop a new prefab,
                    // bring a deleted entity back, and so on, so the sector stays resident as it is.
                    const auto keepsEdits = [](const world::WorldSector& sector)
                    {
                        return sector.state == world::SectorState::Loaded &&
                               (sector.dirty || sector.filePath.empty());
                    };

                    // Remove the sector entities from the scene, dynamic ones too: a shipped game starts without
                    // them (VK-1950). Not those that never stream (VK-1845: a camera added after the assignment
                    // went with its sector). Also what a sector that still loads has spawned by now.
                    // VK-1599: every grid - a clutter-grid entity is just as resident as a
                    // landmark, and leaving it behind would double it when the grid re-streams.
                    for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
                    {
                        gridRuntime(gridIndex).manager.forEachSector([&](world::WorldSector& sector)
                        {
                            if (sector.state != world::SectorState::Loaded &&
                                sector.state != world::SectorState::Loading)
                                return;

                            if (keepsEdits(sector)) // VK-1846
                                return;

                            std::vector<uint64_t> streamingUUIDs;

                            for (uint64_t uuid : sector.entityUUIDs)
                            {
                                const auto ent = scene::EntityRegistry::findByUUID(uuid);
                                if (ent != entt::null &&
                                    !world::neverStreams(world::readEntityStreamingTraits(scene::Entity(ent))))
                                    streamingUUIDs.push_back(uuid);
                            }

                            entityLoader.queueSectorUnload(gridIndex, sector.coord, streamingUUIDs);
                        });
                    }

                    entityLoader.flush(*sceneGraph);

                    for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
                    {
                        auto& grid = gridRuntime(gridIndex);
                        std::vector<world::SectorCoord> residentSectors;
                        grid.manager.forEachSector([&](world::WorldSector& sector)
                        {
                            if (keepsEdits(sector))
                            {
                                // Dirty, so no streamer unloads it in Play.
                                residentSectors.push_back(sector.coord);
                                return;
                            }
                            sector.entityUUIDs.clear();
                            sector.state = world::SectorState::Unloaded;
                        });
                        for (const auto& coord : residentSectors)
                            activateResidentSector(gridIndex, coord);

                        // Sector states changed wholesale — reseed the streamer's tracking
                        grid.streamer.setEnabled(true);
                    }
                    // VK-1845: try every file again. The streamer is seeded anew, so an old failure says nothing.
                    for (auto& grid : grids)
                    {
                        grid->failedLoads.clear();
                        grid->unreadableSectors.clear();
                    }
                    // VK-1595: and drop the freeze with them. Pause promises "resume from exactly
                    // where you froze", but every saved sector was just force-reset to Unloaded above,
                    // so there is nothing left to resume into - a streamer still paused here would
                    // leave play mode staring at a completely empty world, with the only cure
                    // buried in the World Sectors window. Same reasoning as the world-close reset;
                    // the session config override is deliberately NOT dropped, it survives a wipe
                    // intact and is what the developer is mid-way through tuning.
                    for (auto& grid : grids)
                        grid->streamer.setPaused(false);
                }
                else if (notif.currentMode == services::EditorMode::Edit)
                {
                    physicsSnapshots.clear();
                    animationSnapshots.clear();
                    vfxSnapshots.clear();
                    audioSnapshots.clear();
                    clearStreamingSources();

                    // Returning to edit mode — snapshot was restored, re-assign entities to sectors
                    // VK-1591: sectorManager.clear() destroys every WorldSector, so blobs keyed on
                    // their coords must go with them (see the loadWorld note).
                    drainSectorLoads(); // VK-1592: see the Play branch above
                    clearStreamingResidency();
                    entityLoader.clear();
                    worldDefinition = savedWorldDefinition;
                    // The rebuild below drops the session overrides with the runtimes. Keep those of the
                    // edited world, not those of a world that a script opened.
                    std::vector<std::optional<world::SectorStreamingConfig>> keptOverrides;
                    if (currentWorldPath == savedWorldPath)
                    {
                        for (const auto& grid : grids)
                            keptOverrides.push_back(grid->streamingConfigOverride);
                    }
                    currentWorldPath = savedWorldPath;
                    // VK-1599: rebuilds every runtime against the restored definition, and clears
                    // the managers on the way - the single clear+setConfig this replaces only ever
                    // covered one grid.
                    rebuildGridRuntimes();
                    for (size_t i = 0; i < std::min(grids.size(), keptOverrides.size()); ++i)
                        grids[i]->streamingConfigOverride = keptOverrides[i];

                    for (uint8_t gridIndex = 0; gridIndex < gridCount(); ++gridIndex)
                    {
                        auto& manager = gridRuntime(gridIndex).manager;
                        for (const auto& [coord, storedSectorPath] :
                             worldDefinition.grid(gridIndex).sectorFilePaths)
                        {
                            auto& sector = manager.getOrCreateSector(coord);
                            sector.filePath = resolveProjectPath(storedSectorPath);
                            sector.state = world::SectorState::Unloaded;
                        }
                    }

                    auto& root = sceneGraph->GetRoot();
                    for (auto& child : root.getChildren())
                    {
                        // VK-1597: this is also the recovery path for a policy flip attempted
                        // during play - the flag is honoured here even though the migration
                        // handler refused it mid-session.
                        // VK-1599: and for a grid change, for exactly the same reason.
                        const auto assignment = resolveEntityAssignment(child);
                        if (!assignment.isSpatial())
                            continue;

                        gridRuntime(assignment.gridIndex)
                            .manager.assignEntityToSector(child.getUUID().getValue(), assignment.coord);
                    }

                    for (auto& grid : grids)
                    {
                        grid->manager.forEachSector([](world::WorldSector& sector)
                        {
                            if (!sector.entityUUIDs.empty())
                            {
                                sector.state = world::SectorState::Loaded;
                            }
                        });
                    }

                    // VK-1595: worldDefinition was just rolled back to the play-entry snapshot, so
                    // re-push whichever config is now effective. The session override is
                    // deliberately NOT cleared - it belongs to the tuning session, not the play
                    // session - and it keeps winning here.
                    //
                    // This also closes a latent divergence that predates VK-1595: the restore
                    // above reverts worldDefinition.streamingConfig but nothing ever re-pushed it,
                    // so a config edited during play left the streamer running one value while the
                    // next Save World would have written another.
                    applyEffectiveStreamingConfig();

                    // Sector states changed wholesale — reseed every streamer's tracking
                    for (auto& grid : grids)
                    {
                        grid->streamer.setEnabled(true);
                        grid->streamer.setPaused(false); // VK-1595: symmetric with the Play branch
                    }
                }
            });

        // Subscribe to transform changes for cross-sector entity migration
        transformChangedToken = dispatcher.subscribe<::events::scene::TransformChangedNotification>(
            [this](const ::events::scene::TransformChangedNotification& notif)
            {
                if (!worldMode) return;

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = internal::fromHandle(notif.entity);
                if (!registry.valid(entity)) return;

                scene::Entity sceneEntity(entity);
                // VK-1597: an always-loaded entity has no sector to migrate between, so the
                // isSpatial() gate subsumes the old type skip-list here. (hasEntitySector below
                // already covers it once the entity has been migrated out, but not in the window
                // before the flip is applied.)
                if (!resolveEntityAssignment(sceneEntity).isSpatial())
                    return;

                uint64_t uuid = sceneEntity.getUUID().getValue();
                if (findEntityGrid(uuid) < gridCount())
                {
                    onTransformChanged(uuid, notif.newTransform.position);
                }
            });

        // VK-1597: the interactive half of the streaming-policy flip. A notification rather than a
        // command handler because EntityStateService owns the component - this service only owns
        // the sector membership that has to follow it.
        streamingPolicyChangedToken =
            dispatcher.subscribe<::events::scene::EntityStreamingPolicyChangedNotification>(
            [this](const ::events::scene::EntityStreamingPolicyChangedNotification& notif)
            {
                if (!worldMode) return;

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = internal::fromHandle(notif.entity);
                if (!registry.valid(entity)) return;

                auto* uuidComp = registry.try_get<components::UUIDComponent>(entity);
                if (!uuidComp) return;

                onStreamingPolicyChanged(uuidComp->id.getValue(), notif.spatiallyLoaded);
            });

        // Auto-unregister streaming sources whose owning entity is deleted
        entityDeletedToken = dispatcher.subscribe<::events::scene::EntityDeletedNotification>(
            [this](const ::events::scene::EntityDeletedNotification& notif)
            {
                if (!worldMode) return;

                auto& registry = scene::EntityRegistry::getRegistry();
                auto entity = internal::fromHandle(notif.entity);
                if (!registry.valid(entity)) return;

                auto* uuidComp = registry.try_get<components::UUIDComponent>(entity);
                if (!uuidComp) return;
                uint64_t uuid = uuidComp->id.getValue();

                // VK-1846: gameplay deletes never reach a file, and an unload is not a delete.
                if (!gameplaySession && !notif.streamedOut)
                    onRootEntityDeleted(uuid, entity);

                std::lock_guard lock(streamingSourcesMutex);
                if (streamingSourceOwners.empty()) return;

                auto it = streamingSourceOwners.begin();
                while (it != streamingSourceOwners.end())
                {
                    if (it->second == uuid)
                    {
                        streamingSources.erase(it->first);
                        it = streamingSourceOwners.erase(it);
                    }
                    else
                        ++it;
                }
            });

        // Cache camera position from viewport (editor camera isn't in ECS)
        cameraPositionToken = dispatcher.subscribe<::events::render::CameraPositionUpdatedNotification>(
            [this](const ::events::render::CameraPositionUpdatedNotification& notif)
            {
                cachedCameraPos = notif.position;
            });

        // Auto-load world when a scene with WorldSectorComponent is loaded
        sceneLoadedToken = dispatcher.subscribe<::events::scene::SceneLoadedNotification>(
            [this](const ::events::scene::SceneLoadedNotification& notif)
            {
                auto& root = sceneGraph->GetRoot();
                std::string worldPath;
                if (root.hasComponent<components::WorldSectorComponent>())
                {
                    // Empty: the world was closed on purpose (VK-1947).
                    worldPath = root.getComponent<components::WorldSectorComponent>().worldFilePath;
                }
                else if (!notif.scenePath.empty())
                {
                    // A scene that never named a world: one with its name beside it.
                    std::filesystem::path scenePath(notif.scenePath);
                    std::string beside = (scenePath.parent_path() / (scenePath.stem().string() + ".vfworld")).string();
                    if (resource::VirtualFileSystem::instance().exists(beside))
                        worldPath = std::move(beside);
                }

                // Stop brings its own sectors back, unless it had to read the files.
                const bool sectorsComeBack =
                    playRestorePending && !worldPath.empty() && editedWorldIsBack(resolveProjectPath(worldPath));
                if (worldPath.empty() || !loadWorld(worldPath))
                {
                    // Nothing waits for a restore any more.
                    playRestorePending = false;
                    return;
                }
                if (!sectorsComeBack)
                    openSavedSectors();
            });

        // Track entities created in world mode. VK-1846: two notifications, because the creation
        // paths share none: HierarchyService::createEntity (on a BARE entity: no component and no
        // position yet) and ScenePersistenceService::instantiateEntityFromJson publish
        // EntityCreatedNotification, ScenePersistenceService::loadPrefab publishes only
        // PrefabInstantiatedNotification. Both only queue - see PendingSectorAssignment.
        entityCreatedToken = dispatcher.subscribe<::events::scene::EntityCreatedNotification>(
            [this](const ::events::scene::EntityCreatedNotification& notif)
            {
                queueSectorAssignment(notif.entity);
            });

        prefabInstantiatedToken = dispatcher.subscribe<::events::scene::PrefabInstantiatedNotification>(
            [this](const ::events::scene::PrefabInstantiatedNotification& notif)
            {
                queueSectorAssignment(notif.rootEntity);
            });

        // VK-1845: Edit mode only, like every change of sector membership by the user.
        entityReparentedToken = dispatcher.subscribe<::events::scene::EntityReparentedNotification>(
            [this](const ::events::scene::EntityReparentedNotification& notif)
            {
                if (!worldMode || gameplaySession)
                    return;
                onEntityReparented(internal::fromHandle(notif.entity), internal::fromHandle(notif.newParent));
            });

        sceneClearedToken = dispatcher.subscribe<::events::scene::SceneClearedNotification>(
            [this](const ::events::scene::SceneClearedNotification&)
            {
                // VK-1846: the Stop restore clears the scene too, and loadWorld needs these after it.
                if (playRestorePending)
                    stashPendingSectorAssignments();
                else
                    clearPendingSectorAssignments();

                // VK-1845: what the files hold is kept for the edited world, which comes back after Stop.
                if (!gameplaySession && !playRestorePending)
                {
                    writeRebakes();
                    forgetSavedState();
                    closedWorldPath.clear();
                }
                worldSettingsEdited = false;

                if (worldMode)
                {
                    // VK-1591: this is the only teardown path a shipped Runtime takes. Without the
                    // drain, an in-flight read outlives the sector map it was keyed against.
                    // VK-1592: drainSectorLoads cancels requests the scheduler has not dispatched
                    // (a bare drain would hang); the world is going away, so HLOD reads go too.
                    drainSectorLoads();
                    drainHlodLoads();
                    clearStreamingResidency();
                    // VK-1950: the proxies went with the scene, and no scene file or snapshot brings them back.
                    releaseAllHLODProxies();
                    entityLoader.clear();
                    // VK-1836: as closeWorld does. These states belong to the world going away, and a
                    // reopened world must not restore them.
                    physicsSnapshots.clear();
                    animationSnapshots.clear();
                    vfxSnapshots.clear();
                    audioSnapshots.clear();
                    // Stop clears the scene too, but the edited world is loaded again right after it.
                    if (playRestorePending && currentWorldPath == savedWorldPath)
                    {
                        stoppedOverrides.clear();
                        for (const auto& grid : grids)
                            stoppedOverrides.push_back(grid->streamingConfigOverride);
                    }
                    worldDefinition = {};
                    // VK-1595: the world is going away, and with it the session override it was
                    // tuned against. A streamer left paused across the change would read as
                    // "streaming is broken" in the next world.
                    // VK-1599: rebuild first so resetStreamingSessionState and the disable below
                    // act on the one grid the emptied definition now describes.
                    rebuildGridRuntimes();
                    resetStreamingSessionState();
                    for (auto& grid : grids)
                        grid->streamer.setEnabled(false);

                    // VK-1589: must happen BEFORE worldMode goes false. Both the mode-change
                    // clear and the entity-delete auto-unregister are worldMode-gated, so any
                    // source still registered here becomes permanently unreachable and would
                    // pin sectors in the next world. This is also the only cleanup path a
                    // shipped Runtime has while it plays: it announces Play once, before its first
                    // world opens, and Edit only at shutdown.
                    clearStreamingSources();

                    worldMode = false;
                    currentWorldPath.clear();
                }
            });

        terrainCreatedToken = dispatcher.subscribe<::events::terrain::TerrainCreatedNotification>(
            [this](const ::events::terrain::TerrainCreatedNotification& notif)
            {
                if (alignPrimaryGridToTerrain(notif.config.worldTileSize))
                    announceResizedGrid();
            });

        terrainLoadedToken = dispatcher.subscribe<::events::terrain::TerrainLoadedNotification>(
            [this](const ::events::terrain::TerrainLoadedNotification&)
            {
                if (alignPrimaryGridToTerrain(activeTerrainTileSize()))
                    announceResizedGrid();
            });

        registerInspectionHandlers(dispatcher);
    }

    bool WorldSectorServiceImpl::beginHLODBake(bool missingOnly)
    {
        if (!worldMode) return false;
        // VK-1845: a bake reads the sector files and writes into the edited world's definition, and Play has another
        // definition that Stop throws away.
        if (const char* refusal = saveRefusal())
        {
            vfLogError("Cannot bake HLODs: {}", refusal);
            return false;
        }
        if (hlodBaker.isRunning()) return false;
        if (worldDefinition.hlodConfig.tiers.empty()) return false;

        HLODWorldBaker::BakeRequest request;
        request.projectRoot = projectWorkingDirectory();

        // Fine tier first, so the near ring becomes correct before the expensive far one, and so
        // the baker's per-tier concurrency cap narrows monotonically as cells get bigger.
        auto tiers = worldDefinition.hlodConfig.tiers;
        std::sort(tiers.begin(), tiers.end(),
                  [](const world::HLODTierConfig& a, const world::HLODTierConfig& b)
                  { return world::effectiveCellSize(a) < world::effectiveCellSize(b); });

        for (const auto& tier : tiers)
        {
            for (auto& plan : world::planCellsForTier(worldDefinition.primaryGrid().sectorFilePaths, tier))
            {
                if (missingOnly && hasUsableHLODBake(plan.cell, tier))
                    continue;

                HLODWorldBaker::CellJob job;
                job.cell = plan.cell;
                job.tierConfig = tier;

                // sectorFilePaths is the serialized inventory, so these are project-relative, but
                // everything downstream does real IO: worker threads open each member sector, and
                // drainCompleted renames the finished .vfHLOD into place. Resolve once here so no
                // path downstream depends on the process CWD, which nothing ever sets. It also
                // makes hlodOutputPathForCell's tier-0 branch (derived from the member path)
                // absolute, matching the tier-1+ branch's absolute currentWorldPath.
                for (auto& memberFile : plan.memberSectorFiles)
                    memberFile = resolveProjectPath(memberFile);

                job.outputPath = world::hlodOutputPathForCell(plan.cell, currentWorldPath,
                                                              plan.memberSectorFiles.front());
                job.memberSectorFiles = std::move(plan.memberSectorFiles);
                request.jobs.push_back(std::move(job));
            }
        }

        if (request.jobs.empty())
        {
            vfLogInfo("HLOD bake: nothing to do");
            return false;
        }

        return hlodBaker.begin(std::move(request));
    }

    const world::HLODTierConfig* WorldSectorServiceImpl::findHLODTier(uint8_t tier) const
    {
        for (const auto& t : worldDefinition.hlodConfig.tiers)
        {
            if (t.tier == tier)
                return &t;
        }
        return nullptr;
    }

    std::string WorldSectorServiceImpl::resolveHLODCellPath(
        const world::HLODCellCoord& cell, const world::HLODTierConfig& tierConfig) const
    {
        // hlodCells is the serialized inventory, so it holds project-relative paths (the same rule
        // sectorFilePaths follows). Every caller here does IO with the result, so resolve on the
        // way out; resolveProjectPath is a no-op on an already-absolute path, which keeps worlds
        // written before this rule working.
        if (auto it = worldDefinition.hlodCells.find(cell); it != worldDefinition.hlodCells.end())
            return resolveProjectPath(it->second);

        // Fallback for worlds baked before the hlodCells inventory existed. Only tier 0 has a
        // filename convention that WorldSectorPersistenceOps can rediscover on load, so tiers 1+
        // simply have no bake until the world is re-baked.
        if (cell.tier == 0)
        {
            const world::SectorCoord origin = world::cellOriginSector(cell, tierConfig);
            if (const auto* sector = primaryRuntime().manager.getSector(origin))
                return resolveProjectPath(sector->hlodFilePath);
        }

        return {};
    }

    bool WorldSectorServiceImpl::hasUsableHLODBake(const world::HLODCellCoord& cell,
                                                   const world::HLODTierConfig& tierConfig) const
    {
        const std::string path = resolveHLODCellPath(cell, tierConfig);
        if (path.empty() || worldDefinition.staleHlodCells.contains(cell))
            return false;

        // Only the header, because a world can have thousands of bakes. A file that is damaged further inside is read
        // in full once the camera came near it and it could not be shown.
        world::HLODFileHeader header;
        if (!world::HLODSerialization::readHeader(path, header) || header.version != world::HLOD_FORMAT_VERSION)
            return false;
        const uint64_t leastBytes = world::HLOD_HEADER_SIZE + header.totalVertexCount * sizeof(resource::Vertex) +
                                    header.totalIndexCount * sizeof(uint32_t);
        std::error_code ec;
        if (std::filesystem::file_size(path, ec) < leastBytes)
            return false;

        world::HLODFileData data;
        return !hlodRetryAt.contains(cell) || world::HLODSerialization::load(path, data);
    }

    bool WorldSectorServiceImpl::bakeHLODCell(const world::HLODCellCoord& cell)
    {
        if (!worldMode) return false;

        const auto* tierConfig = findHLODTier(cell.tier);
        if (!tierConfig) return false;

        // Re-plan from the live sector table rather than trusting a stale member list: a sector
        // may have been added or deleted since the cell was queued.
        auto plans = world::planCellsForTier(worldDefinition.primaryGrid().sectorFilePaths, *tierConfig);
        const auto plan = std::find_if(plans.begin(), plans.end(),
                                       [&](const world::HLODCellPlan& p) { return p.cell == cell; });
        if (plan == plans.end() || plan->memberSectorFiles.empty())
            return false;

        // Same resolve-before-IO rule as beginHLODBake: the planner hands back the .vfworld's
        // project-relative sector paths, and both the generator's reads and HLODSerialization's
        // write would otherwise resolve them against the process CWD.
        for (auto& memberFile : plan->memberSectorFiles)
            memberFile = resolveProjectPath(memberFile);

        const std::string outputPath = world::hlodOutputPathForCell(
            cell, currentWorldPath, plan->memberSectorFiles.front());

        world::HLODGenerator generator;
        const world::HLODBakeResult result = generator.generateForCell(
            cell, plan->memberSectorFiles, projectWorkingDirectory(), *tierConfig, outputPath);
        if (result == world::HLODBakeResult::Failed)
            return false;

        return recordHLODBake(cell, result == world::HLODBakeResult::Baked ? outputPath : std::string{});
    }

    bool WorldSectorServiceImpl::recordHLODBake(const world::HLODCellCoord& cell,
                                                const std::string& outputPath)
    {
        if (outputPath.empty())
            return removeHLODBake(cell);

        // outputPath is absolute - the bake just wrote to it. Only the serialized copy is
        // relativized, the same split saveWorld makes between sectorFilePaths and
        // WorldSector::filePath, so a project that is moved, cloned to another machine or packed
        // into a .vfpak still resolves its bakes. Storing it verbatim baked in this machine's
        // drive letter for every tier-1+ cell.
        worldDefinition.hlodCells[cell] = toProjectRelativePath(outputPath);

        // Tier 0 also keeps WorldSector::hlodFilePath current: it is what the load-time filename
        // probe and IsHLODGeneratedQuery both read, and what old worlds fall back to. That one is
        // runtime state and is never serialized, so it keeps the absolute form and keeps doing IO.
        if (cell.tier == 0)
        {
            const auto* tierConfig = findHLODTier(0);
            if (tierConfig)
            {
                const world::SectorCoord origin = world::cellOriginSector(cell, *tierConfig);
                if (auto* sector = primaryRuntime().manager.getSector(origin))
                    sector->hlodFilePath = outputPath;
            }
        }

        worldDefinition.staleHlodCells.erase(cell);
        dropHLODProxy(cell);
        worldSettingsEdited = true;
        return true;
    }

    bool WorldSectorServiceImpl::removeHLODBake(const world::HLODCellCoord& cell)
    {
        const auto* tierConfig = findHLODTier(cell.tier);
        if (!tierConfig) return true;

        // Deleted from the disk too, or loadWorld's probe finds a tier-0 bake again.
        const std::string bakePath = resolveHLODCellPath(cell, *tierConfig);
        if (!bakePath.empty())
        {
            std::error_code ec;
            std::filesystem::remove(bakePath, ec);
            if (ec)
            {
                vfLogWarning("HLOD: cell [{},{},T{}] has nothing left to draw, but its bake {} could not be deleted: {}",
                             cell.x, cell.z, cell.tier, bakePath, ec.message());
                if (worldDefinition.staleHlodCells.insert(cell).second) // so the next bake tries again
                    worldSettingsEdited = true;
                return false;
            }
        }

        const bool hadBake = worldDefinition.hlodCells.erase(cell) > 0;
        const bool wasStale = worldDefinition.staleHlodCells.erase(cell) > 0;
        if (hadBake || wasStale)
            worldSettingsEdited = true;

        if (cell.tier == 0)
        {
            if (auto* sector = primaryRuntime().manager.getSector(world::cellOriginSector(cell, *tierConfig)))
                sector->hlodFilePath.clear();
        }
        dropHLODProxy(cell);
        return true;
    }

    void WorldSectorServiceImpl::dropHLODProxy(const world::HLODCellCoord& cell)
    {
        // VK-1592: the read lives in the scheduler, so one that is under way has to be cancelled too.
        cancelHlodRequest(cell);
        releaseHLODProxy(cell);
        hlodStreamer.forgetProxy(cell);
        hlodRetryAt.erase(cell);
    }

    bool WorldSectorServiceImpl::generateSectorHLOD(const world::SectorCoord& coord, uint8_t tier)
    {
        if (const char* refusal = saveRefusal()) // VK-1845: see beginHLODBake
        {
            vfLogError("Cannot bake the HLOD of sector ({},{}): {}", coord.x, coord.z, refusal);
            return false;
        }

        const auto* tierConfig = findHLODTier(tier);
        if (!tierConfig) return false;

        return bakeHLODCell(world::sectorToCell(coord, *tierConfig));
    }

    void WorldSectorServiceImpl::processHLODRegenQueue()
    {
        // One re-bake per frame, edit mode only, and only while sector streaming is idle so
        // re-bakes never compete with loads. This path is still SYNCHRONOUS on the main thread:
        // it is a single stale cell, not a whole-world bake, and running it through the async
        // baker would fight the explicit Generate All the user may have started.
        if (saveRefusal())
            return;
        if (hlodRegenQueue.empty() || !worldDefinition.hlodConfig.enabled)
        {
            writeRebakes();
            return;
        }

        // VK-1599: "streaming is idle" means EVERY grid. A re-bake reads the primary grid's sector
        // files, but the machine it competes with - the ResourceLoadScheduler and the main thread -
        // is shared, so a busy clutter grid is just as good a reason to wait.
        for (const auto& grid : grids)
        {
            if (!grid->pendingAsyncLoads.empty())
                return;
        }

        // VK-1594: never re-bake behind the async baker's back - it holds an immutable snapshot
        // of the sector list and would race this write to worldDefinition.hlodCells.
        if (hlodBaker.isRunning())
            return;

        const auto cell = hlodRegenQueue.front();
        hlodRegenQueue.pop_front();

        if (worldDefinition.staleHlodCells.contains(cell)) // not baked by hand since then
        {
            const bool worldWasSaved = !worldSettingsEdited;
            if (bakeHLODCell(cell))
                vfLogInfo("HLOD re-baked for cell [{},{},T{}]", cell.x, cell.z, cell.tier);
            else
                vfLogWarning("HLOD re-bake failed for cell [{},{},T{}]. Its old bake stays and is out of date; "
                             "'Generate Missing' tries again.", cell.x, cell.z, cell.tier);

            // VK-1955: nobody asked for this bake, so it must not leave a saved world unsaved.
            if (worldWasSaved && worldSettingsEdited)
            {
                worldSettingsEdited = false;
                rebakesUnwritten = true;
            }
        }
        if (hlodRegenQueue.empty())
            writeRebakes();
    }

    void WorldSectorServiceImpl::writeRebakes()
    {
        // Without the write the file would go on calling the new bakes stale. A world with other unsaved settings waits
        // for Save World.
        if (std::exchange(rebakesUnwritten, false) && !worldSettingsEdited)
            worldSettingsEdited = !world::WorldDefinitionSerialization::save(worldDefinition, currentWorldPath);
    }

    void WorldSectorServiceImpl::markHLODStale(const world::SectorCoord& coord)
    {
        // VK-1594: every tier that contains this sector. A 4x4 tier-2 cell is stale the moment any one of its 16
        // sectors changes.
        for (const auto& tier : worldDefinition.hlodConfig.tiers)
        {
            const world::HLODCellCoord cell = world::sectorToCell(coord, tier);
            if (resolveHLODCellPath(cell, tier).empty())
                continue;

            if (worldDefinition.staleHlodCells.insert(cell).second)
            {
                worldSettingsEdited = true;
                vfLogInfo("HLOD of cell [{},{},T{}] is out of date", cell.x, cell.z, cell.tier);
            }
            if (std::ranges::find(hlodRegenQueue, cell) == hlodRegenQueue.end())
                hlodRegenQueue.push_back(cell);
        }
    }

    std::optional<std::vector<std::string>> WorldSectorServiceImpl::savedHLODSources(const std::string& sectorFile)
    {
        std::vector<nlohmann::json> entities;
        if (!world::WorldSectorSerialization::loadSector(sectorFile, entities))
            return std::nullopt;
        return world::hlodSourceKeys(entities);
    }

    bool WorldSectorServiceImpl::isInHLODBake(const world::SectorCoord& coord) const
    {
        return std::ranges::any_of(worldDefinition.hlodConfig.tiers, [&](const world::HLODTierConfig& tier)
                                   { return !resolveHLODCellPath(world::sectorToCell(coord, tier), tier).empty(); });
    }

    float WorldSectorServiceImpl::activeTerrainTileSize()
    {
        try
        {
            return ::events::EventDispatcher::instance().query(::events::terrain::GetActiveTerrainTileSizeQuery{});
        }
        catch (const std::exception&)
        {
            return 0.0f; // no terrain service
        }
    }

    bool WorldSectorServiceImpl::alignPrimaryGridToTerrain(float worldTileSize)
    {
        // Play keeps the grid that the sector files were written with, and so does the Runtime.
        if (!worldMode || gameplaySession || playRestorePending || worldTileSize <= 0.0f)
            return false;

        // VK-1599: terrain alignment applies to the PRIMARY grid only - it is the grid the
        // terrain, ocean and navmesh notifications are bound to, and a clutter grid deliberately
        // uses a cell size unrelated to the terrain tile size.
        const world::SectorConfig config = primaryRuntime().manager.getConfig();
        if (world::isSectorAlignedToTerrain(config, worldTileSize))
            return false;

        if (config.alignedToTerrain && resizeRefusal(world::kPrimaryGridIndex).empty())
        {
            const auto aligned = world::alignSectorConfigToTerrain(worldTileSize, config.tilesPerSector);
            vfLogInfo("The sectors are {} units wide now, {} terrain tiles of {} units (before: {}).",
                      aligned.sectorWorldSize, aligned.tilesPerSector, worldTileSize, config.sectorWorldSize);
            resizeGrid(world::kPrimaryGridIndex, aligned);
            return true;
        }

        vfLogWarning("The sectors are {} units wide, which is not {} terrain tiles of {} units. Everything streams at the "
                     "right place, but sector borders cut through terrain tiles. World Sectors > Repartition changes the "
                     "size.", config.sectorWorldSize, config.tilesPerSector, worldTileSize);
        return false;
    }

    void WorldSectorServiceImpl::announceResizedGrid()
    {
        ::events::world::WorldLoadedNotification notif;
        notif.worldPath = currentWorldPath;
        ::events::EventDispatcher::instance().publish(notif);
    }

    void WorldSectorServiceImpl::clearStreamingSources()
    {
        // VK-1593: velocity history is derived from these sources, so it has to die with them -
        // otherwise the first frame after Edit<->Play or a scene clear derives a velocity from a
        // position that belonged to a different world. The streamer's own motion map has to go
        // with it for the same reason, and because nextStreamingSourceId below rewinds to 1: a
        // newly registered source would otherwise inherit the last position of the PREVIOUS
        // world's id-1 source and read as a teleport on its very first frame.
        lastSourcePositionsForVelocity.clear();
        sourceVelocityScratch.clear();
        testStreamingCentre.reset(); // VK-1845: every caller changes the world or the mode
        for (auto& grid : grids)
            grid->streamer.resetMotionTracking();

        std::lock_guard lock(streamingSourcesMutex);
        streamingSources.clear();
        streamingSourceOwners.clear();
        nextStreamingSourceId = 1;
    }

} // namespace services
