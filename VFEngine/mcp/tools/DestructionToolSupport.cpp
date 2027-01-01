#include "DestructionToolSupport.hpp"
#include "AssetFieldTable.hpp"
#include "EnvironmentToolSupport.hpp"
#include "ToolHelpers.hpp"

#include "asset/FractureInfo.hpp"
#include "events/EventDispatcher.hpp"
#include "events/destruction/DestructionEvents.hpp"
#include "events/editor/EditorModeEvents.hpp"
#include "events/scene/ComponentPhysicsLightEvents.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mcp::tools::destructiontool
{
    namespace
    {
        using D = DestructibleData;

        // What a break spawns at most (DestructionServiceImpl::maxFragmentsPerEntity).
        constexpr uint32_t fragmentLimit = 100;

        std::string numberText(float value)
        {
            return env::floatJson(value).dump();
        }

        std::string assetText(const asset::AssetRef& ref)
        {
            return "'" + assetFieldJson(ref, AssetScope::InsideProject).get<std::string>() + "'";
        }

        // SectionTable::derive, which only refuses here: an intact mesh would not break, but fall as one piece.
        void requireFracturedMesh(const D&, D& staged, const nlohmann::json& patch)
        {
            if (patch.contains("fractureAssetRef") && staged.fractureAssetRef.isValid() &&
                !pieceCount(staged.fractureAssetRef).has_value())
            {
                throw ArgError("field 'data.fractureAssetRef': " + assetText(staged.fractureAssetRef) +
                               " has no fracture data, so it is not a mesh broken into pieces. Call "
                               "destruction_fracture_mesh {mesh} and use the fractureAsset it returns");
            }
        }

        std::string thresholdError(const D& value)
        {
            if (value.destructionThreshold <= value.maxHealth)
            {
                return {};
            }
            return "destructionThreshold (" + numberText(value.destructionThreshold) + ") must not be above maxHealth (" +
                   numberText(value.maxHealth) + "): the object would break at the first hit";
        }

        template <AssetScope Scope>
        env::SectionTable<D> makeTable()
        {
            env::SectionTable<D> table;
            table.name = "Destructible";
            table.fields = {
                env::floatField<D, &D::maxHealth>("maxHealth", 1.0, 10000.0, "Health at the start of Play (1-10000)."),
                env::floatField<D, &D::destructionThreshold>(
                    "destructionThreshold", 0.0, 10000.0, "It breaks when its health is at or below this (0-maxHealth)."),
                assetField<D, &D::fractureAssetRef, "data.fractureAssetRef", ".vfMesh", Scope>(
                    "The mesh broken into pieces, made by destruction_fracture_mesh."),
                env::uintField<D, &D::maxFragments>(
                    "maxFragments", 0.0, static_cast<double>(fragmentLimit),
                    "Most pieces to spawn (0-100, 0 = every piece of the fracture mesh)."),
                env::enumField<D, ::components::DamageType, &D::damageFilter>(
                    "damageFilter", "The only damage it takes (Collision: falls and impacts); Any takes all, and damage "
                    "of type Any always hits."),
                env::floatField<D, &D::fragmentMassTotal>(
                    "fragmentMassTotal", 0.1, 100.0, "Kilograms shared by the pieces (0.1-100)."),
                env::floatField<D, &D::fragmentLifetime>(
                    "fragmentLifetime", 1.0, 60.0,
                    "Seconds a piece stays after it comes to rest, or after 30 s if it never does (1-60)."),
                env::floatField<D, &D::propagationRadius>(
                    "propagationRadius", 0.0, 50.0, "Metres around it in which its break hurts others (0-50, 0 = off)."),
                env::floatField<D, &D::propagationDamage>(
                    "propagationDamage", 0.0, 1000.0, "That damage at the centre (0-1000)."),
                assetField<D, &D::onDamageVFX, "data.onDamageVFX", ".vfVFX", Scope>("Effect of a hit."),
                assetField<D, &D::onDestroyVFX, "data.onDestroyVFX", ".vfVFX", Scope>("Effect of the break."),
                assetField<D, &D::onDamageAudio, "data.onDamageAudio", ".vfAudio", Scope>("Sound of a hit."),
                assetField<D, &D::onDestroyAudio, "data.onDestroyAudio", ".vfAudio", Scope>("Sound of the break."),
                assetField<D, &D::fragmentCollisionAudio, "data.fragmentCollisionAudio", ".vfAudio", Scope>(
                    "Sound of a piece that hits something."),
                assetField<D, &D::damageDecalAlbedo, "data.damageDecalAlbedo", ".vfImage", Scope>(
                    "Colour of the decal a hit leaves."),
                assetField<D, &D::damageDecalNormal, "data.damageDecalNormal", ".vfImage", Scope>(
                    "Normal map of that decal."),
                env::floatField<D, &D::decalHalfExtents>("decalHalfExtents", 0.05, 5.0, "Half its size, metres (0.05-5).")
            };
            return table;
        }

        env::SectionTable<D> makeAgentTable()
        {
            env::SectionTable<D> table = makeTable<AssetScope::InsideProject>();
            table.derive = &requireFracturedMesh;
            table.crossCheck = &thresholdError;
            return table;
        }

        env::SectionTable<D> makeStoredTable()
        {
            constexpr double floatLimit = static_cast<double>(std::numeric_limits<float>::max());
            env::SectionTable<D> table = makeTable<AssetScope::Anywhere>();
            for (env::FieldDesc<D>& field : table.fields)
            {
                if (field.kind == env::FieldKind::Float)
                {
                    field.min = -floatLimit;
                    field.max = floatLimit;
                }
                else if (field.kind == env::FieldKind::UInt)
                {
                    field.max = static_cast<double>(std::numeric_limits<uint32_t>::max());
                }
            }
            return table;
        }
    }

    // ------------------------------------------------------------------
    // The Destructible component
    // ------------------------------------------------------------------

    const env::SectionTable<DestructibleData>& destructibleTable()
    {
        static const env::SectionTable<D> table = makeAgentTable();
        return table;
    }

    const env::SectionTable<DestructibleData>& storedDestructibleTable()
    {
        static const env::SectionTable<D> table = makeStoredTable();
        return table;
    }

    std::optional<uint32_t> pieceCount(const asset::AssetRef& fractureMesh)
    {
        return fractureMesh.isValid() ? asset::fracturePieceCount(fractureMesh.resolve()) : std::nullopt;
    }

    uint32_t spawnedPieces(const DestructibleData& data, uint32_t maxFragmentsPerEntity)
    {
        if (!data.fractureAssetRef.isValid())
        {
            return 0;
        }
        const uint32_t limit = data.maxFragments;
        const uint32_t pieces = pieceCount(data.fractureAssetRef).value_or(std::max<uint32_t>(1, limit));
        return std::min({pieces, limit > 0 ? limit : pieces, maxFragmentsPerEntity});
    }

    std::vector<std::string> destructibleWarnings(const DestructibleData& data)
    {
        std::vector<std::string> warnings;
        if (!data.fractureAssetRef.isValid())
        {
            warnings.push_back("no fracture mesh: it breaks without pieces (destruction_fracture_mesh makes one from its "
                               "mesh, then set fractureAssetRef)");
        }
        else if (const std::optional<uint32_t> inMesh = pieceCount(data.fractureAssetRef); !inMesh.has_value())
        {
            warnings.push_back(assetText(data.fractureAssetRef) + " has no fracture data, so it does not break into its "
                               "pieces: use a mesh made by destruction_fracture_mesh");
        }
        else if (data.maxFragments > 0 && data.maxFragments < *inMesh)
        {
            const std::string limit = std::to_string(data.maxFragments);
            warnings.push_back("maxFragments is " + limit + ", so only " + limit + " of the fracture mesh's " +
                               std::to_string(*inMesh) + " pieces will appear");
        }
        return warnings;
    }

    std::optional<DestructibleData> destructibleData(const services::EntityHandle& entity)
    {
        events::scene::GetDestructibleDataQuery query;
        query.entity = entity;
        return events::EventDispatcher::instance().query(query);
    }

    float currentHealth(const services::EntityHandle& entity)
    {
        events::destruction::GetHealthQuery query;
        query.entity = entity;
        return events::EventDispatcher::instance().query(query);
    }

    bool isDestroyed(const services::EntityHandle& entity)
    {
        events::destruction::IsDestroyedQuery query;
        query.entity = entity;
        return events::EventDispatcher::instance().query(query);
    }

    // ------------------------------------------------------------------
    // Play mode
    // ------------------------------------------------------------------

    bool isPlaying()
    {
        return events::EventDispatcher::instance().query(events::editor::IsPlayModeQuery{});
    }

    bool isPaused()
    {
        return events::EventDispatcher::instance().query(events::editor::IsEditorPausedQuery{});
    }

    services::DestructionStateData readState(bool destructibles, bool fragments)
    {
        events::destruction::GetDestructionStateQuery query;
        query.includeDestructibles = destructibles;
        query.includeFragments = fragments;
        return events::EventDispatcher::instance().query(query);
    }

    std::optional<std::string> playBlocker(std::string_view tool, std::string_view action, std::string_view editModeReason)
    {
        if (!isPlaying())
        {
            return std::string(tool) + " works in Play mode only: call play_start first. " + std::string(editModeReason);
        }
        return env::sceneLoadBlocker(action);
    }

    Target requireTarget(const ArgReader& reader)
    {
        Target target;
        target.entity = requireEntity(reader, "entity");
        const std::optional<DestructibleData> data = destructibleData(target.entity.handle);
        if (!data.has_value())
        {
            throw std::runtime_error(describe(target.entity) + " has no Destructible component: play_stop, component_add "
                                     "Destructible, then play_start");
        }
        if (isDestroyed(target.entity.handle))
        {
            throw std::runtime_error(describe(target.entity) + " is already broken");
        }
        target.data = *data;
        return target;
    }

    bool passesFilter(::components::DamageType filter, ::components::DamageType damage)
    {
        return filter == ::components::DamageType::Any || damage == ::components::DamageType::Any || filter == damage;
    }

    ::components::DamageType damageTypeArg(const ArgReader& reader, const char* name, ::components::DamageType fallback)
    {
        const std::string value = reader.optEnum(name, damageTypeValues(), std::string(damageTypeName(fallback)));
        const auto it = std::find(env::damageTypeNames.begin(), env::damageTypeNames.end(), std::string_view(value));
        return static_cast<::components::DamageType>(it - env::damageTypeNames.begin());
    }

    std::string_view damageTypeName(::components::DamageType type)
    {
        const auto index = static_cast<std::size_t>(type);
        return index < env::damageTypeNames.size() ? env::damageTypeNames[index] : std::string_view("unknown");
    }

    std::vector<std::string> damageTypeValues()
    {
        return {env::damageTypeNames.begin(), env::damageTypeNames.end()};
    }

    // ------------------------------------------------------------------
    // Reported forms
    // ------------------------------------------------------------------

    std::string_view fragmentStateName(::components::FragmentState state)
    {
        switch (state)
        {
        case ::components::FragmentState::Active: return "Active";
        case ::components::FragmentState::Sleeping: return "Sleeping";
        case ::components::FragmentState::FadingOut: return "FadingOut";
        case ::components::FragmentState::Pooled: return "Pooled";
        }
        return "unknown";
    }

    nlohmann::json sourceIdJson(uint64_t sourceEntityId)
    {
        services::EntityHandle handle;
        handle.id = sourceEntityId;
        return entityId(handle);
    }

    nlohmann::json assetJson(const asset::AssetRef& ref)
    {
        return ref.isValid() ? assetFieldJson(ref, AssetScope::InsideProject) : nlohmann::json(nullptr);
    }

    std::string describe(const services::EntityData& entity)
    {
        return "Entity " + std::to_string(toId(entity.handle)) + " ('" + entity.name + "')";
    }
}
