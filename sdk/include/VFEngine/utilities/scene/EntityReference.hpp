#pragma once
#include "EditorSandbox.hpp"
#include "EntityRegistry.hpp"
#include "HierarchyOrder.hpp"
#include "../components/Components.hpp"

#include <entt/entt.hpp>
#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

// VK-1963: a component refers to another entity by handle, uuid and name. The uuid says who it is inside one scene. The
// name is all that a prefab file has. The handle is found again from the two.
namespace scene
{
    inline uint64_t uuidOf(const entt::registry& registry, entt::entity entity)
    {
        const auto* id = registry.valid(entity) ? registry.try_get<components::UUIDComponent>(entity) : nullptr;
        return id ? id->id.getValue() : 0;
    }

    // The living entity with this uuid, entt::null for 0 and for one that is not loaded.
    inline entt::entity entityWithUUID(const entt::registry& registry, uint64_t uuid)
    {
        if (uuid == 0)
            return entt::null;
        const entt::entity found = EntityRegistry::findByUUID(uuid);
        return uuidOf(registry, found) == uuid ? found : entt::entity{entt::null};
    }

    // The scene has a world, so an entity that is not there may be in a sector that is not loaded. The container of an
    // additive scene can have the tag too, but nobody opens its world.
    inline bool hasWorld(const entt::registry& registry)
    {
        const auto tags =
            registry.view<const components::WorldSectorComponent>(entt::exclude<components::AdditiveSceneComponent>);
        for (const auto [entity, tag] : tags.each())
            if (!tag.worldFilePath.empty())
                return true;
        return false;
    }

    // Whether another entity with the name may stand in for one with this uuid that is not there. Not in a world: its
    // sector brings it back. Without a world it was deleted, and the undo of that brings the uuid back.
    inline bool mayGuessByName(const entt::registry& registry, uint64_t uuid)
    {
        return uuid == 0 || !hasWorld(registry);
    }

    struct NamedEntity
    {
        entt::entity entity = entt::null;
        bool ambiguous = false; // another one is equally near
    };

    // The entity with this name, and with all of `Required`, that is nearest to `from` in the hierarchy: the closest
    // shared ancestor wins, then the topmost one. The scene and each open prefab or UI layer only see their own entities.
    template <typename... Required>
    NamedEntity findNearestNamed(const entt::registry& registry, entt::entity from, std::string_view name,
                                 entt::entity exclude = entt::null)
    {
        if (name.empty())
            return {};

        const auto parentOf = [&registry](entt::entity entity)
        {
            const auto* parent = registry.try_get<components::ParentComponent>(entity);
            return parent ? parent->parent : entt::entity{entt::null};
        };
        std::vector<entt::entity> ancestors; // `from` is the first
        for (entt::entity entity = from; registry.valid(entity); entity = parentOf(entity))
            ancestors.push_back(entity);

        const auto stepsToSharedAncestor = [&](entt::entity entity)
        {
            for (; registry.valid(entity); entity = parentOf(entity))
            {
                const auto shared = std::ranges::find(ancestors, entity);
                if (shared != ancestors.end())
                    return static_cast<size_t>(shared - ancestors.begin());
            }
            return ancestors.size();
        };

        const entt::entity space = editorSandboxRoot(registry, from);
        size_t fewestSteps = 0;
        std::vector<entt::entity> nearest; // all of them equally near
        const auto named = registry.view<const components::NameComponent, const Required...>();
        for (const entt::entity candidate : named)
        {
            if (candidate == exclude || named.template get<const components::NameComponent>(candidate).name != name ||
                editorSandboxRoot(registry, candidate) != space)
                continue;

            const size_t steps = stepsToSharedAncestor(candidate);
            if (nearest.empty() || steps < fewestSteps)
            {
                nearest.assign(1, candidate);
                fewestSteps = steps;
            }
            else if (steps == fewestSteps)
            {
                nearest.push_back(candidate);
            }
        }
        if (nearest.empty())
            return {};
        sortByHierarchy(registry, nearest);
        return {nearest.front(), nearest.size() > 1};
    }

    // Finds the target again: by uuid, else the one it has if that is still good, else the nearest with the name. A uuid
    // that nobody has stays, and in a world the reference then has no target. A guess between equals gets no uuid.
    template <typename... Required>
    void resolveReference(const entt::registry& registry, entt::entity from, entt::entity& handle, uint64_t& uuid,
                          std::string& name)
    {
        const auto isUsable = [&registry](entt::entity entity)
        {
            return registry.valid(entity) && (registry.all_of<Required>(entity) && ...);
        };

        // The one it has comes first: a uuid is not always unique (a copied scene file).
        const bool hasTarget = uuid != 0 && uuidOf(registry, handle) == uuid;
        if (const entt::entity known = hasTarget ? handle : entityWithUUID(registry, uuid); isUsable(known))
        {
            handle = known;
            const auto* current = registry.try_get<components::NameComponent>(known);
            if (current && !current->name.empty())
                name = current->name;
            return;
        }
        if (!mayGuessByName(registry, uuid))
        {
            handle = entt::null;
            return;
        }
        if (isUsable(handle))
            return;

        const NamedEntity nearest = findNearestNamed<Required...>(registry, from, name);
        handle = nearest.entity;
        if (uuid == 0 && !nearest.ambiguous)
            uuid = uuidOf(registry, handle);
    }

    // For a setter: `picked` when it has the name that came with it, else the nearest with that name. A name that did not
    // change keeps the target. An empty name clears the reference.
    template <typename... Required>
    void setReference(const entt::registry& registry, entt::entity from, entt::entity picked, const std::string& pickedName,
                      entt::entity& handle, uint64_t& uuid, std::string& name)
    {
        const auto* current = registry.valid(picked) ? registry.try_get<components::NameComponent>(picked) : nullptr;
        if (current && !pickedName.empty() && current->name == pickedName && (picked != handle || uuid == 0))
        {
            handle = picked;
            uuid = uuidOf(registry, picked);
            name = pickedName;
        }
        else if (pickedName != name)
        {
            handle = entt::null;
            uuid = 0;
            name = pickedName;
        }
        resolveReference<Required...>(registry, from, handle, uuid, name);
    }

    // The references to a camera and to render textures: visit(entt::type_list<Required...>{}, handle, uuid, name).
    template <typename Visit>
    void forEachReference(components::RenderTextureComponent& texture, Visit&& visit)
    {
        visit(entt::type_list<components::CameraComponent, components::TransformComponent>{}, texture.sourceCamera,
              texture.sourceCameraUUID, texture.sourceCameraName);
    }

    template <typename Visit>
    void forEachReference(components::UIImageComponent& image, Visit&& visit)
    {
        visit(entt::type_list<components::RenderTextureComponent>{}, image.renderTextureSource,
              image.renderTextureSourceUUID, image.renderTextureSourceName);
    }

    template <typename Visit>
    void forEachReference(components::BillboardComponent& billboard, Visit&& visit)
    {
        visit(entt::type_list<components::RenderTextureComponent>{}, billboard.renderTextureSource,
              billboard.renderTextureSourceUUID, billboard.renderTextureSourceName);
    }

    template <typename Visit>
    void forEachReference(components::MaterialComponent& material, Visit&& visit)
    {
        for (auto& [slot, binding] : material.renderTextureSlotBindings)
            visit(entt::type_list<components::RenderTextureComponent>{}, binding.source, binding.sourceUUID,
                  binding.sourceName);
    }

    // After entities came back with their uuids (the undo of a delete, a sector that loaded): a socket whose target is
    // back looks for it again. Meanwhile it had none, or another entity with the name.
    inline void relinkRestoredSockets(entt::registry& registry)
    {
        for (const auto [entity, attachment] : registry.view<components::SocketAttachmentComponent>().each())
        {
            const uint64_t target = attachment.parentEntityUUID;
            if (uuidOf(registry, attachment.parentEntity) != target && entityWithUUID(registry, target) != entt::null)
                attachment.needsParentResolution = true;
        }
    }

    using RenderTextureReferrers = entt::type_list<components::RenderTextureComponent, components::UIImageComponent,
                                                   components::BillboardComponent, components::MaterialComponent>;

    // The uuid of an original, never 0, and its copy.
    using CopiedEntities = std::unordered_map<uint64_t, entt::entity>;

    // For the entities that a duplicate, a paste, a prefab or an additive scene has made, once all of them are there: a
    // reference to an original of the same group now names its copy. Every other reference is looked up. A socket does
    // that by itself.
    inline void relinkCopies(entt::registry& registry, std::span<const entt::entity> created, const CopiedEntities& copies)
    {
        const auto copyOf = [&](uint64_t uuid, entt::entity handle)
        {
            auto copy = copies.find(uuid);
            if (copy == copies.end() && entityWithUUID(registry, uuid) == entt::null)
                copy = copies.find(uuidOf(registry, handle));
            return copy != copies.end() ? copy->second : entt::entity{entt::null};
        };
        const auto pointAtCopy = [&](entt::entity& handle, uint64_t& uuid, std::string& name)
        {
            const entt::entity copy = copyOf(uuid, handle);
            if (copy == entt::null)
                return false;
            handle = copy;
            uuid = uuidOf(registry, copy);
            if (const auto* copyName = registry.try_get<components::NameComponent>(copy))
                name = copyName->name;
            return true;
        };

        const auto relinkRenderTextures = [&]<typename... Referrers>(entt::entity entity, entt::type_list<Referrers...>)
        {
            const auto relink = [&](auto* component)
            {
                if (!component)
                    return;
                forEachReference(*component, [&]<typename... Required>(entt::type_list<Required...>, entt::entity& handle,
                                                                       uint64_t& uuid, std::string& name)
                {
                    if (!pointAtCopy(handle, uuid, name))
                        resolveReference<Required...>(registry, entity, handle, uuid, name);
                });
            };
            (relink(registry.try_get<Referrers>(entity)), ...);
        };

        for (const entt::entity entity : created)
        {
            relinkRenderTextures(entity, RenderTextureReferrers{});

            auto* attachment = registry.try_get<components::SocketAttachmentComponent>(entity);
            if (attachment && pointAtCopy(attachment->parentEntity, attachment->parentEntityUUID, attachment->parentEntityName))
            {
                attachment->cachedSocketIndex = -1;
                attachment->parentKind = components::SocketAttachmentComponent::ParentKind::Unknown;
                attachment->needsParentResolution = false;
            }

            if (auto* tree = registry.try_get<components::BehaviorTreeComponent>(entity))
            {
                for (auto& initial : tree->initialValues)
                {
                    auto* target = std::get_if<behaviortree::BlackboardEntityRef>(&initial.value);
                    entt::entity handle = entt::null;
                    if (target && !pointAtCopy(handle, target->uuid, target->name))
                        resolveReference<>(registry, entity, handle, target->uuid, target->name);
                }
            }
        }
    }
}
