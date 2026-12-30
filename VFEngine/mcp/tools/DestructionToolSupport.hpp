#pragma once

#include "CoreTools.hpp"
#include "SettingsTable.hpp"
#include "../protocol/ArgReader.hpp"

#include "asset/AssetRef.hpp"
#include "components/DestructionComponents.hpp"
#include "data/DTOs.hpp"
#include "data/DestructionStateData.hpp"
#include "data/EntityHandle.hpp"

#include <nlohmann/json.hpp>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// VK-1844 helpers shared by the destruction tools (DestructionTools.cpp) and the "Destructible" component binding
// (DestructibleBinding.cpp): the field tables (the single source of the binding's writable keys and ranges), the
// enum names, the warnings and what the action tools check first.
//
// Every function that dispatches or reads an asset reference runs on the main thread; the others say "Any thread".
namespace mcp::tools::env
{
    // Canonical spellings, indexed by the enumerator's value.
    inline constexpr std::array<std::string_view, 2> destructionModeNames{"OneShot", "Progressive"};
    inline constexpr std::array<std::string_view, 4> damageTypeNames{"Any", "Explosive", "Ballistic", "Melee"};

    template <>
    struct EnumNames<::components::DestructionMode>
    {
        static constexpr std::span<const std::string_view> names{destructionModeNames};
    };

    template <>
    struct EnumNames<::components::DamageType>
    {
        static constexpr std::span<const std::string_view> names{damageTypeNames};
    };
}

namespace mcp::tools::destructiontool
{
    using DestructibleData = services::DestructibleComponentData;

    // ------------------------------------------------------------------
    // The Destructible component
    // ------------------------------------------------------------------

    // Any thread. The writable fields with the ranges an agent may set (component_add / component_set): the
    // inspector's, assets inside the project. A patch that changes fractureAssetRef fills fragmentCount from the
    // fracture mesh unless it names one, and is refused when the mesh has no fracture data.
    const env::SectionTable<DestructibleData>& destructibleTable();

    // Any thread. The same fields bounded only by what they hold, assets anywhere and no derived value, for an undo
    // replaying what the engine stored (ComponentBinding::restore).
    const env::SectionTable<DestructibleData>& storedDestructibleTable();

    // The pieces of a fracture mesh; nullopt for none, or for a mesh without fracture data.
    std::optional<uint32_t> pieceCount(const asset::AssetRef& fractureMesh);

    // The pieces that a break spawns: fragmentCount up to the engine's limit and to what the fracture mesh has, a single
    // one for 0, none without a fracture mesh.
    uint32_t spawnedPieces(const DestructibleData& data, uint32_t maxFragmentsPerEntity);

    // What keeps the component from breaking as one would expect.
    std::vector<std::string> destructibleWarnings(const DestructibleData& data);

    // GetDestructibleDataQuery; nullopt when the entity has no Destructible.
    std::optional<DestructibleData> destructibleData(const services::EntityHandle& entity);

    float currentHealth(const services::EntityHandle& entity);
    bool isDestroyed(const services::EntityHandle& entity);

    // ------------------------------------------------------------------
    // Play mode
    // ------------------------------------------------------------------

    bool isPlaying();
    bool isPaused();

    // GetDestructionStateQuery.
    services::DestructionStateData readState(bool destructibles, bool fragments);

    // nullopt when `tool` may act now, else why not: Edit mode (`editModeReason` is a sentence that says what would
    // go wrong there) or a pending scene load (`action` completes "Cannot <action> ...").
    std::optional<std::string> playBlocker(std::string_view tool, std::string_view action,
                                           std::string_view editModeReason);

    struct Target
    {
        services::EntityData entity;
        DestructibleData data;
    };

    // The live Destructible of the 'entity' argument. Throws std::runtime_error when the entity does not exist, has
    // no Destructible or is broken already.
    Target requireTarget(const ArgReader& reader);

    // Any thread. The engine's rule: Any on either side always hits.
    bool passesFilter(::components::DamageType filter, ::components::DamageType damage);

    // Any thread. The argument's enumerator; ArgError listing the names for anything else.
    ::components::DamageType damageTypeArg(const ArgReader& reader, const char* name,
                                           ::components::DamageType fallback);
    std::string_view damageTypeName(::components::DamageType type);
    std::vector<std::string> damageTypeValues();

    // ------------------------------------------------------------------
    // Reported forms
    // ------------------------------------------------------------------

    // Any thread. "Active" | "Sleeping" | "FadingOut" | "Pooled".
    std::string_view fragmentStateName(::components::FragmentState state);

    // Any thread. The id a broken entity had; null for none.
    nlohmann::json sourceIdJson(uint64_t sourceEntityId);

    // A project-relative path, null for none.
    nlohmann::json assetJson(const asset::AssetRef& ref);

    // Any thread. "Entity 41 ('Crate')".
    std::string describe(const services::EntityData& entity);

    // ------------------------------------------------------------------
    // Registration
    // ------------------------------------------------------------------

    // destruction_fracture_mesh (DestructionFractureTool.cpp).
    void registerFractureMeshTool(ToolRegistry& registry, const ToolContext& context);
}
