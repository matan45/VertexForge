#include "ComponentBinding.hpp"
#include "DestructionToolSupport.hpp"
#include "EnvironmentToolSupport.hpp"
#include "SettingsTable.hpp"
#include "ToolHelpers.hpp"

#include "data/DTOs.hpp"
#include "events/EventDispatcher.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"

#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

// VK-1844: the "Destructible" component binding: an entity that breaks into the pieces of a fracture mesh in Play.
// The writable fields and their ranges are the tables of DestructionToolSupport: a value the agent sets must lie in
// them, a value the binding reports passes back unchanged even outside them (env::dropUnchanged), and an undo
// restores whatever the engine stored. Every write is refused in Play: it would reset the health of a running game,
// and play_stop would discard it.
namespace mcp::tools
{
    namespace
    {
        using Data = destructiontool::DestructibleData;

        constexpr std::array<std::string_view, 3> readOnlyFields{"currentHealth", "isDestroyed", "warnings"};
        constexpr const char* readOnlyHint =
            "Writable fields: maxHealth, destructionThreshold, fractureAssetRef, fragmentCount, mode, damageFilter, "
            "fragmentMassTotal, fragmentLifetime, propagationRadius, propagationDamage, onDamageVFX, onDestroyVFX, "
            "onDamageAudio, onDestroyAudio, fragmentCollisionAudio, damageDecalAlbedo, damageDecalNormal, "
            "decalHalfExtents. The health changes in Play, with destruction_damage";

        // The agent (component_add / component_set), or an undo replaying a get() snapshot (ComponentBinding::restore).
        enum class Source
        {
            Agent,
            Snapshot
        };

        void refuseWhenBlocked()
        {
            if (const std::optional<std::string> blocked = env::editBlocker("change a Destructible component"))
            {
                throw std::runtime_error(*blocked);
            }
        }

        std::optional<nlohmann::json> getDestructible(const services::EntityHandle& entity)
        {
            const std::optional<Data> data = destructiontool::destructibleData(entity);
            if (!data.has_value())
            {
                return std::nullopt;
            }
            nlohmann::json out = env::toJson(destructiontool::destructibleTable(), *data);
            out["currentHealth"] = env::floatJson(destructiontool::currentHealth(entity));
            out["isDestroyed"] = destructiontool::isDestroyed(entity);
            out["warnings"] = destructiontool::destructibleWarnings(*data);
            return out;
        }

        bool addDestructible(const services::EntityHandle& entity)
        {
            refuseWhenBlocked();
            events::scene::AddDestructibleComponentCommand command;
            command.entity = entity;
            return events::EventDispatcher::instance().execute(command);
        }

        // component_add only: an undo must also bring back a Destructible the inspector allowed without a Mesh.
        nlohmann::json requireMesh(const services::EntityHandle& entity, const nlohmann::json& data)
        {
            const std::optional<services::EntityData> owner = findEntity(entity);
            if (!owner.has_value() || !owner->hasComponent(services::ComponentTypeId::Mesh))
            {
                throw std::runtime_error("a Destructible needs a Mesh: component_add Mesh with a meshRef first");
            }
            return data;
        }

        bool removeDestructible(const services::EntityHandle& entity)
        {
            refuseWhenBlocked();
            events::scene::RemoveDestructibleComponentCommand command;
            command.entity = entity;
            return events::EventDispatcher::instance().execute(command);
        }

        // One SetDestructibleDataCommand with everything that changes, none when nothing does.
        std::optional<nlohmann::json> writeDestructible(const services::EntityHandle& entity, const nlohmann::json& patch,
                                                        Source source)
        {
            refuseWhenBlocked();
            const std::optional<Data> current = destructiontool::destructibleData(entity);
            if (!current.has_value())
            {
                return std::nullopt;
            }

            const env::SectionTable<Data>& table = source == Source::Agent ? destructiontool::destructibleTable()
                                                                           : destructiontool::storedDestructibleTable();
            nlohmann::json changed = env::dropUnchanged(table, *current, patch, "data");
            if (changed.contains("fractureAssetRef") && patch.contains("fragmentCount"))
            {
                // Dropped as unchanged, a count the caller did name would be replaced by the new mesh's own.
                changed["fragmentCount"] = patch["fragmentCount"];
            }
            if (!changed.is_object() || !changed.empty())
            {
                events::scene::SetDestructibleDataCommand command;
                command.entity = entity;
                command.data = env::strictPatch(table, *current, changed, "data");
                if (!events::EventDispatcher::instance().execute(command))
                {
                    throw std::runtime_error("The engine rejected the Destructible data of entity " +
                                             std::to_string(toId(entity)));
                }
            }

            std::optional<nlohmann::json> written = getDestructible(entity);
            if (!written.has_value())
            {
                throw std::runtime_error("Entity " + std::to_string(toId(entity)) + " lost its Destructible component");
            }
            return written;
        }

        std::optional<nlohmann::json> patchDestructible(const services::EntityHandle& entity, const nlohmann::json& patch)
        {
            return writeDestructible(entity, patch, Source::Agent);
        }

        std::optional<nlohmann::json> restoreDestructible(const services::EntityHandle& entity,
                                                          const nlohmann::json& snapshot)
        {
            return writeDestructible(entity, snapshot, Source::Snapshot);
        }
    }

    ComponentBinding makeDestructibleBinding()
    {
        ComponentBinding binding;
        binding.name = "Destructible";
        binding.fieldHelp =
            "breaks the entity into the pieces of a fracture mesh in Play (needs a Mesh). fractureAssetRef "
            "(project-relative .vfMesh made by destruction_fracture_mesh), fragmentCount (0-100; filled from the "
            "fracture mesh when fractureAssetRef changes and no count is given; 0 = a single piece), maxHealth "
            "(1-10000), destructionThreshold (0-maxHealth: breaks when health is at or below it), damageFilter (Any | "
            "Explosive | Ballistic | Melee: other damage is ignored, Any always hits), fragmentMassTotal (0.1-100 kg "
            "shared by the pieces), fragmentLifetime (1-60 s a piece stays after it comes to rest), propagationRadius "
            "(0-50 m, 0 = off) and propagationDamage (0-1000) hurt other destructibles when it breaks, onDamageVFX / "
            "onDestroyVFX (.vfVFX), onDamageAudio / onDestroyAudio / fragmentCollisionAudio (.vfAudio), "
            "damageDecalAlbedo / damageDecalNormal (.vfImage), decalHalfExtents (0.05-5), mode (OneShot | Progressive; "
            "Progressive has no effect yet). Read-only: currentHealth, isDestroyed, warnings. The pieces use the "
            "entity's default material. Test it in Play with destruction_trigger or destruction_damage.";
        binding.add = &addDestructible;
        binding.prepareAdd = &requireMesh;
        binding.remove = &removeDestructible;
        binding.get = &getDestructible;
        binding.patch = &patchDestructible;
        binding.restore = &restoreDestructible;
        for (const std::string_view field : readOnlyFields)
        {
            binding.readOnlyFields.emplace_back(field);
        }
        binding.readOnlyHint = readOnlyHint;
        return binding;
    }
}
